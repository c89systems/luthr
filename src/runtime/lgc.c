/*
** $Id: lgc.c $
** Garbage Collector
** See Copyright Notice in lua.h
*/

#define lgc_c
#define LUA_CORE

#include "lprefix.h"

#include <string.h>
#include <errno.h>


#include "lua.h"

#include "laccess.h"
#include "lauxowned.h"
#include "lcallback.h"
#include "ltask.h"
#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "lgc.h"
#include "lmem.h"
#include "lmemlocal.h"
#include "lobject.h"
#include "lstate.h"
#include "lroots.h"
#include "lscheduler.h"
#include "luthr_hook_policy.h"
#include "lstring.h"
#include "ltable.h"
#include "ltableaccess.h"
#include "ltablestorage.h"
#include "ltm.h"


/*
** Maximum number of elements to sweep in each single step.
** (Large enough to dissipate fixed overheads but small enough
** to allow small steps for the collector.)
*/
#define GCSWEEPMAX	20


/*
** Cost (in work units) of running one finalizer.
*/
#define CWUFIN	10


/* A queued mark and a remembered owner each exclusively own their trace link. */
#define set2gray(x) l_setbit((x)->marked, QUEUEDBIT)


#define valiswhite(g,x) (iscollectable(x) && iswhite((g),gcvalue(x)))


/*
** Protected access to objects in values
*/
#define gcvalueN(o)     (iscollectable(o) ? gcvalue(o) : NULL)


/*
** Access to collectable objects in array part of tables
*/
#define gcvalarr(a,i)  \
	((*arraytag(a,i) & BIT_ISCOLLECTABLE) ? arrayval(a,i)->gc : NULL)


#define markvalue(g,o) { checkliveness(mainthread(g),o); \
  if (valiswhite(g,o)) reallymarkobject(g,gcvalue(o)); }

#define markobject(g,t) { if (iswhite(g,t)) reallymarkobject(g, obj2gco(t)); }

/*
** mark an object that can be NULL (either because it is really optional,
** or it was stripped as debug info, or inside an uncompleted structure)
*/
#define markobjectN(g,t)	{ if (t) markobject(g,t); }


static void reallymarkobject (global_State *g, GCObject *o);
static LUA_ARM_FORCE_INLINE int claimmark (global_State *g, GCObject *o);
static int atomic (lua_State *L);
static lu_mem tracework (lua_State *L, uint64_t epoch, lu_mem budget,
                         int complete);
static lu_mem sweepwork (lua_State *L, lu_mem budget, int complete);
static void waitcollection (lua_State *L);
static void entersweep (lua_State *L);
static void finishyoung (lua_State *L, global_State *g, l_mem marked);
static void atomic2gen (lua_State *L, global_State *g);
static int checkmajorminor (lua_State *L, global_State *g, unsigned finish);



/*
** {======================================================
** Generic functions
** =======================================================
*/


l_sinline l_mem userdatasize (const Udata *u) {
  return cast(l_mem, sizeudata(u->nuvalue, u->len));
}

l_mem luaC_objsize (GCObject *o) {
  lu_mem res;
  switch (o->tt) {
    case LUA_VTABLE: {
      res = luaH_size(gco2t(o), gco2t(o));
      break;
    }
    case LUA_VLCL: {
      LClosure *cl = gco2lcl(o);
      res = sizeLclosure(cl->nupvalues);
      break;
    }
    case LUA_VCCL: {
      CClosure *cl = gco2ccl(o);
      res = sizeCclosure(cl->nupvalues);
      break;
    }
    case LUA_VUSERDATA: return userdatasize(gco2u(o));
    case LUA_VPROTO: {
      res = luaF_protosize(gco2p(o));
      break;
    }
    case LUA_VROOTSNAPSHOT: {
      res = luaC_rootsnapshotbytes(gco2roots(o)->capacity);
      break;
    }
    case LUA_VTHREAD: {
      res = luaE_threadsize(gco2th(o));
      break;
    }
    case LUA_VSHRSTR: case LUA_VLNGSTR: {
      res = luaS_size(gco2ts(o));
      break;
    }
    case LUA_VUPVAL: {
      res = sizeof(UpVal);
      break;
    }
    default: res = 0; lua_assert(0);
  }
  return cast(l_mem, res);
}


/*
** Clear keys for empty entries in tables. If entry is empty, mark its
** entry as dead. This allows the collection of the key, but keeps its
** entry in the table: its removal could break a chain and could break
** a table traversal.  Other places never manipulate dead keys, because
** its associated empty value is enough to signal that the entry is
** logically empty.
*/
static void clearkey (Node *n) {
  lua_assert(isempty(gval(n)));
  if (keyiscollectable(n))
    setdeadkey(n);  /* unused key; remove it */
}


/*
** tells whether a key or value can be cleared from a weak
** table. Non-collectable objects are never removed from weak
** tables. Strings behave as 'values', so are never removed too. for
** other objects: if really collected, cannot keep them; for objects
** being finalized, keep them in keys, but not in values
*/
static void markwork (LuaTraceWork *work, GCObject *object);

static int iscleared (LuaTraceWork *work, const GCObject *o) {
  if (o == NULL) return 0;  /* non-collectable value */
  else if (novariant(o->tt) == LUA_TSTRING) {
    markwork(work, obj2gco(o));  /* strings are values, never weak */
    return 0;
  }
  else return iswhite(work->global, o);
}


/* Mark work can be produced by any execution. Claiming a white object is
** monotonic during tracing; a producer never reads mutable object payloads.
** Its participation covers the claim-to-publication gap at termination. */
luaAT_entry(, void, luaC_traceobject,
            (lua_State *L, GCObject *o), (L, o)) {
  if (!luaC_tracing(L)) return;
  if (!claimmark(G(L), o)) return;
  /* A new ephemeron round that observes this claim must also see its colour. */
  __atomic_fetch_add(&G(L)->trace_changes, 1, __ATOMIC_RELEASE);
  luaC_publishbarrier(L, o, 0);
}

/* Marking shades new edges and the owner's age claims its remembered link.
** Neither obligation substitutes for the other. Participation covers both.
** No allocation, ownership wait or safepoint occurs on this path. */
void luaC_syncbarrier (lua_State *L, GCObject *o, GCObject *v) {
  global_State *g = G(L);
  lu_byte marked, claimed;
  int tracing = luaC_tracing(L);
  if (tracing) luaC_traceobject(L, v);
  if (luaC_kind(g) == KGC_GENMINOR) {
    unsigned touched = tracing ? G_TOUCHED0 : G_TOUCHED1;
    unsigned age;
    if (isold(v)) return;
    marked = getmarked(o);
    do {
      age = marked & AGEBITS;
      if (age <= G_SURVIVAL_CLEAN) {
        if (o->tt != LUA_VTABLE || age == G_NEW || age == G_SURVIVAL_DIRTY ||
            (age == G_SURVIVAL && !tracing)) return;
        /* A writer and the marker compete on the same age byte. A younger
        ** edge vetoes the proof even when it precedes the marker's scan. */
        claimed = cast_byte((marked & ~AGEBITS) | G_SURVIVAL_DIRTY);
      }
      else {
        if (age == touched) return;
        claimed = cast_byte((marked & ~AGEBITS) | touched |
                            bitmask(QUEUEDBIT));
      }
    } while (!__atomic_compare_exchange_n(&o->marked, &marked, claimed, 0,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
    /* A queued owner already owns its link, including private scan/sweep
    ** batches. Only a fresh claim publishes another remembered root. */
    if (age > G_SURVIVAL_CLEAN) {
      luaC_noteyoung(g);
      if (!testbit(marked, QUEUEDBIT)) luaC_publishbarrier(L, o, 1);
    }
    return;
  }
}


void luaC_fix (lua_State *L, GCObject *o) {
  global_State *g = G(L);
  GCObject **link;
  GCObject *previous = NULL;
  lua_assert(o->tt != LUA_VTABLE);
  luaW_heapenter(L);
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  link = &L->new_objects;
  while (*link != NULL && *link != o) {
    previous = *link;
    link = luaC_alloclink(*link);
  }
  if (*link == o) {
    if (L->new_objects_tail == o) L->new_objects_tail = previous;
  }
  else {
    link = &g->allgc;
    lua_assert(*link == o);  /* initialization's already-published head */
  }
  setmarked(o, cast_byte((getmarked(o) & ~MAJORBITS) | bitmask(QUEUEDBIT)));
  setage(o, G_OLD);  /* and old forever */
  if (luaC_sweeping(L) && G(L)->sweep_plan.append == luaC_alloclink(o))
    G(L)->sweep_plan.append = link;
  *link = luaC_allocnext(o);
  o->next = g->fixedgc;  /* link it to 'fixedgc' list */
  g->fixedgc = o;
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  luaW_heapleave(L);
}


/* The caller owns the new list. Outside quiescence it joins the current
** coroutine's construction list until the collector can publish it. */
static void publishobjects (lua_State *L, GCObject *head, GCObject *tail,
                            GCObject **link, int collector) {
  global_State *g = G(L);
  if (collector) {
    luaC_noteyoung(g);
    *link = g->allgc;
    if (luaC_sweeping(L) && g->sweep_plan.append == &g->allgc)
      g->sweep_plan.append = link;
    g->allgc = head;
  }
  else luaC_linkobjects(L, head, tail, link);
}

void luaC_publishobjects (lua_State *L, GCObject *head, GCObject *tail) {
  publishobjects(L, head, tail, luaC_alloclink(tail), luaW_iscollector(L));
}

l_sinline uint64_t publishblock (lua_State *L, LuaAllocBlock *block,
                                  LuaAllocPage *page) {
  uint64_t epoch = G(L)->sweep_plan.epoch;
  uintptr_t flags = LUA_BLOCK_COLLECTABLE;
  luaC_noteyoung(G(L));
  if (luaC_sweeping(L)) flags |= luaMP_birth(epoch);
  __atomic_store_n(&block->block.page, cast(uintptr_t, page) | flags,
                   __ATOMIC_RELEASE);
  return epoch + 1;
}

luaAT_entry(static, void, publishslot,
            (lua_State *L, LuaAllocBlock *block, LuaAllocPage *page),
            (L, block, page)) {
  luaMP_publishslot(L, page, publishblock(L, block, page));
}

void luaC_publishthread (lua_State *L, LX *storage) {
  LuaAllocBlock *block = cast(LuaAllocBlock *, storage) - 1;
  LuaAllocPage *page = luaMP_page(block);
  if (page == NULL)
    luaC_publishobjects(L, obj2gco(&storage->l), obj2gco(&storage->l));
  else {
    unsigned slot = luaMP_slotindex(page, block);
    lua_assert(luaMP_threadpool(page->pool));
    publishslot(L, block, page);
    /* Each allocator owner initializes the virgin prefix in order. A
    ** concurrent sweep can read a published header even after reuse. */
    if (slot == __atomic_load_n(&page->thread_slots, __ATOMIC_RELAXED))
      __atomic_store_n(&page->thread_slots, slot + 1, __ATOMIC_RELEASE);
  }
}

/* Bootstrap strings can still move to fixedgc. Once initialization ends,
** the page itself enumerates interned strings, even for task allocators. */
void luaC_publishshort (lua_State *L, GCObject *o) {
  LuaAllocBlock *block = cast(LuaAllocBlock *, o) - 1;
  LuaAllocPage *page = luaMP_page(block);
  if (page != NULL && completestate(G(L)))
    publishslot(L, block, page);
  else luaC_publishobjects(L, o, o);
}

void luaC_publishtaskuserdata (lua_State *L, GCObject *object) {
  LuaAllocBlock *block = cast(LuaAllocBlock *, object) - 1;
  LuaAllocPage *page = luaMP_page(block);
  __atomic_store_n(&gco2u(object)->task_flags, 0, __ATOMIC_RELEASE);
  if (page != NULL) {
    if (!luaMP_taskprivate(page))
      publishslot(L, block, page);
  }
  else luaC_publishobjects(L, object, object);
}

/* The allocating execution owns these slots. A sweep or trace can update
** the neighboring lanes while the newly allocated lanes are installed. */
l_sinline void publishleafmarks (uint64_t *stamp, uint64_t lanes,
                                  unsigned mark) {
  uint64_t before = __atomic_load_n(stamp, __ATOMIC_RELAXED);
  uint64_t keep = ~(lanes * UCHAR_MAX);
  uint64_t added = lanes * mark;
  do {
    lua_assert(((before >> LUA_PAGE_MARK_DETACHED_BIT) & lanes) == lanes);
  } while (!__atomic_compare_exchange_n(stamp, &before, (before & keep) | added,
                                        0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

/* The caller initializes headers and table payloads together while the
** array layout is reserved. The cache page is enrolled in shared sweeping. */
unsigned luaC_trycachedtables (lua_State *L, size_t size, unsigned count,
                               uintptr_t sharing, LuaTableRun *run,
                               LuaTableBirth *birth) {
  global_State *g = G(L);
  LuaAllocPage *page;
  int local = sharing == cast(uintptr_t, L);
  count = luaM_trycachedtablerun(L, size, count, run);
  if (count == 0) return 0;
  page = run->page;
  birth->epoch = g->sweep_plan.epoch;
  birth->sharing = sharing;
  birth->header = cast(uintptr_t, page) | LUA_BLOCK_COLLECTABLE;
  birth->nursery = local && !luaW_iscollector(L) ? L->nursery_epoch : 0;
  birth->mark = birth->leaf = luaC_newmark(g);
  if (luaC_sweeping(L)) {
    birth->header |= luaMP_birth(birth->epoch);
    birth->leaf |= bitmask(LUA_PAGE_MARK_BIRTH_BIT);
  }
  /* Adopted pages may still belong to their former nursery owner. */
  if (!local && luaMP_leafmarks(page) != NULL && luaMP_pageowner(page) == 0) {
    birth->mark = LUA_TASK_PAGE_MARK;
    birth->sharing = cast(uintptr_t, page) | LUA_OBJECT_PAGE;
  }
  if (birth->nursery != 0 && L->new_tables == NULL) luaW_trackpublisher(L);
  luaC_noteyoung(g);
  return count;
}

/* Make the attached rows visible to sweeping before releasing the array.
** If arming rotated the mark stamp during construction, shade the range
** before it can be read. The remembered edge is common to the whole run. */
void luaC_linkcachedtablerun (lua_State *L, Table *owner,
                              const LuaTableRun *run,
                              const LuaTableBirth *birth, GCObject *head) {
  LuaAllocPage *page = run->page;
  if (birth->mark == LUA_TASK_PAGE_MARK) {
    global_State *g = G(L);
    uint64_t *marks = luaMP_leafmarks(page);
    unsigned first = run->first, end = first + run->count;
    while (first < end) {
      unsigned start = first % 8, count = 8 - start;
      if (count > end - first) count = end - first;
      publishleafmarks(&marks[first / 8], luaMP_markmask(start, count),
                        birth->leaf);
      first += count;
    }
    unsigned state = cast_uint(__atomic_load_n(&g->world.control,
                                               __ATOMIC_ACQUIRE));
    if ((state & LUA_MARK_ACTIVE) && luaC_unmarked(state, birth->leaf)) {
      GCObject *anchor = cast(GCObject *, luaMP_slotblock(page, run->first) + 1);
      lu_mem claims = 0;
      int preserved = luaC_preserverowrun(L, anchor, run->count, &claims);
      lua_assert(preserved);
      UNUSED(preserved);
      if (claims != 0) luaC_publishleafmarks(L, claims);
    }
    luaC_objbarrier(L, owner,
                    cast(GCObject *, luaMP_slotblock(page, run->first) + 1));
  }
  if (birth->nursery != 0) {
    L->new_tables = head;
    L->nursery_tables += run->count;
  }
  luaMP_publishslot(L, page, birth->epoch + 1);
  L->gc_check_pending = 1;
}

/* Enroll an ordinary table in the same nursery and sweep protocol whether
** the allocator used an existing slot or had to refill the size class. */
l_sinline void linknewtable (lua_State *L, GCObject *o) {
  gco2t(o)->gcstate = L->nursery_epoch;
  luaC_allocnext(o) = L->new_tables;
  L->new_tables = o;
  L->nursery_tables++;
}

l_sinline void publishnewtable (lua_State *L, GCObject *o, int collector) {
  LuaAllocBlock *block = cast(LuaAllocBlock *, o) - 1;
  if (collector) gco2t(o)->gcstate = 0;
  else {
    if (L->new_tables == NULL) luaW_trackpublisher(L);
    linknewtable(L, o);
  }
  publishslot(L, block, luaMP_page(block));
}

static GCObject *newobjdt (lua_State *L, lu_byte tt, size_t sz, size_t offset,
                           int tasklocal) {
  global_State *g = G(L);
  char *p;
  GCObject *o;
  int collector;
  p = cast_charp(luaM_newobject(L, novariant(tt), sz));
  o = cast(GCObject *, p + offset);
  luaC_initmark(o, luaC_newmark(g));
  o->tt = tt;
  o->next = NULL;
  lua_assert(tt != LUA_VTABLE ||
             (offset == 0 && luaMP_page(cast(LuaAllocBlock *, p) - 1) != NULL));
  if (tt == LUA_VLNGSTR) gco2ts(o)->extra = 0;
  else if (tt == LUA_VUSERDATA) gco2u(o)->task_flags = 0;
  collector = luaW_iscollector(L);
  /* A task may own the object even when it could not get a private page.
  ** Decide once, before publishing any allocation or sweep membership. */
  if (tasklocal && !collector && L->task_owner != NULL &&
      luaC_taskallocate(L, o, sz)) return o;
  if (tt == LUA_VTABLE) {
    publishnewtable(L, o, collector);
    return o;
  }
  if (tt == LUA_VUSERDATA || (tt == LUA_VLNGSTR && tasklocal)) {
    LuaAllocBlock *block = cast(LuaAllocBlock *, p) - 1;
    LuaAllocPage *page = luaMP_page(block);
    lua_assert(offset == 0);
    if (page != NULL) {
      publishslot(L, block, page);
      return o;
    }
  }
  publishobjects(L, o, o, &(cast(LuaAllocBlock *, p) - 1)->block.link.object,
                 collector);
  return o;
}

GCObject *luaC_newobjdt (lua_State *L, lu_byte tt, size_t sz, size_t offset) {
  return newobjdt(L, tt, sz, offset, 0);
}

#if !defined(HARDMEMTESTS)
/* The caller owns the cache and has excluded collector allocation. Take
** only an enrolled page with a local return or unused slot. */
l_sinline GCObject *trylocalobject (lua_State *L, LuaAllocationCache *cache,
                                   size_t size, lu_byte tt, int bounded) {
  GCObject *o;
  LuaAllocBlock *block;
  LuaAllocPage *page;
  unsigned pool;
  pool = tt == LUA_VTABLE && size == LUA_TABLE_BARE_BYTES
         ? LUA_ALLOC_TABLE_POOL : luaMP_sizeclass(size);
  page = cache->pages[pool];
  if (page == NULL ||
      __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) == 0) return NULL;
  /* A bounded host loan already names the producer until its batch settles. */
  if ((!bounded || !L->host_cache) && !luaW_ensurepublisher(L)) return NULL;
  block = luaM_reservelocal(page, 1);
  if (block == NULL) return NULL;
  if (bounded) luaM_chargebounded(L, size);
  else luaM_chargelocal(L, size);
  o = cast(GCObject *, block + 1);
  o->tt = tt;
  o->next = NULL;
  luaC_initmark(o, luaC_newmark(G(L)));
  if (tt == LUA_VTABLE) linknewtable(L, o);
  else if (tt == LUA_VLNGSTR) gco2ts(o)->extra = 0;
  else {
    lua_assert(tt == LUA_VUSERDATA);
    /* A bounded host store can only place a private payload on this
    ** stack or in another construction table. Keep the allocation
    ** prefix on the same list until managed entry or publication.
    ** A first loan ends at return. Only start linking payloads once
    ** construction has grown beyond a pair of tables. */
    if (L->host_cache && L->new_tables &&
        (L->host_cache == LUA_HOST_REUSED ||
         (L->nursery_tables > 2 && luaC_kind(G(L)) == KGC_GENMINOR)) &&
        !L->stack_peer && !L->task_owner && L->host_userdata < LUA_TRACE_BATCH) {
      block->block.link.object = L->new_tables;
      L->new_tables = o;
      L->host_userdata++;
    }
    gco2u(o)->task_flags = 0;
  }
  /* The borrowed page is already enrolled and stays in the cache
  ** for the duration of this claim. */
  luaMP_young(page, publishblock(L, block, page));
  return o;
}
#endif

luaAT_entry(, GCObject *, luaC_newtable,
            (lua_State *L, size_t size, int tasklocal), (L, size, tasklocal)) {
  if (tasklocal && L->task_owner != NULL) {
    GCObject *o = luaC_trytasktable(L, size, 1);
    if (o != NULL) return o;
  }
#if !defined(HARDMEMTESTS)
  if (L->task_owner == NULL && size <= LUA_ALLOC_MAX && completestate(G(L)) &&
      !luaW_iscollector(L)) {
    LuaAllocationCache *cache = luaM_localcache(L);
    if (cache != NULL) {
      GCObject *o = trylocalobject(L, cache, size, LUA_VTABLE, 0);
      if (o != NULL) return o;
    }
  }
#endif
  return newobjdt(L, LUA_VTABLE, size, 0, tasklocal);
}

/* Host tables and userdata require a host loan. A string can also use
** the stack's private directory. Never resolve a slot through the gate
** here. It can name another execution still waiting for this ticket. */
GCObject *luaC_tryhostobject (lua_State *L, size_t size, lu_byte tt) {
#if !defined(HARDMEMTESTS)
  LuaAllocationCache *cache = &G(L)->host_allocation;
  GCObject *o;
  if (!L->host_cache) {
    if (tt != LUA_VLNGSTR || L->allocation == NULL) return NULL;
    cache = L->allocation;
  }
  if (size > LUA_ALLOC_MAX || !luaC_canallocate(L, 0)) return NULL;
  o = trylocalobject(L, cache, size, tt, 1);
  if (o != NULL) L->gc_check_pending = 1;
  return o;
#else
  UNUSED(L); UNUSED(size); UNUSED(tt);
  return NULL;
#endif
}

GCObject *luaC_trycachedtable (lua_State *L, size_t size) {
#if !defined(HARDMEMTESTS)
  GCObject *o = luaM_trycachedobject(L, size);
  if (o != NULL) {
    luaC_initmark(o, luaC_newmark(G(L)));
    o->tt = LUA_VTABLE;
    o->next = NULL;
    publishnewtable(L, o, luaW_iscollector(L));
    L->gc_check_pending = 1;
  }
  return o;
#else
  UNUSED(L); UNUSED(size);
  return NULL;
#endif
}

GCObject *luaC_newresultstring (lua_State *L, size_t size) {
  if (size <= LUA_ALLOC_MAX) {
    GCObject *object = luaC_trytaskstring(L, size, 1);
    if (object != NULL) return object;
  }
  return newobjdt(L, LUA_VLNGSTR, size, 0, size <= LUA_ALLOC_MAX);
}

GCObject *luaC_tryresultstring (lua_State *L, size_t size, int bounded) {
  GCObject *object = luaC_trytaskstring(L, size, 0);
  if (object != NULL) return object;
  if (bounded) return luaC_tryhostobject(L, size, LUA_VLNGSTR);
#if !defined(HARDMEMTESTS)
  object = luaM_trycachedobject(L, size);
  if (object != NULL) {
    LuaAllocBlock *block = cast(LuaAllocBlock *, object) - 1;
    object->tt = LUA_VLNGSTR;
    object->next = NULL;
    luaC_initmark(object, luaC_newmark(G(L)));
    gco2ts(object)->extra = 0;
    publishslot(L, block, luaMP_page(block));
    L->gc_check_pending = 1;
  }
#endif
  return object;
}

GCObject *luaC_newuserdata (lua_State *L, size_t size, int leaf) {
  int local = leaf && size <= LUA_ALLOC_USERDATA_MAX;
  if (local) {
    if (L->task_owner == NULL && L->resume_active)
      luaTK_openhostheap(L, LUA_TASK_NURSERY_START);
    GCObject *object = luaC_trytaskuserdata(L, size, 1);
    if (object != NULL) return object;
  }
  return newobjdt(L, LUA_VUSERDATA, size, 0, local);
}

/*
** create a new collectable object with no offset.
*/
GCObject *luaC_newobj (lua_State *L, lu_byte tt, size_t sz) {
  return luaC_newobjdt(L, tt, sz, 0);
}

/* }====================================================== */



/*
** {======================================================
** Mark functions
** =======================================================
*/


/*
** Claim the one publication link for a white object. Mutators and parallel
** scanners compete through this same monotonic color transition. A winner
** publishes either to its local batch or to a shared root list.
*/
l_sinline LUA_ARM_INLINE int claimwhite (unsigned state, GCObject *o, lu_byte marked) {
  lu_byte claimed;
  do {
    if (!luaC_unmarked(state, marked)) return 0;
    claimed = cast_byte(luaC_stamp(state, marked) | bitmask(QUEUEDBIT));
  } while (!__atomic_compare_exchange_n(&o->marked, &marked, claimed, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED));
  return 1;
}

static LUA_ARM_FORCE_INLINE int claimmark (global_State *g, GCObject *o) {
  unsigned state = luaC_markstate(g);
  lu_byte mark;
  if (luaC_taskobject(o)) return 0;
  mark = __atomic_load_n(&o->marked, __ATOMIC_RELAXED);
  if (mark == LUA_TASK_PAGE_MARK) {
    if (!luaC_unmarked(state, luaC_peekpagemark(o))) return 0;
    mark = luaC_materializemark(o);
  }
  return claimwhite(state, o, mark);
}

l_sinline lu_byte pagemark (LuaAllocPage *page, const LuaAllocBlock *block,
                           int detach) {
  unsigned slot, shift;
  uint64_t *stamp, word, flag;
  uint64_t *marks = luaMP_leafmarks(page);
  if (marks == NULL) return cast_byte(page->task_stamps);
  slot = luaMP_slotindex(page, block);
  shift = (slot % 8) * 8;
  stamp = &marks[slot / 8];
  word = __atomic_load_n(stamp, __ATOMIC_RELAXED);
  flag = cast(uint64_t, LUA_PAGE_MARK_DETACHED) << shift;
  /* Materialization and bulk marking contend on the same stamp word.
  ** Once detached, all readers transferring this mark get identical bits. */
  if (detach)
    while (!(word & flag) &&
           !__atomic_compare_exchange_n(stamp, &word, word | flag, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {}
  return cast_byte((word >> shift) & (MARKSTAMPS | AGEBITS));
}

lu_byte luaC_peekpagemark (const GCObject *o) {
  const LuaAllocBlock *block = cast(const LuaAllocBlock *, o) - 1;
  LuaAllocPage *page = luaMP_page(block);
  lu_byte raw, mark;
  lua_assert(o->tt == LUA_VTABLE && page != NULL);
  if (luaMP_taskprivate(page)) return 0;
  mark = pagemark(page, block, 0);
  raw = __atomic_load_n(&o->marked, __ATOMIC_RELAXED);
  return raw == LUA_TASK_PAGE_MARK ? mark : raw;
}

lu_byte luaC_materializemark (const GCObject *o) {
  LuaAllocBlock *block = cast(LuaAllocBlock *, o) - 1;
  LuaAllocPage *page = luaMP_page(block);
  Table *table = gco2t(cast(GCObject *, o));
  lu_byte mark = LUA_TASK_PAGE_MARK, inherited;
  uint64_t state;
  lua_assert(o->tt == LUA_VTABLE && page != NULL);
  if (luaMP_taskprivate(page)) return 0;
  inherited = pagemark(page, block, 1);
  /* Retire the nursery state without overwriting a weak mode installed by
  ** another owner. All competing first readers use the same page mark. */
  state = __atomic_load_n(&table->gcstate, __ATOMIC_RELAXED);
  if ((state & LUA_TASK_PAGE_STATE) == LUA_TASK_PAGE_STATE)
    __atomic_compare_exchange_n(&table->gcstate, &state, 0, 0,
                                 __ATOMIC_RELAXED, __ATOMIC_RELAXED);
  if (__atomic_compare_exchange_n(&table->marked, &mark, inherited, 0,
                                   __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return inherited;
  return mark;
}

static void reallymarkobject (global_State *g, GCObject *o) {
  if (claimmark(g, o)) {
    if (luaC_markstate(g) & LUA_MARK_ACTIVE)
      __atomic_fetch_add(&g->trace_changes, 1, __ATOMIC_RELAXED);
    luaC_linktrace(g, o);
  }
}

/* The trace coordinator seeds the queues before admitting scanners.
** Concurrent batches publish under trace_mutex. Strings are immutable
** leaves and all other payloads are queued for a scanner. */
void luaC_linktrace (global_State *g, GCObject *o) {
  if (novariant(o->tt) == LUA_TSTRING) {
    g->GCmarked += luaC_objsize(o);
    nw2black(o);
  }
  else if (o->tt == LUA_VTABLE && (luaC_markstate(g) & LUA_MARK_ACTIVE))
    luaC_queuetracepage(g, o);
  else {
    *luaC_graylink(o) = g->gray;
    g->gray = o;
  }
}

static void queuework (LuaTraceList *list, GCObject *object) {
  GCObject **next = luaC_graylink(object);
  if (list->head == NULL) list->tail = next;
  *next = list->head;
  list->head = object;
}

static void linkwork (LuaTraceList *list, GCObject *object) {
  lua_assert(!isgray(object));
  queuework(list, object);
  set2gray(object);
}

/* An empty table has no edges. A scalar record has only its immutable key
** descriptor. Validate the image before finishing either claim. A later
** layout change or reference store uses the normal post-scan barriers. */
l_sinline LUA_ARM_INLINE int leaflayout (global_State *g, Table *table,
                                         LuaRecordShape *shape) {
  uint64_t sequence = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  Node *nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  LuaRecordShape keys = luaH_recordshape(nodes);
  uintptr_t image, sharing;
  uint64_t state;
  if ((nodes != &luaH_dummynode && keys == 0) ||
      (sequence & (1 | LUA_TABLE_SPLIT_VALUES)))
    return 0;
  image = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
  if (keys == 0) {
    if (image != 0) return 0;
  }
  else if ((image & (LUA_RECORD_TAGS | LUA_RECORD_BACKING)) != LUA_RECORD_TAGS ||
           (image & (luaH_recordtagbits(0, BIT_ISCOLLECTABLE) |
                     luaH_recordtagbits(1, BIT_ISCOLLECTABLE) |
                     luaH_recordtagbits(2, BIT_ISCOLLECTABLE) |
                     luaH_recordtagbits(3, BIT_ISCOLLECTABLE))))
    return 0;
  if (__atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL)
    return 0;
  sharing = __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE);
  /* Promotion can temporarily add another edge to the table. */
  if ((sharing & LUA_OBJECT_SHARED) && sharing != LUA_OBJECT_SHARED)
    return 0;
  state = luaC_tablestate(table);
  if (!luaH_samelayout(table, sequence)) return 0;
  if (luaC_weakvalid(g, state)) {
    if (luaC_weakmode(state) != 0) return 0;
  }
  else luaC_settablestate(table, luaC_weakstamp(g));
  *shape = keys;
  return 1;
}

l_sinline LUA_ARM_INLINE int stampleaf (LuaTraceWork *work, Table *table,
    unsigned state, lu_byte expected, int promotable, unsigned packedsize) {
  lu_byte next = luaC_stamp(state, expected);
  int promote = promotable && (state & LUA_MARK_YOUNG) &&
                (next & AGEBITS) == G_SURVIVAL;
  /* Publish the old age with the mark. A concurrent young-edge store
  ** either dirties the survivor first or remembers the new old owner. */
  if (promote) next = cast_byte((next & ~AGEBITS) | G_OLD);
  if (!__atomic_compare_exchange_n(&table->marked, &expected, next, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return 0;
  lu_mem bytes = sizeof(Table) + luaH_inlinebytes(table);
  if (packedsize != 0) bytes += luaH_arraybytes(packedsize);
  work->marked += bytes;
  if (promote) work->promoted += bytes;
  return 1;
}

/* A scalar record has only its layout edge. Empty tables, a single inline
** scalar and packed integer arrays have no edges. Validate the layout before
** stamping the table directly. Later reference stores use the usual barriers. */
l_sinline LUA_ARM_INLINE int markscalar (LuaTraceWork *work, Table *table, unsigned state,
                          lu_byte marked, LuaRecordShape *shape) {
  uint64_t sequence, mode;
  unsigned size = 0;
  Node *nodes;
  if (marked & bit2mask(QUEUEDBIT, FINALIZEDBIT)) return 0;
  sequence = __atomic_load_n(&table->sequence, __ATOMIC_ACQUIRE);
  if (sequence & (1 | LUA_TABLE_SPLIT_VALUES)) return 0;
  nodes = __atomic_load_n(&table->node, __ATOMIC_ACQUIRE);
  if (nodes != &luaH_dummynode) {
    LuaRecordShape keys;
    int promotable;
    if (luaH_recordshape(nodes) == 0 || !leaflayout(work->global, table, &keys) ||
        keys == 0) return 0;
    /* A survivor whose sole edge already leads to old storage does not
    ** need a later generational scan to classify that edge. */
    promotable = (state & LUA_MARK_YOUNG) && (marked & AGEBITS) == G_SURVIVAL &&
                 isold(luaH_recordobject(keys));
    if (!stampleaf(work, table, state, marked, promotable, 0)) return 0;
    *shape = keys;
    return 1;
  }
  if (__atomic_load_n(&table->metatable, __ATOMIC_ACQUIRE) != NULL ||
      __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) != LUA_OBJECT_SHARED)
    return 0;
  if (sequence & LUA_TABLE_INTEGER_ARRAY) {
    /* Packed cells live in a separate allocation. A reference store must
    ** first widen the layout, so the capacity alone accounts for the array. */
    size = __atomic_load_n(&table->asize, __ATOMIC_ACQUIRE);
  }
  else {
    uintptr_t image = __atomic_load_n(&table->arraydata, __ATOMIC_ACQUIRE);
    if (image != 0 &&
        (table->inline_bytes != LUA_TABLE_FIRST_BYTES ||
         image != cast(uintptr_t, luaH_firstarray(table)) ||
         (__atomic_load_n(arraytag(cast(Value *, image), 0), __ATOMIC_ACQUIRE) &
          BIT_ISCOLLECTABLE)))
      return 0;
  }
  mode = luaC_tablestate(table);
  if ((luaC_weakvalid(work->global, mode) && luaC_weakmode(mode) != 0) ||
      !luaH_samelayout(table, sequence))
    return 0;
  return stampleaf(work, table, state, marked, 1, size);
}

l_sinline void markstring (LuaTraceWork *work, GCObject *object,
                            unsigned state, lu_byte marked) {
  do {
    lu_byte stamp = luaC_stamp(state, marked);
    lua_assert(!testbit(marked, QUEUEDBIT));
    if (__atomic_compare_exchange_n(&object->marked, &marked, stamp, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      work->claims++;
      work->marked += luaS_size(gco2ts(object));
      return;
    }
  } while (luaC_unmarked(state, marked));
}

#if LUA_ARM_VARIANTS
luaAT_entry(static __attribute__((noinline)), void, markwork,
            (LuaTraceWork *work, GCObject *object), (work, object)) {
#else
static void markwork (LuaTraceWork *work, GCObject *object) {
#endif
  unsigned state = luaC_markstate(work->global);
  lu_byte marked;
  LuaRecordShape keys = 0;
  if (luaC_taskobject(object)) return;
  marked = __atomic_load_n(&object->marked, __ATOMIC_RELAXED);
  if (marked == LUA_TASK_PAGE_MARK) {
    if (!luaC_unmarked(state, luaC_peekpagemark(object))) return;
    marked = luaC_materializemark(object);
  }
  if (!luaC_unmarked(state, marked)) return;
  if (object->tt == LUA_VTABLE && work->phase == TRACE_MARK &&
      markscalar(work, gco2t(object), state, marked, &keys)) {
    if (keys != 0 && keys != work->record_shape) {
      markwork(work, luaH_recordobject(keys));
      work->record_shape = keys;
    }
    work->claims++;
    return;
  }
  /* Immutable strings have no gray work or link to publish. The winner
  ** stamps the leaf directly and accounts its bytes in this trace batch. */
  if (novariant(object->tt) == LUA_TSTRING) {
    markstring(work, object, state, marked);
    return;
  }
  if (!claimwhite(state, object, marked)) return;
  work->claims++;
  if (object->tt == LUA_VTABLE && work->phase == TRACE_MARK &&
      leaflayout(work->global, gco2t(object), &keys)) {
    if (keys != 0 && keys != work->record_shape) {
      markwork(work, luaH_recordobject(keys));
      work->record_shape = keys;
    }
    work->marked += sizeof(Table) + luaH_inlinebytes(gco2t(object));
    luaC_finishstrong(work, object, keys == 0 &&
                      (luaC_markstate(work->global) & LUA_MARK_YOUNG));
  }
  else if (work->local_remaining != 0) {
    work->local_remaining--;
    *luaC_graylink(object) = work->local;
    work->local = object;
  }
  else if (object->tt == LUA_VTABLE) luaC_stagetracepage(work, object);
  else queuework(&work->gray, object);
}

static void __attribute__((noinline))
scanrootsnapshot (LuaTraceWork *work, LuaRootSnapshot *snapshot) {
  enum { SNAPSHOT_BATCH = 512 };
  const uintptr_t *roots = cast(const uintptr_t *, snapshot + 1);
  unsigned i, first = snapshot->next_root;
  unsigned end = first + SNAPSHOT_BATCH;
  if (end > snapshot->count) end = snapshot->count;
  for (i = first; i < end; i++)
    markwork(work, cast(GCObject *, roots[i] & ~LUA_TASK_ROOT_FLAGS));
  work->scanned += (end - first) * sizeof(uintptr_t);
  snapshot->next_root = end;
  if (end < snapshot->count) queuework(&work->gray, obj2gco(snapshot));
  else {
    work->marked += cast(l_mem, snapshot->marked_bytes);
    nw2black(snapshot);
  }
}

l_sinline LuaAllocPage *leafpage (GCObject *object) {
  if (object->tt != LUA_VTABLE) return NULL;
  return luaA_ownerpage(__atomic_load_n(&gco2t(object)->sharing, __ATOMIC_ACQUIRE));
}

/* An attached slot holds one of G_NEW, G_SURVIVAL or G_OLD. */
l_sinline uint64_t leafwhite (uint64_t word, uint64_t stamp, int young) {
  uint64_t changed = word ^ stamp;
  if (young) return (changed >> MINORBIT) & ~(word >> 2);
  return ((changed >> MAJOR0BIT) | (changed >> MAJOR1BIT)) &
         ((word >> MAJOR0BIT) | (word >> MAJOR1BIT));
}

/* The compare-exchange orders marking against a writer taking ownership
** of the lane. Detached objects still need the ordinary traversal. */
l_sinline unsigned markleafword (uint64_t *stamp, uint64_t lanes,
                                  unsigned state, int *young,
                                  unsigned *claims) {
  int minor = (state & LUA_MARK_YOUNG) != 0;
  unsigned bits = minor ? bitmask(MINORBIT) : MARKSTAMPS | AGEBITS;
  uint64_t current = LUA_PAGE_MARK_LANES * (state & bits);
  uint64_t before = __atomic_load_n(stamp, __ATOMIC_RELAXED);
  uint64_t selected, detached, after;
  do {
    detached = (before >> LUA_PAGE_MARK_DETACHED_BIT) & lanes;
    selected = (lanes ^ detached) & leafwhite(before, current, minor);
    after = (before & ~(selected * bits)) | (selected * (state & bits));
  } while (selected != 0 &&
           !__atomic_compare_exchange_n(stamp, &before, after, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
  *claims += luaMP_countmarks(selected);
  if (young != NULL && ((lanes ^ detached) & ~(before >> 2)) != 0)
    *young = 1;
  return luaMP_markbits(detached);
}

l_sinline int markrowrun (LuaTraceWork *work, lua_State *L, GCObject *anchor,
                           unsigned count, int *young, unsigned *claims) {
  LuaAllocBlock *block = cast(LuaAllocBlock *, anchor) - 1;
  LuaAllocPage *page = luaMP_page(block);
  uint64_t *marks;
  unsigned first, state;
  if (page == NULL || (marks = luaMP_leafmarks(page)) == NULL) return 0;
  if (luaMP_taskprivate(page)) {
    if (young != NULL) *young = 1;
    return 1;
  }
  first = luaMP_slotindex(page, block);
  if (count > page->capacity - first) return 0;
  state = luaC_markstate(L != NULL ? G(L) : work->global);
  while (count != 0) {
    unsigned start = first % 8, span = 8 - start, fallback;
    uint64_t lanes;
    if (span > count) span = count;
    lanes = luaMP_markmask(start, span);
    fallback = markleafword(&marks[first / 8], lanes, state, young, claims);
    while (fallback != 0) {
      unsigned slot = first - start + cast_uint(__builtin_ctz(fallback));
      GCObject *object = cast(GCObject *, luaMP_slotblock(page, slot) + 1);
      if (young != NULL && !*young && !isold(object)) *young = 1;
      if (L != NULL) luaC_traceobject(L, object);
      else markwork(work, object);
      fallback &= fallback - 1;
    }
    first += span;
    count -= span;
  }
  return 1;
}

int luaC_tracerowrun (LuaTraceWork *work, GCObject *anchor, unsigned count,
                       int *young) {
  unsigned claims = 0;
  int found = markrowrun(work, NULL, anchor, count, young, &claims);
  work->claims += claims;
  work->marked += cast(l_mem, claims) * LUA_TABLE_BARE_BYTES;
  return found;
}

int luaC_preserverowrun (lua_State *L, GCObject *anchor, unsigned count,
                          lu_mem *total) {
  unsigned claims = 0;
  int found = markrowrun(NULL, L, anchor, count, NULL, &claims);
  *total += claims;
  return found;
}

/* One exchange marks contiguous leaf slots in an eight-byte word.
** Detaching a slot for mutation makes its lane unavailable to this path. */
static void __attribute__((noinline)) markpageleaves (
    LuaTraceWork *work, GCObject **objects, unsigned count) {
  unsigned i = 0, state = luaC_markstate(work->global), claims = 0;
  while (i < count) {
    GCObject *object = objects[i];
    LuaAllocPage *page = leafpage(object);
    if (page == NULL) {
      markwork(work, object);
      i++;
    }
    else if (luaMP_taskprivate(page)) i++;
    else {
      const LuaAllocBlock *block = cast(const LuaAllocBlock *, object) - 1;
      unsigned slot = luaMP_slotindex(page, block);
      unsigned start = slot % 8, span = 1;
      unsigned end = 8 - start;
      ptrdiff_t stride = cast(ptrdiff_t, sizeof(*block) + page->blockbytes);
      uintptr_t address = cast(uintptr_t, object);
      uintptr_t next;
      int reverse = start != 0 && i + 1 < count &&
                    cast(uintptr_t, objects[i + 1]) == address - stride;
      uint64_t lanes;
      unsigned fallback;
      lua_assert(luaMP_page(block) == page && luaMP_leafmarks(page) != NULL);
      if (reverse) {
        stride = -stride;
        end = start + 1;
      }
      else if (end > page->capacity - slot) end = page->capacity - slot;
      if (end > count - i) end = count - i;
      next = address + stride;
      while (span < end && cast(uintptr_t, objects[i + span]) == next) {
        next += stride;
        span++;
      }
      lanes = luaMP_markmask(reverse ? start + 1 - span : start, span);
      fallback = markleafword(&luaMP_leafmarks(page)[slot / 8], lanes, state,
                             NULL, &claims);
      while (fallback != 0) {
        unsigned lane = cast_uint(__builtin_ctz(fallback));
        markwork(work, objects[i + (reverse ? start - lane : lane - start)]);
        fallback &= fallback - 1;
      }
      i += span;
    }
  }
  work->claims += claims;
  work->marked += cast(l_mem, claims) * LUA_TABLE_BARE_BYTES;
}

void luaC_traceedges (LuaTraceWork *work, GCObject **objects, unsigned count) {
  unsigned i;
  unsigned state = luaC_markstate(work->global);
  /* A current major stamp needs no further work. Check a group at a time
  ** so independent header loads can overlap. Deferred page marks have
  ** zero major bits and still go through the ordinary marking path. */
  if (!(state & LUA_MARK_YOUNG)) {
    while (count >= 8) {
      unsigned different =
        __atomic_load_n(&objects[0]->marked, __ATOMIC_RELAXED) ^ state;
      if (different & MAJORBITS) break;
      for (i = 1; i < 8; ++i)
        different |= __atomic_load_n(&objects[i]->marked, __ATOMIC_RELAXED) ^ state;
      if (different & MAJORBITS) break;
      count -= 8;
      objects += 8;
    }
    if (count == 0) return;
  }
  /* Hash order can scatter a validated batch across unrelated pages.
  ** Issue independent requests before the first header load or mark. */
  for (i = 0; i < count; ++i) __builtin_prefetch(objects[i], 0, 3);
  if (count != 0 && work->phase == TRACE_MARK && leafpage(objects[0]) != NULL) {
    markpageleaves(work, objects, count);
    return;
  }
  /* A batch retains its mark epoch. Interned strings never belong to
  ** a task nursery and cannot have a deferred page stamp. */
  for (i = 0; i < count; i++) {
    GCObject *object = objects[i];
    if (object->tt == LUA_VSHRSTR) {
      lu_byte marked = __atomic_load_n(&object->marked, __ATOMIC_RELAXED);
      if (luaC_unmarked(state, marked)) markstring(work, object, state, marked);
    }
    else markwork(work, object);
  }
}

/* Only a payload scan consumes a remembered age. A write during marking
** needs both subsequent minor scans even if this scan sees the write. */
l_sinline unsigned scannedage (unsigned age) {
  if (age == G_TOUCHED0) return G_TOUCHED1;
  if (age == G_TOUCHED1) return G_TOUCHED2;
  if (age == G_TOUCHED2) return G_OLD;
  return age;
}

/* Retain link ownership until both age consumption and the remembered-list
** decision are committed. A writer either updates the age of our queued
** owner, or claims a released link; it can never publish our private link. */
luaAT_entry(, void, luaC_finishstrong,
            (LuaTraceWork *work, GCObject *object, int old_edges),
            (work, object, old_edges)) {
  lu_byte marked = getmarked(object), changed;
  int remember;
  do {
    unsigned age = marked & AGEBITS;
    if (luaC_kind(work->global) == KGC_GENMINOR) {
      if (old_edges && age == G_SURVIVAL) age = G_SURVIVAL_CLEAN;
      else age = scannedage(age);
    }
    remember = luaC_kind(work->global) == KGC_GENMINOR &&
               (age == G_TOUCHED1 || age == G_TOUCHED2);
    changed = cast_byte((marked & ~AGEBITS) | age);
    if (!remember) changed &= cast_byte(~bitmask(QUEUEDBIT));
  } while (!__atomic_compare_exchange_n(&object->marked, &marked, changed, 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  if (remember) queuework(&work->grayagain, object);
}

#define tracevalue(w,v) \
  { if (iscollectable(v)) markwork(w, gcvalue(v)); }
#define tracekey(w,n) \
  { if (keyiscollectable(n)) markwork(w, gckey(n)); }
#define traceobjectN(w,o) \
  { if ((o) != NULL) markwork(w, obj2gco(o)); }


/*
** mark the VM's shared roots
*/
static void markglobalroots (lua_State *L) {
  global_State *g = G(L);
  int i;
  LuaTaskRoot *task;
  LuaParticipation *participant;
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  luaTK_lockroots(g);
  /* The stop already joined new stacks. For an open trace, arm them
  ** and publish any operation roots as we link them below. */
  for (participant = g->world.participants; participant != NULL;
       participant = participant->next) {
    lua_State *thread = participant->thread;
    if (participant->collector ||
        __atomic_load_n(&thread->owned_operations, __ATOMIC_ACQUIRE) != 0 ||
        __atomic_load_n(&thread->operation_roots, __ATOMIC_ACQUIRE) != 0)
      markobject(g, thread);
  }
  luaTK_eachheap(g, task)
    markobject(g, task->thread);
  luaTK_unlockroots(g);
  if (L->world_depth == 0) luaW_armtrace(L);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  {
    Table *pipe = __atomic_load_n(&g->pipe_meta, __ATOMIC_ACQUIRE);
    Table *channel = __atomic_load_n(&g->channel_meta, __ATOMIC_ACQUIRE);
    markobjectN(g, pipe);
    markobjectN(g, channel);
  }
  for (i=0; i < LUA_NUMTYPES; i++) {
    Table *mt = __atomic_load_n(&g->mt[i], __ATOMIC_ACQUIRE);
    markobjectN(g, mt);
  }
  for (i = 0; i < LUA_PACKAGE_KEYS; i++) {
    TString *key = __atomic_load_n(&g->package_keys[i], __ATOMIC_ACQUIRE);
    markobjectN(g, key);
  }
  for (i = 0; i < LUA_DATE_FIELDS; i++) {
    TString *key = __atomic_load_n(&g->date_keys[i], __ATOMIC_ACQUIRE);
    markobjectN(g, key);
  }
  for (i = 0; i < LUA_DEBUG_KEYS; i++) {
    TString *key = __atomic_load_n(&g->debug_keys[i], __ATOMIC_ACQUIRE);
    markobjectN(g, key);
  }
}


static void cleargraylists (global_State *g) {
  lua_assert(g->trace_stacks == NULL && !luaC_pagetracepending(g));
  g->gray = g->grayagain = NULL;
  g->weak = g->allweak = g->ephemeron = NULL;
  g->trace_deferred = NULL;
}

void luaC_waittrace (lua_State *L) {
  if (luaC_tracing(L)) {
    LuaGCFrame frame;
    luaC_entergc(L, &frame);
    luaW_stop(L);
    if (luaC_tracing(L)) atomic(L);
    luaW_start(L);
    luaC_leavegc(L, &frame);
  }
}

/* A packed weak stamp has fewer bits than the trace epoch. On wrap,
** invalidate old caches at the existing quiescent trace boundary. */
static void resetweakstamps (global_State *g) {
  unsigned pool;
  for (pool = luaMP_sizeclass(sizeof(Table)); pool < LUA_ALLOC_BINS; pool++) {
    LuaAllocPage *page;
    size_t blockbytes = luaMP_binbytes(pool);
    size_t stride = sizeof(LuaAllocBlock) + blockbytes;
    if (blockbytes > LUA_TABLE_INLINE_LIMIT &&
        pool != luaMP_sizeclass(sizeof(Table) + LUA_TABLE_FIXED_HASH_BYTES))
      continue;
    for (page = luaMP_poolhead(g, pool); page != NULL; page = page->next) {
      size_t offset, limit = luaMP_slotend(page);
      if (page->state != LUA_PAGE_OPEN || page->sweep_epoch == 0) continue;
      for (offset = LUA_ALLOC_PAGE_HEADER; offset + stride <= limit;
           offset += stride) {
        LuaAllocBlock *block = cast(LuaAllocBlock *, cast_charp(page) + offset);
        Table *table = cast(Table *, block + 1);
        if ((luaMP_header(block) & LUA_BLOCK_COLLECTABLE) &&
            table->tt == LUA_VTABLE &&
            !(luaC_tablestate(table) & NURSERY_TAG))
          luaC_settablestate(table, 0);
      }
    }
  }
  __atomic_store_n(&g->weak_stamp, LUA_WEAK_STAMP_STEP, __ATOMIC_RELAXED);
}

static void publishmarkstate (LuaWorld *world, unsigned mark) {
  LuaWorldControl control = __atomic_load_n(&world->control, __ATOMIC_RELAXED);
  LuaWorldControl next;
  lua_assert(!(mark & ~LUA_WORLD_MARK_MASK));
  do {
    next = (control & ~cast(LuaWorldControl, LUA_WORLD_MARK_MASK)) | mark;
  } while (!__atomic_compare_exchange_n(&world->control, &control, next, 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

enum { FINALIZER_ROOT_SCAN = 1 };

static GCObject *finalizerhead (uintptr_t head) {
  return cast(GCObject *, head & ~cast(uintptr_t, FINALIZER_ROOT_SCAN));
}

/* Close the dequeue fast path before taking a root cursor. A pop that
** already changed the head belongs to an admitted invocation. Its root
** is covered by the following stack rendezvous. */
static void beginpendingfinalizers (global_State *g) {
  uintptr_t head;
  luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
  head = __atomic_load_n(&g->tobefnz, __ATOMIC_ACQUIRE);
  lua_assert(!(head & FINALIZER_ROOT_SCAN));
  while (head != 0 &&
         !__atomic_compare_exchange_n(&g->tobefnz, &head,
              head | FINALIZER_ROOT_SCAN, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
  g->trace_plan.pending = finalizerhead(head);
  luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
}

static void starttrace (lua_State *L, unsigned finish, int user_incremental) {
  global_State *g = G(L);
  unsigned stamps = luaC_markstate(g) & MARKSTAMPS;
  int arming = L->world_depth == 0;
  if ((g->gcstp & GCSTPCLS) && !g->gcemergency) return;
  lua_assert((!arming || (finish != TRACE_GENERATIONAL && luaW_ownsheap(L))) &&
             !luaC_tracing(L) && !luaC_sweeping(L));
  lua_assert(!arming || finish == TRACE_YOUNG ||
             !(luaC_markstate(g) & LUA_MARK_YOUNG));
  /* Stop publishing weak closure-cache entries before their epoch changes.
  ** Allocation and shading switch together once the plan is initialized. */
  if (arming)
    __atomic_fetch_or(&g->world.control, LUA_MARK_ARMING, __ATOMIC_RELEASE);
  if (finish == TRACE_YOUNG) {
    stamps ^= bitmask(MINORBIT);
    stamps |= LUA_MARK_YOUNG;
    /* The preceding sweep left queued roots for the new epoch. Make them
    ** available alongside stack roots at the initial trace boundary. */
    lua_assert(g->gray == NULL && !luaC_pagetracepending(g));
    g->gray = g->grayagain;
    g->grayagain = NULL;
  }
  else {
    unsigned major = stamps & MAJORBITS;
    cleargraylists(g);
    g->GCmarked = 0;
    stamps = (stamps & ~MAJORBITS) |
      (major == MAJORBITS ? bitmask(MAJOR0BIT) : major + bitmask(MAJOR0BIT));
    /* A trace that can enter the nursery stamps its live cohort old
    ** before mutators resume. Writes during the following sweep must
    ** remember edges from that cohort to births outside the sweep. */
    if (finish == TRACE_GENERATIONAL || finish == TRACE_ADAPTIVE ||
        luaC_policy(g) == LUA_GCGEN)
      stamps |= G_OLD;
  }
  __atomic_fetch_add(&g->trace_epoch, 1, __ATOMIC_RELEASE);
  if (l_unlikely(__atomic_add_fetch(&g->weak_stamp, LUA_WEAK_STAMP_STEP,
                                    __ATOMIC_RELAXED) == 0)) {
    lua_assert(!arming);
    resetweakstamps(g);
  }
  __atomic_store_n(&g->trace_weakcutoff, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g->trace_changes, 0, __ATOMIC_RELAXED);
  __atomic_fetch_add(&g->trace_retry, 1, __ATOMIC_RELAXED);
  __atomic_store_n(&g->trace_stalls, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g->trace_ready, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g->trace_workers, 0, __ATOMIC_RELAXED);
  g->trace_deferred = NULL;
  g->trace_plan.again = g->trace_plan.next = NULL;
  g->trace_plan.deferred = g->trace_plan.tail = NULL;
  beginpendingfinalizers(g);
  if (finish != TRACE_YOUNG) g->finobjold1 = NULL;
  g->trace_plan.finalizers = g->finobj != g->finobjold1 ? &g->finobj : NULL;
  g->trace_plan.finalizer_old = NULL;
  g->trace_plan.finalizer_gray = NULL;
  g->trace_plan.finalizer_tail = NULL;
  g->trace_plan.finalizer_new = NULL;
  g->trace_plan.finalizer_newtail = &g->trace_plan.finalizer_new;
  g->trace_plan.displaced.head = NULL;
  g->trace_plan.displaced.tail = &g->trace_plan.displaced.head;
  g->trace_plan.finalizer_cursor = &g->trace_plan.finalizer_new;
  g->trace_plan.penultimate = 0;
  g->trace_plan.finalizer_order = (LuaFinalizerOrder){0};
  g->trace_plan.base_marked = g->GCmarked;
  __atomic_store_n(&g->trace_plan.phase, TRACE_INIT, __ATOMIC_RELAXED);
  g->trace_plan.finish = finish;
  g->trace_plan.roots_pending = arming;
  g->trace_plan.user_incremental = user_incremental;
  publishmarkstate(&g->world,
    stamps | LUA_MARK_ACTIVE | (arming ? LUA_MARK_ARMING : 0));
  if (arming) {
    /* Prepare the root queue before workers can complete the handshake. */
    luaC_initialtrace(L);
    luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
    luaC_readytrace(g);
    luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
    luaW_acktrace(L);
  }
  else luaC_publishtraceplan(g);
}

void luaC_publishtraceplan (global_State *g) {
  /* The arm rendezvous or world stop has settled older allocation batches.
  ** The sweep can subtract that cohort. */
  luaP_begin(g);
  g->GCcyclelive = g->pacer.start;
  __atomic_fetch_add(&g->world.work_epoch, 1, __ATOMIC_RELEASE);
  __atomic_fetch_and(&g->world.control, ~cast(LuaWorldControl, LUA_MARK_ARMING),
                     __ATOMIC_RELEASE);
}

static void endtrace (lua_State *L) {
  global_State *g = G(L);
  lua_assert(L->world_depth != 0 && g->trace_stacks == NULL &&
             !__atomic_load_n(&g->trace_busy, __ATOMIC_ACQUIRE));
  __atomic_fetch_and(&g->world.control, ~cast(LuaWorldControl, LUA_MARK_ACTIVE),
                   __ATOMIC_RELEASE);
  g->trace_weakcutoff = 0;
  luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
  luaQ_wake(&g->trace_changed, &g->trace_waiters);
  luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
}


/*
** mark root set and reset all gray lists, to start a new collection.
** 'GCmarked' is initialized to count the total number of live bytes
** during a cycle.
*/
static void marknativeframes (global_State *g) {
  LuaParticipation *participant;
  LuaCallback *callback;
  lua_State *reclaimer;
  for (participant = g->world.participants; participant != NULL;
       participant = participant->next)
    if (participant->thread->native_depth != 0)
      markobject(g, participant->thread);
  for (reclaimer = __atomic_load_n(&g->world.reclaimers, __ATOMIC_RELAXED);
       reclaimer != NULL; reclaimer = reclaimer->reclaim_next)
    markobject(g, reclaimer);  /* shared queues outlive a suspended driver */
  for (callback = g->callbacks; callback != NULL; callback = callback->next) {
    markvalue(g, &callback->function);
    if (callback->builder != NULL) markobject(g, callback->builder);
    for (LuaCallbackSlot *slot = &callback->first; slot != NULL; slot = slot->next)
      markobject(g, slot->thread);
    markobject(g, callback->close_error);
  }
}

static void restartcollection (lua_State *L, global_State *g, unsigned finish) {
  starttrace(L, finish, 0);
  markobject(g, mainthread(g));
  marknativeframes(g);
  markvalue(g, &g->l_registry);
  markglobalroots(L);
}

/* }====================================================== */


/*
** {======================================================
** Traverse functions
** =======================================================
*/


/*
** A remembered owner covers the next two young traces. A marking-time write
** also retains the current trace, which cannot age a black newborn. Advance
** its age only after scanning its payload, while tracing barriers cover
** subsequent writes.
** Sweeping cannot consume an age: a concurrent write may refer to a NEW
** allocation outside that sweep's cohort, which still needs both traces.
*/
static void genlink (LuaTraceWork *work, GCObject *o) {
  lua_assert(isblack(work->global, o));
  if (luaC_kind(work->global) == KGC_GENMINOR &&
      (getage(o) == G_TOUCHED0 || getage(o) >= G_TOUCHED1))
    linkwork(&work->grayagain, o);
}

/* Advance remembered age once per payload scan, including weak tables.
** Convergence passes keep their queue but cannot consume another age. */
static void blacken (LuaTraceWork *work, GCObject *o) {
  nw2black(o);
  if (luaC_kind(work->global) == KGC_GENMINOR) {
    unsigned age = getage(o);
    unsigned next = scannedage(age);
    if (next != age) setage(o, next);
  }
}


/*
** Traverse a table with weak values and link it to proper list. During
** propagate phase, keep it in 'grayagain' list, to be revisited in the
** atomic phase. In the atomic phase, if table has any white value,
** put it in 'weak' list, to be cleared; otherwise, call 'genlink'
** to check table age in generational mode.
*/
static void traverseweakvalue (LuaTraceWork *work, Table *h) {
  global_State *g = work->global;
  unsigned p, parts = luaH_hashparts(h);
  /* if there is array part, assume it may have white values (it is not
     worth traversing it now just to check) */
  int hasclears = luaH_arrayslots(h) > 0 || luaH_recordshape(h->node) != 0;
  for (p = 0; p < parts; ++p) {
    Node *n = luaH_hashnodes(h, p), *limit = n + luaH_nodesize(n);
    LuaIntHash *integers = luaH_partintegers(h, p);
    if (integers != NULL && (integers->flags & (LUA_INT_WIDE | LUA_INT_DIRECTORY)))
      hasclears = 1;
    for (; n < limit; n++) {
      if (isempty(gval(n)))
        clearkey(n);
      else {
        lua_assert(!keyisnil(n));
        tracekey(work, n);
        if (!hasclears && iscleared(work, gcvalueN(gval(n))))
          hasclears = 1;
      }
    }
  }
  if (luaC_state(g) == GCSpropagate)
    linkwork(&work->grayagain, obj2gco(h));
  else if (hasclears)
      linkwork(&work->weak, obj2gco(h));
  else
    genlink(work, obj2gco(h));
}


/*
** Traverse the array part of a table.
*/
static int traversearray (LuaTraceWork *work, Table *h) {
  int marked = 0;  /* true if some object is marked in this traversal */
  unsigned p, parts = luaH_hashparts(h);
  for (p = 0; p < parts; p++) {
    unsigned block;
    Value *array;
    LuaIntHash *root = luaH_partintegers(h, p);
    unsigned index, count = luaH_intleafcount(root);
    for (index = 0; index < count; ++index) {
      LuaIntHash *hash = luaH_intscanleaf(root, index);
      const TValue *values = luaH_intvalues(hash);
      unsigned i;
      if (values == NULL) continue;
      for (i = 0; i < hash->size; ++i) {
        GCObject *o = gcvalueN(&values[i]);
        if (o != NULL && iswhite(work->global, o)) {
          marked = 1;
          markwork(work, o);
        }
      }
    }
    for (block = 0; (array = luaH_nextarrayblock(h, p, &block)) != NULL;) {
      unsigned i, asize = luaH_arraycapacity(array);
      for (i = 0; i < asize; i++) {
        GCObject *o = gcvalarr(array, i);
        if (o != NULL && iswhite(work->global, o)) {
          marked = 1;
          markwork(work, o);
        }
      }
    }
  }
  return marked;
}

static int traverserecord (LuaTraceWork *work, Table *h, LuaRecordShape keys) {
  uintptr_t image = h->arraydata;
  uintptr_t tags = luaH_recordtags(image);
  unsigned i;
  int marked = 0;
  for (i = 0; i < luaH_recordcount(keys); i++) {
    lu_byte tag = luaH_recordtag(tags, i);
    if (tag == LUA_RECORD_WIDE || (tag & BIT_ISCOLLECTABLE)) {
      TValue value = {0};
      tag = luaH_ownedrecordvalue(h, image, i, tag, &value);
      if ((tag & BIT_ISCOLLECTABLE) && iswhite(work->global, gcvalue(&value))) {
        markwork(work, gcvalue(&value));
        marked = 1;
      }
    }
  }
  return marked;
}


/*
** Traverse an ephemeron table and link it to proper list. Returns true
** iff any object was marked during this traversal (which implies that
** convergence has to continue). During propagation phase, keep table
** in 'grayagain' list, to be visited again in the atomic phase. In
** the atomic phase, if table has any white->white entry, it has to
** be revisited during ephemeron convergence (as that key may turn
** black). Otherwise, if it has any white key, table has to be cleared
** (in the atomic phase). In generational mode, some tables
** must be kept in some gray list for post-processing; this is done
** by 'genlink'.
*/
static int traverseephemeron (LuaTraceWork *work, Table *h, int inv) {
  global_State *g = work->global;
  int hasclears = 0;  /* true if table has white keys */
  int hasww = 0;  /* true if table has entry "white-key -> white-value" */
  unsigned p, parts = luaH_hashparts(h);
  LuaRecordShape keys = luaH_recordshape(h->node);
  /* Compact records have only short-string keys, which are never weak. */
  int marked = keys != 0 ? traverserecord(work, h, keys)
                            : traversearray(work, h);
  /* Alternate direction between convergence rounds to shorten long chains. */
  for (p = 0; p < parts; ++p) {
    Node *nodes = luaH_hashnodes(h, inv ? parts - 1 - p : p);
    unsigned i, size = luaH_nodesize(nodes);
    for (i = 0; i < size; i++) {
      Node *n = nodes + (inv ? size - 1 - i : i);
      if (isempty(gval(n)))
        clearkey(n);
      else if (iscleared(work, gckeyN(n))) {
        hasclears = 1;
        if (valiswhite(g, gval(n))) hasww = 1;
      }
      else if (valiswhite(g, gval(n))) {
        marked = 1;
        markwork(work, gcvalue(gval(n)));
      }
    }
  }
  /* link table into proper list */
  if (luaC_state(g) == GCSpropagate)
    linkwork(&work->grayagain, obj2gco(h));
  else if (hasww)  /* table has white->white entries? */
    linkwork(&work->ephemeron, obj2gco(h));
  else if (hasclears)  /* table has white keys? */
    linkwork(&work->allweak, obj2gco(h));
  else
    genlink(work, obj2gco(h));
  return marked;
}


static void traversestrongtable (LuaTraceWork *work, Table *h) {
  unsigned p, parts = luaH_hashparts(h);
  LuaRecordShape keys = luaH_recordshape(h->node);
  if (keys != 0) {
    traverserecord(work, h, keys);
    genlink(work, obj2gco(h));
    return;
  }
  traversearray(work, h);
  for (p = 0; p < parts; ++p) {
    Node *n = luaH_hashnodes(h, p), *limit = n + luaH_nodesize(n);
    for (; n < limit; n++) {
      if (isempty(gval(n)))
        clearkey(n);
      else {
        lua_assert(!keyisnil(n));
        tracekey(work, n);
        tracevalue(work, gval(n));
      }
    }
  }
  genlink(work, obj2gco(h));
}


/*
** (result & 1) iff weak values; (result & 2) iff weak keys.
*/
static int cachemode (global_State *g, Table *h, const TValue *mode) {
  int result;
  if (mode == NULL || !ttisstring(mode))
    result = 0;  /* ignore non-string modes */
  else {
    const char *smode = getstr(tsvalue(mode));
    const char *weakkey = strchr(smode, 'k');
    const char *weakvalue = strchr(smode, 'v');
    result = ((weakkey != NULL) << 1) | (weakvalue != NULL);
  }
  if (luaC_markstate(g) & LUA_MARK_ACTIVE) {
    unsigned cutoff = __atomic_load_n(&g->trace_weakcutoff, __ATOMIC_RELAXED);
    uint64_t state = luaC_weakstamp(g) |
      cast(uint64_t, result << LUA_WEAK_MODE_SHIFT);
    if (cutoff & 1) state |= LUA_WEAK_VALUES_LATE;
    luaC_settablestate(h, state);
  }
  return result;
}

static int getmode (global_State *g, Table *h) {
  TValue mode;
  if (luaC_markstate(g) & LUA_MARK_ACTIVE) {
    uint64_t state = luaC_tablestate(h);
    if (luaC_weakvalid(g, state)) return cast_int(luaC_weakmode(state));
  }
  return cachemode(g, h, luaT_gettmunlocked(h->metatable, TM_MODE,
                                           g->tmname[TM_MODE], &mode));
}

/* The table owner freezes its mode; its metatable only needs a validated read.
** Collectors must not claim an otherwise private, strong metatable. */
static int preparemode (lua_State *L, Table *h) {
  TValue mode;
  Table *meta = h->metatable;
  if (luaC_weakvalid(G(L), luaC_tablestate(h)))
    return 1;
  if (meta == NULL) setnilvalue(&mode);
  else if (!luaH_readshortstr(G(L), NULL, meta, G(L)->tmname[TM_MODE], &mode)) {
    if (luaA_lockowner(&meta->access) != luaX_token(L))
      return 0;
    /* A nested collection borrows this execution's stable partial image. */
    getmode(G(L), h);
    return 1;
  }
  cachemode(G(L), h, &mode);
  return 1;
}


static void traversetable (LuaTraceWork *work, Table *h) {
  global_State *g = work->global;
  LuaRecordShape keys = luaH_recordshape(h->node);
  traceobjectN(work, h->metatable);
  if (keys != 0) markwork(work, luaH_recordobject(keys));
  switch (getmode(g, h)) {
    case 0:  /* not weak */
      traversestrongtable(work, h);
      break;
    case 1:  /* weak values */
      traverseweakvalue(work, h);
      break;
    case 2:  /* weak keys */
      traverseephemeron(work, h, 0);
      break;
    case 3:  /* all weak; nothing to traverse */
      if (luaC_state(g) == GCSpropagate)
        linkwork(&work->grayagain, obj2gco(h));
      else
        linkwork(&work->allweak, obj2gco(h));
      break;
  }
}


static void capturevalue (const TValue *value, GCObject **edges, unsigned *n) {
  lu_byte tag = __atomic_load_n(&value->tt_, __ATOMIC_ACQUIRE);
  if (tag & BIT_ISCOLLECTABLE)
    __atomic_load(&value->value_.gc, &edges[(*n)++], __ATOMIC_ACQUIRE);
}

/* Raw pointer representations only. Following them belongs after validation. */
unsigned luaC_objectchunk (GCObject *object, unsigned first, unsigned count,
                           GCObject **edges) {
  unsigned i, n = 0;
  if (object->tt == LUA_VLCL) {
    LClosure *closure = gco2lcl(object);
    if (first == 0) {
      Proto *proto = __atomic_load_n(&closure->p, __ATOMIC_ACQUIRE);
      if (proto != NULL) edges[n++] = cast(GCObject *, proto);
    }
    for (i = first; i < first + count; i++) {
      UpVal *cell = __atomic_load_n(&closure->upvals[i], __ATOMIC_ACQUIRE);
      if (cell != NULL) edges[n++] = cast(GCObject *, cell);
    }
  }
  else if (object->tt == LUA_VCCL) {
    CClosure *closure = gco2ccl(object);
    for (i = first; i < first + count; i++)
      capturevalue(&closure->upvalue[i], edges, &n);
  }
  else if (object->tt == LUA_VUSERDATA) {
    Udata *userdata = gco2u(object);
    if (first == 0) {
      Table *meta = __atomic_load_n(&userdata->metatable, __ATOMIC_ACQUIRE);
      if (meta != NULL) edges[n++] = cast(GCObject *, meta);
    }
    for (i = first; i < first + count; i++)
      capturevalue(&userdata->uv[i].uv, edges, &n);
  }
  else {
    UpVal *cell = gco2upv(object);
    if (__atomic_load_n(&cell->integer, __ATOMIC_ACQUIRE) == 0)
      capturevalue(&cell->value, edges, &n);
  }
  return n;
}

static void traverseudata (LuaTraceWork *work, Udata *u) {
  int i;
  traceobjectN(work, u->metatable);
  for (i = 0; i < u->nuvalue; i++)
    tracevalue(work, &u->uv[i].uv);
  genlink(work, obj2gco(u));
}

static void traverseCclosure (LuaTraceWork *work, CClosure *cl) {
  int i;
  for (i = 0; i < cl->nupvalues; i++)  /* mark its upvalues */
    tracevalue(work, &cl->upvalue[i]);
  genlink(work, obj2gco(cl));
}

/*
** Traverse a Lua closure, marking its prototype and its upvalues.
** (Both can be NULL while closure is being created.)
*/
static void traverseLclosure (LuaTraceWork *work, LClosure *cl) {
  int i;
  traceobjectN(work, cl->p);
  for (i = 0; i < cl->nupvalues; i++) {  /* visit its upvalues */
    UpVal *uv = cl->upvals[i];
    traceobjectN(work, uv);
  }
  genlink(work, obj2gco(cl));
}


/* An old thread may acquire young references without a heap write barrier.
** Snapshot its stack once per epoch and remember it for the next minor. */
static int scanthread (lua_State *L, LuaTraceWork *work, GCObject *o,
                       int quiescent) {
  global_State *g = G(L);
  lua_State *thread = gco2th(o);
  if (__atomic_load_n(&thread->trace_snapshot, __ATOMIC_ACQUIRE) !=
      luaC_traceepoch(g)) {
    int reservation = quiescent ? 2 : luaX_trytracestack(thread);
    if (reservation == 0) {
      if (!luaC_snapshotparked(L, thread)) return 0;
    }
    else {
      luaC_snapshot(L, thread);
      luaX_endreserve(thread, reservation);
    }
  }
  work->marked += cast(l_mem, thread->trace_bytes);
  blacken(work, o);
  if (luaC_kind(g) == KGC_GENMINOR && isold(o)) linkwork(&work->grayagain, o);
  return 1;
}


static int scanproto (lua_State *L, LuaTraceWork *work, GCObject *o,
                      int quiescent) {
  global_State *g = G(L);
  Proto *proto = gco2p(o);
  lua_State *builder = __atomic_load_n(&proto->builder, __ATOMIC_ACQUIRE);
  int reservation = builder != NULL && !quiescent
    ? luaX_tryreserve(builder) : 2;
  if (reservation == 0) {
    /* Even a cached snapshot needs stable ownership while consuming its
    ** remembered age. The parked builder cannot resume under this mutex. */
    luaX_checksync(pthread_mutex_lock(&g->world.mutex));
    if (!__atomic_load_n(&builder->root_waiting, __ATOMIC_RELAXED)) {
      luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
      return 0;
    }
  }
  if (builder != NULL) luaC_traceobject(L, obj2gco(builder));
  luaC_snapshotproto(L, proto);
  work->marked += cast(l_mem, proto->trace_bytes);
  blacken(work, o);
  genlink(work, o);
  if (reservation == 0)
    luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  else if (builder != NULL) luaX_endreserve(builder, reservation);
  return 1;
}


/* The collector owns a stable payload through quiescence or a reservation.
** Establish weak mode before charging or blackening a table. */
static int scanowned (lua_State *L, LuaTraceWork *work, GCObject *o,
                      int quiescent) {
  if (o->tt == LUA_VTABLE) {
    if (quiescent) luaH_syncatomic(gco2t(o));
    else if (!preparemode(L, gco2t(o))) return 0;
  }
  work->marked += luaC_objsize(o);
  blacken(work, o);
  switch (o->tt) {
    case LUA_VTABLE: traversetable(work, gco2t(o)); break;
    case LUA_VUSERDATA: traverseudata(work, gco2u(o)); break;
    case LUA_VLCL: traverseLclosure(work, gco2lcl(o)); break;
    case LUA_VCCL: traverseCclosure(work, gco2ccl(o)); break;
    default: lua_assert(0); break;
  }
  return 1;
}


/* Return zero to defer the object. Concurrent readers can also return
** a negative result to request a scan under stable ownership. */
static int scantrace (lua_State *L, LuaTraceWork *work, GCObject *o,
                      int quiescent) {
  int scanned, reservation;
  uintptr_t *sharing = luaA_sharing(o);
  if (sharing != NULL) {
    uintptr_t state = __atomic_load_n(sharing, __ATOMIC_ACQUIRE);
    GCObject *next = cast(GCObject *, state & ~LUA_OBJECT_SHARED);
    /* An unpublished promotion list is a temporary heap graph. Trace its
    ** links concurrently instead of walking it under root-phase ownership. */
    if ((state & LUA_OBJECT_SHARED) && next != NULL) markwork(work, next);
  }
  if (o->tt == LUA_VTHREAD) return scanthread(L, work, o, quiescent);
  if (o->tt == LUA_VPROTO) return scanproto(L, work, o, quiescent);
  if (l_unlikely(o->tt == LUA_VROOTSNAPSHOT)) {
    scanrootsnapshot(work, gco2roots(o));
    return 1;
  }
  lua_assert(o->tt == LUA_VTABLE || o->tt == LUA_VUPVAL ||
             o->tt == LUA_VLCL || o->tt == LUA_VCCL || o->tt == LUA_VUSERDATA);
  if (!quiescent) {
    scanned = o->tt == LUA_VTABLE ? luaC_scanstrong(L, work, gco2t(o))
                                  : luaC_scanvalues(L, work, o);
    if (scanned >= 0) return scanned;
  }
  if (o->tt == LUA_VUPVAL) {
    UpVal *upvalue = gco2upv(o);
    lua_assert(quiescent);
    if (upvalue->integer == 0) tracevalue(work, &upvalue->value);
    work->marked += sizeof(UpVal);
    blacken(work, o);
    genlink(work, o);
    return 1;
  }
  if (quiescent) return scanowned(L, work, o, 1);
  reservation = luaA_tryscan(L, o);
  if (!reservation) return 0;
  scanned = scanowned(L, work, o, 0);
  luaA_endscan(L, o, reservation);
  return scanned;
}

/* Runnable payload work and phase admission are different resources. An
** empty phase cannot advance behind another metadata owner. Ordinary assists
** keep their debt and retry when either resource changes; no allocation-based
** backoff, lost credit or queued continuation belongs to this check. Producer
** barriers supply payload work even while the phase permit is occupied. */
static int traceavailable (lua_State *L) {
  return luaC_tracerunnable(G(L)) ||
    (__atomic_load_n(&G(L)->trace_busy, __ATOMIC_ACQUIRE) == 0 &&
     !luaC_waitingstacks(G(L)) &&
     !luaW_heapheld(&G(L)->world));
}

void luaC_assisttrace (lua_State *L) {
  global_State *g = G(L);
  LuaGCFrame frame;
  lu_mem budget = L->trace_debt;
  uint64_t epoch = luaC_traceepoch(g);
  unsigned retry;
  unsigned phase;
  int pressure = luaC_cyclepressure(L);
  if (!gcrunning(g) || (budget < LUA_GC_ASSIST_BYTES && !pressure) ||
      luaC_ingc(L) || L->reclaiming ||
      L->world_depth != 0 || L->object_scopes != NULL ||
      luaW_scope(L).heap != 0 || !luaC_tracing(L))
    return;
  /* At the hard limit an allocator must join the in-progress collection,
  ** including its startup handshake. A soft assist can simply retry. */
  if (!luaC_scanready(g) && !pressure) return;
  if (!pressure && !traceavailable(L) && !luaC_needassist(L)) return;
  retry = __atomic_load_n(&g->trace_retry, __ATOMIC_RELAXED);
  phase = luaC_tracephase(g);
  /* Fresh mark work and independently required reclaim work still run.
  ** An empty retry-only slice need not run again on this allocation
  ** stream before an object owner has released access. */
  if (!pressure && (phase == TRACE_EPHEMERONS || phase == TRACE_VALUES ||
                    phase == TRACE_CLEAR) &&
      luaC_watchretries(g) && !luaC_markready(g) &&
      retry == L->trace_retry &&
      __atomic_load_n(&g->trace_ready, __ATOMIC_RELAXED) &&
      !luaC_needassist(L))
    return;
  luaC_entergc(L, &frame);
  /* Earlier cycles can still have physical garbage. A stream of new marking
  ** jobs must not monopolize every allocation assist and starve that storage. */
  if (luaC_needassist(L)) luaC_assistreclaim(L);
  if (pressure || traceavailable(L)) {
    if (pressure || L->assist_epoch ==
        __atomic_load_n(&g->world.work_epoch, __ATOMIC_ACQUIRE)) {
      lu_mem due = pressure ? budget :
        (luaC_scanready(g) ? luaP_budget(L, budget) : 0);
      if (pressure || due != 0) {
        lu_mem worked = tracework(L, epoch, due, pressure);
        if (!pressure && worked == 0 && luaC_watchretries(g))
          L->trace_retry = retry;
      }
      else L->trace_debt = 0;
    }
    else L->trace_debt = 0;
  }
  if (luaC_retired(L) != NULL || L->reclaim_pages) luaC_reclaim(L);
  luaC_leavegc(L, &frame);
}

/* Supply marking capacity even when applications stop allocating. This uses
** the VM's existing safepoints, never another carrier or a retained driver.
** One whole-object batch is the minimum slice; it owns no unpublished work
** when the application resumes. */
void luaC_polltrace (lua_State *L) {
  LuaGCFrame frame;
  if (!luaC_scanready(G(L)) || !gcrunning(G(L)) || luaC_ingc(L) || L->reclaiming ||
      L->world_depth != 0 || L->object_scopes != NULL ||
      luaW_scope(L).heap != 0 || !traceavailable(L))
    return;
  luaC_entergc(L, &frame);
  tracework(L, luaC_traceepoch(G(L)), 1, 0);
  if (luaC_retired(L) != NULL || L->reclaim_pages) luaC_reclaim(L);
  luaC_leavegc(L, &frame);
}



/* A claimed weak table retains its gclist for later weak phases. Its
** allocation link is idle here: the trace has published its cohort, and a
** table born during tracing is black and cannot enter these weak lists. */
static void deferweak (GCObject **head, GCObject **tail, GCObject *object) {
  luaC_allocnext(object) = NULL;
  if (*tail != NULL)
    luaC_allocnext(*tail) = object;
  else *head = object;
  *tail = object;
}

static GCObject *takeweak (GCObject **head, GCObject **tail) {
  GCObject *object = *head;
  *head = luaC_allocnext(object);
  if (*head == NULL) *tail = NULL;
  return object;
}



/* Only an object's actual age can place it in the skipped suffix. Slots
** published near a sweep boundary can age later than their neighbours. */
l_sinline void keepfinalizer (global_State *g, GCObject *object) {
  LuaTracePlan *plan = &g->trace_plan;
  if (plan->finish == TRACE_YOUNG) {
    if (!isold(object)) plan->finalizer_old = NULL;
    else if (plan->finalizer_old == NULL) plan->finalizer_old = object;
  }
  plan->finalizers = object->next != g->finobjold1 ? &object->next : NULL;
}

/* Claims/publication serialize list ownership, never payload scanning. A batch
** stays participating until its discoveries are published; stopping the world
** therefore also joins all scanners before a phase can change. */
/* A marked object cannot become a candidate in this trace. The cursor stays
** at the first possible candidate until strong and weak-value work is done. */
unsigned luaC_skiplivefinalizers (global_State *g, unsigned limit) {
  LuaTracePlan *plan = &g->trace_plan;
  unsigned count = 0;
  while (plan->finalizers != NULL && count < limit &&
         !iswhite(g, *plan->finalizers)) {
    GCObject *object = *plan->finalizers;
    keepfinalizer(g, object);
    count++;
  }
  return count;
}

static uint64_t *finalizerstamp (GCObject *object) {
  LuaAllocBlock *block;
  LuaAllocPage *page;
  lua_assert(object->tt == LUA_VUSERDATA || object->tt == LUA_VTABLE);
  if (object->tt == LUA_VUSERDATA) return &gco2u(object)->finalizer_order;
  block = cast(LuaAllocBlock *, object) - 1;
  page = luaMP_page(block);
  lua_assert(page != NULL && page->pool < LUA_ALLOC_BINS);
  return luaMP_finalizerstamp(page, block);
}

static void observefinalizer (LuaFinalizerOrder *order, GCObject *object) {
  uint64_t stamp = *finalizerstamp(object);
  if (order->first == 0) order->first = stamp;
  else if (order->last < stamp) order->unordered = 1;
  order->last = stamp;
  order->varying |= stamp ^ order->first;
}

l_sinline GCObject **finalizerlink (GCObject *object, int task) {
  return task ? &gco2u(object)->gclist : &object->next;
}

/* Merge by four ticket bits at a time. A shared pass claims at most one
** trace batch, including when promotion introduced many old registrations. */
static unsigned orderfinalizers (LuaFinalizerOrder *order, GCObject **head,
                                 GCObject ***tail, unsigned limit, int task) {
  unsigned work = 0;
  lua_assert(order->unordered && order->varying != 0);
  if (order->input == NULL) order->input = *head;
  while (work < limit && order->unordered) {
    unsigned shift = cast_uint(__builtin_ctzll(order->varying)) & ~3u;
    while (order->input != NULL && work < limit) {
      GCObject *object = order->input;
      GCObject **link = finalizerlink(object, task);
      unsigned digit = cast_uint(*finalizerstamp(object) >> shift) & 15u;
      LuaTraceList *bucket = &order->bucket[digit];
      order->input = *link;
      if (bucket->head == NULL) bucket->head = object;
      else *bucket->tail = object;
      bucket->tail = link;
      work++;
    }
    if (order->input == NULL) {
      unsigned digit = 16;
      GCObject **output = head;
      while (digit != 0) {
        LuaTraceList *bucket = &order->bucket[--digit];
        if (bucket->head != NULL) {
          *output = bucket->head;
          output = bucket->tail;
          bucket->head = NULL;
        }
      }
      *output = NULL;
      *tail = output;
      order->varying &= ~(UINT64_C(15) << shift);
      if (order->varying == 0) order->unordered = 0;
      else order->input = *head;
    }
  }
  return work;
}

static void sortfinalizers (GCObject **head, GCObject ***tail, int task) {
  LuaFinalizerOrder order = {0};
  GCObject *object;
  *tail = head;
  for (object = *head; object != NULL; object = **tail) {
    observefinalizer(&order, object);
    *tail = finalizerlink(object, task);
  }
  while (order.unordered) orderfinalizers(&order, head, tail, UINT_MAX, task);
}

void luaC_readytrace (global_State *g) {
  LuaTracePlan *plan = &g->trace_plan;
  unsigned ready = g->gray != NULL || luaC_pagetracepending(g) || plan->next != NULL ||
    plan->pending != NULL || plan->displaced.head != NULL ||
    (plan->finalizers != NULL &&
      (plan->phase == TRACE_FINALIZERS || !iswhite(g, *plan->finalizers)));
  __atomic_store_n(&g->trace_workers, ready, __ATOMIC_RELEASE);
  __atomic_store_n(&g->trace_ready,
    ready || g->trace_deferred != NULL || plan->deferred != NULL,
    __ATOMIC_RELEASE);
}

/* Check admission hints without borrowing any stack storage. The scan still
** acquires the gate or world.mutex before reading a stack. An offered slot
** and a queued handoff both leave an unowned stack available to a collector. */
static int stackready (global_State *g, GCObject *object) {
  lua_State *thread = gco2th(object);
  return __atomic_load_n(&thread->trace_snapshot, __ATOMIC_SEQ_CST) ==
           luaC_traceepoch(g) ||
         __atomic_load_n(&thread->root_waiting, __ATOMIC_SEQ_CST) ||
         (__atomic_load_n(&thread->stack_gate.word, __ATOMIC_SEQ_CST) &
          ~(LUA_GATE_OFFER_MASK | LUA_GATE_DORMANT | LUA_GATE_WAITING)) == 0;
}

static void finishstackqueue (global_State *g) {
  if (g->trace_stacks == NULL)
    __atomic_fetch_and(&g->world.control, ~cast(LuaWorldControl, LUA_WORLD_STACK_ROOTS),
                       __ATOMIC_SEQ_CST);
}

/* A release may run after its state has been retired. Match the address
** against the current cohort's retained objects before dereferencing it. */
int luaC_readystack (global_State *g, uintptr_t stack) {
  GCObject **link, *object;
  int ready = 0;
  luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
  link = &g->trace_stacks;
  while ((object = *link) != NULL) {
    int match = cast(uintptr_t, object) == stack;
    if ((match || stack == 0) && stackready(g, object)) {
      *link = *luaC_graylink(object);
      *luaC_graylink(object) = g->gray;
      g->gray = object;
      ready = 1;
    }
    else link = luaC_graylink(object);
    if (match) break;
  }
  if (ready) {
    luaC_readytrace(g);
    finishstackqueue(g);
    luaQ_wake(&g->trace_changed, &g->trace_waiters);
  }
  luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
  return ready;
}

/* The trace mutex serializes this cursor with finalizer dequeue.
** New registrations join the list only at a rendezvous. */
static unsigned pendingfinalizers (global_State *g, unsigned limit) {
  LuaTracePlan *plan = &g->trace_plan;
  unsigned count = 0;
  while (plan->pending != NULL && count < limit) {
    GCObject *object = plan->pending;
    count++;
    plan->pending = object->next;
    markobject(g, object);
  }
  if (count != 0 && plan->pending == NULL)
    __atomic_fetch_and(&g->tobefnz, ~cast(uintptr_t, FINALIZER_ROOT_SCAN),
                       __ATOMIC_RELEASE);
  return count;
}

/* A userdata without user values needs no second scan when its only edge
** is already marked. Metatable writes shade both pointers before publishing,
** and a finalized receiver has completed sharing before it enters this list. */
static int markfinalizerleaf (global_State *g, GCObject *object) {
  Udata *u;
  Table *mt;
  if (object->tt != LUA_VUSERDATA || isold(object)) return 0;
  u = gco2u(object);
  if (u->nuvalue != 0) return 0;
  mt = __atomic_load_n(&u->metatable, __ATOMIC_ACQUIRE);
  if (mt != NULL && iswhite(g, mt)) return 0;
  g->GCmarked += cast(l_mem, sizeudata(0, u->len));
  nw2black(object);
  return 1;
}

/* Registration usually publishes in reverse ticket order. Keep that run
** intact. If a delayed publication would cut the run short, replace just
** its last element when the new ticket fits there. Only displaced objects
** need radix passes. Both lists retain the ordinary finalizer links. */
static void selectfinalizer (LuaTracePlan *plan, GCObject *object) {
  GCObject *last = *plan->finalizer_cursor;
  uint64_t stamp = *finalizerstamp(object);
  object->next = NULL;
  if (last == NULL || stamp < *finalizerstamp(last)) {
    if (last != NULL) plan->penultimate = *finalizerstamp(last);
    plan->finalizer_cursor = plan->finalizer_newtail;
    *plan->finalizer_newtail = object;
    plan->finalizer_newtail = &object->next;
    return;
  }
  if (plan->penultimate == 0 || stamp < plan->penultimate) {
    *plan->finalizer_cursor = object;
    plan->finalizer_newtail = &object->next;
    object = last;
  }
  *plan->displaced.tail = object;
  plan->displaced.tail = &object->next;
  observefinalizer(&plan->finalizer_order, object);
}

/* Finish sorting the displaced registrations, then merge by descending
** ticket. Each comparison consumes one item of the same trace budget. */
static unsigned mergefinalizers (LuaTracePlan *plan, unsigned limit) {
  LuaTraceList *other = &plan->displaced;
  unsigned work = 0;
  if (plan->finalizer_order.unordered)
    work = orderfinalizers(&plan->finalizer_order, &other->head,
                            &other->tail, limit, 0);
  while (work < limit && other->head != NULL) {
    GCObject *current = *plan->finalizer_cursor;
    GCObject *next = other->head;
    work++;
    if (current == NULL) {
      *plan->finalizer_newtail = next;
      plan->finalizer_newtail = other->tail;
      other->head = NULL;
      break;
    }
    if (*finalizerstamp(current) > *finalizerstamp(next))
      plan->finalizer_cursor = &current->next;
    else {
      other->head = next->next;
      next->next = current;
      *plan->finalizer_cursor = next;
      plan->finalizer_cursor = &next->next;
    }
  }
  return work;
}

static unsigned discoverfinalizers (global_State *g, unsigned limit) {
  LuaTracePlan *plan = &g->trace_plan;
  unsigned count = 0;
  while (plan->finalizers != NULL && count < limit) {
    GCObject *object = *plan->finalizers;
    if (object == g->finobjold1) {
      plan->finalizers = NULL;
      break;
    }
    count++;
    lua_assert(tofinalize(object));
    /* A weak reader may promote the object concurrently. The colour claim
    ** decides whether discovery or promotion wins, without a racy test/set. */
    if (!claimmark(g, object)) keepfinalizer(g, object);
    else {
      *plan->finalizers = object->next;
      selectfinalizer(plan, object);
      if (markfinalizerleaf(g, object)) continue;
      /* Discover every candidate before tracing their outgoing edges. Doing
      ** so in an earlier batch could hide another unreachable finalizable
      ** object and defer its callback to a later collection. */
      if (plan->finalizer_gray == NULL)
        plan->finalizer_tail = luaC_graylink(object);
      *luaC_graylink(object) = plan->finalizer_gray;
      plan->finalizer_gray = object;
    }
  }
  if (plan->finalizers != NULL && *plan->finalizers == g->finobjold1)
    plan->finalizers = NULL;
  if (plan->finalizers == NULL) plan->finalizer_cursor = &plan->finalizer_new;
  if (plan->finalizers == NULL && plan->finalizer_gray != NULL) {
    *plan->finalizer_tail = g->gray;
    g->gray = plan->finalizer_gray;
    plan->finalizer_gray = NULL;
    plan->finalizer_tail = NULL;
  }
  return count;
}

void luaC_claimtrace (lua_State *L, LuaTraceWork *work, unsigned limit) {
  global_State *g = G(L);
  LuaTracePlan *plan = &g->trace_plan;
  l_mem marked = g->GCmarked;
  work->global = g;
  if (!luaC_scanready(g)) return;
  luaC_drainbarriers(L);
  if (plan->phase == TRACE_PENDING)
    work->scanned += pendingfinalizers(g, limit) * sizeof(GCObject);
  else if (plan->phase == TRACE_FINALIZERS) {
    unsigned finalized = plan->finalizers != NULL
                       ? discoverfinalizers(g, limit) : 0;
    if (plan->finalizers == NULL && plan->displaced.head != NULL &&
        finalized < limit)
      finalized += mergefinalizers(plan, limit - finalized);
    work->scanned += finalized * sizeof(GCObject);
  }
  work->scanned += cast(lu_mem, g->GCmarked - marked);
  if (g->gray == NULL && !luaC_pagetracepending(g) && g->trace_deferred != NULL) {
    g->gray = g->trace_deferred;
    g->trace_deferred = NULL;
  }
  work->phase = TRACE_MARK;
  while (g->gray != NULL && work->count < limit) {
    GCObject *object = g->gray;
    g->gray = *luaC_graylink(object);
    work->objects[work->count++] = object;
  }
  /* Full or emergency collection may close admission while another stack
  ** owns a request. All such stacks are scannable under quiescence. */
  if (g->trace_stacks != NULL && luaW_iscollector(L)) {
    while (g->trace_stacks != NULL && work->count < limit) {
      GCObject *object = g->trace_stacks;
      g->trace_stacks = *luaC_graylink(object);
      work->objects[work->count++] = object;
    }
    finishstackqueue(g);
  }
  work->object_count = work->count;
  if (work->count < limit)
    luaC_claimtracepage(work, limit);
  if (work->count == 0 &&
      (plan->phase == TRACE_EPHEMERONS || plan->phase == TRACE_VALUES ||
       plan->phase == TRACE_CLEAR)) {
    work->phase = plan->phase;
    work->direction = plan->direction;
    while ((plan->next != NULL || plan->deferred != NULL) &&
           work->count < limit) {
      GCObject *object;
      if (plan->next != NULL) {
        object = plan->next;
        plan->next = *luaC_graylink(object);
      }
      else object = takeweak(&plan->deferred, &plan->tail);
      work->objects[work->count++] = object;
    }
    work->object_count = work->count;
  }
  if (work->count != 0)
    __atomic_fetch_add(&g->trace_busy, 1, __ATOMIC_RELAXED);
  else if (plan->phase != TRACE_FINALIZERS)
    work->scanned += luaC_skiplivefinalizers(g, limit) * sizeof(GCObject);
  luaC_readytrace(g);
}

static void deferscan (LuaTraceWork *work, GCObject *object) {
  queuework(object->tt == LUA_VTHREAD ? &work->stacks : &work->deferred, object);
}

void luaC_scantrace (lua_State *L, LuaTraceWork *work, unsigned limit) {
  unsigned index;
  int quiescent = luaW_iscollector(L);
  lua_assert(__atomic_load_n(&G(L)->trace_busy, __ATOMIC_RELAXED));
  lua_assert(work->count <= limit);
  work->local_remaining = limit - work->count;
  for (index = 0; index < work->object_count; index++) {
    GCObject *object = work->objects[index];
    if (work->phase == TRACE_MARK) {
      if (!scantrace(L, work, object, quiescent))
        deferscan(work, object);
    }
    else {
      int reservation = quiescent ? 0 : luaA_tryscan(L, object);
      if (!quiescent && reservation == 0) {
        luaA_watchscan(L, object);
        deferweak(&work->retry, &work->retry_tail, object);
        continue;
      }
      if (quiescent) luaH_syncatomic(gco2t(object));
      if (work->phase == TRACE_EPHEMERONS) {
        nw2black(object);
        if (traverseephemeron(work, gco2t(object), work->direction))
          work->changed = 1;
      }
      else luaC_prepareweak(L, gco2t(object));
      work->scanned += luaC_objsize(object);
      if (reservation) luaA_endscan(L, object, reservation);
    }
  }
  for (index = 0; index < work->page_count; index++) {
    const LuaTracePageSlice *slice = &work->pages[index];
    size_t stride = sizeof(LuaAllocBlock) + slice->page->blockbytes;
    char *first = cast_charp(slice->page) + LUA_ALLOC_PAGE_HEADER +
      slice->word * 64 * stride + sizeof(LuaAllocBlock);
    uint64_t bits = slice->bits;
    do {
      unsigned slot = cast_uint(__builtin_ctzll(bits));
      GCObject *object = cast(GCObject *, first + slot * stride);
      lua_assert(object->tt == LUA_VTABLE && isgray(object));
      if (!scantrace(L, work, object, quiescent))
        deferscan(work, object);
    } while ((bits &= bits - 1) != 0);
  }
  /* Narrow chains can keep scanning within this claim. Wide frontiers
  ** publish their excess discoveries as page bits during the same walk. */
  while (work->local != NULL) {
    GCObject *object = work->local;
    work->local = *luaC_graylink(object);
    if (!scantrace(L, work, object, quiescent))
      deferscan(work, object);
  }
  luaC_flushtracepage(work);
}

static void publishwork (LuaTraceList *list, GCObject **head) {
  if (list->head != NULL) {
    *list->tail = *head;
    *head = list->head;
  }
}

void luaC_publishtrace (lua_State *L, LuaTraceWork *work) {
  global_State *g = G(L);
  LuaTracePlan *plan = &g->trace_plan;
  publishwork(&work->gray, &g->gray);
  publishwork(&work->grayagain, &g->grayagain);
  publishwork(&work->weak, &g->weak);
  publishwork(&work->allweak, &g->allweak);
  publishwork(&work->ephemeron, &g->ephemeron);
  publishwork(&work->deferred, &g->trace_deferred);
  if (work->stacks.head != NULL) {
    GCObject *object = work->stacks.head;
    /* Arm notifications before rechecking. Either a readiness transition
    ** sees the request or this check observes the transition. */
    __atomic_fetch_or(&g->world.control, LUA_WORLD_STACK_ROOTS, __ATOMIC_SEQ_CST);
    do {
      GCObject *next = *luaC_graylink(object);
      GCObject **head = stackready(g, object) ? &g->gray : &g->trace_stacks;
      *luaC_graylink(object) = *head;
      *head = object;
      object = next;
    } while (object != NULL);
    finishstackqueue(g);
  }
  if (work->retry != NULL) {
    luaC_allocnext(work->retry_tail) = plan->deferred;
    if (plan->deferred == NULL) plan->tail = work->retry_tail;
    plan->deferred = work->retry;
  }
  plan->changed |= work->changed;
  plan->base_marked += work->promoted;
  g->GCmarked += work->marked;
  /* Phase decisions join every batch, so claim counts can be published once
  ** with the work rather than contending on one cache line per object. */
  __atomic_fetch_add(&g->trace_changes, work->claims, __ATOMIC_RELAXED);
  __atomic_fetch_sub(&g->trace_busy, 1, __ATOMIC_RELEASE);
  luaC_readytrace(g);
}

/* }====================================================== */


/*
** {======================================================
** Sweep Functions
** =======================================================
*/



/* Trim idle stacks under their own gate. Pin the target before a possible
** allocation wait so a collection cannot retire it. Running owners trim at
** their next VM safepoint. A reclaimer can unlink the next participant
** even within this epoch. Leave the cursor under world.mutex so removal
** can advance it while the trimmer is away. */
static void trimstacks (lua_State *L, uint64_t epoch) {
  global_State *g = G(L);
  LuaWorld *world = &g->world;
  LuaWorldScope scope;
  if (g->gcemergency || L->object_scopes != NULL || luaW_scope(L).heap != 0)
    return;
  scope = luaW_suspend(L);
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  if (luaC_traceepoch(g) == epoch)
    g->trim_cursor = luaW_participants(world);
  while (luaC_traceepoch(g) == epoch && g->trim_cursor != NULL) {
    LuaParticipation *participant = g->trim_cursor;
    lua_State *thread = participant->thread;
    int reservation = 0, trim = 0;
    g->trim_cursor = participant->next;
    if (__atomic_load_n(&thread->trace_snapshot, __ATOMIC_ACQUIRE) == epoch)
      reservation = luaX_tryreserve(thread);
    if (reservation == 0) continue;
    if (!thread->heap_waiting && !thread->object_waiting &&
        !thread->reclaiming && thread->trace_trimmed != thread->trace_snapshot) {
      trim = luaD_cantrimstack(thread);
      if (trim) thread->native_depth++;
      else thread->trace_trimmed = thread->trace_snapshot;
    }
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
    if (trim) {
      if (luaC_traceepoch(g) == epoch) {
        thread->trace_trimmed = thread->trace_snapshot;
        thread->reclaiming = 1;
        luaD_shrinkstack(thread, L);
        luaM_flushdebt(L);
        thread->reclaiming = 0;
      }
      thread->native_depth--;
    }
    luaX_endreserve(thread, reservation);
    luaX_pollrequests(L);
    luaQ_poll(L);
    luaX_checksync(pthread_mutex_lock(&world->mutex));
  }
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  luaW_restore(L, scope, L->native_depth);
}




/*
** Classify one exclusively claimed record. Major survivors need no writes.
** Generational ages advance with a CAS that preserves mutator barriers.
*/
luaAT_entry(, int, luaC_sweepobject,
            (lua_State *L, GCObject *o, unsigned kind, LuaSweepWork *work),
            (L, o, kind, work)) {
  global_State *g = G(L);
  lu_byte marked, changed;
  l_mem bytes = 0;
  int watching, promoted;
  if (isdead(g, o)) {
    int retired = luaC_tryretire(L, o);
    if (retired != SWEEP_LIVE) return retired;
  }
  if (kind == SWEEP_MAJOR) return SWEEP_LIVE;
  marked = getmarked(o);
  if (kind == SWEEP_YOUNG && (marked & AGEBITS) != G_NEW &&
      (marked & AGEBITS) <= G_SURVIVAL_CLEAN) {
    if (o->tt == LUA_VTABLE && !luaW_iscollector(L)) {
      /* Only promotion measures a live table during sweep. Register
      ** before sampling its layout and retain the borrow for the
      ** remaining tables in the batch, even if this one needs a retry. */
      if (!work->borrowing) {
        luaHS_scanbegin(L);
        work->borrowing = 1;
      }
      if (!luaC_tablesize(gco2t(o), &bytes)) return SWEEP_RETRY;
    }
    /* A root or builder can keep changing its storage after its snapshot.
    ** Promotion accounting uses that cycle's stable scanned size. */
    if (o->tt == LUA_VTHREAD) bytes = cast(l_mem, gco2th(o)->trace_bytes);
    else if (o->tt == LUA_VPROTO) bytes = cast(l_mem, gco2p(o)->trace_bytes);
    else if (o->tt != LUA_VTABLE || luaW_iscollector(L))
      bytes = luaC_objsize(o);
  }
  do {
    unsigned age = marked & AGEBITS;
    unsigned next = age;
    int edges = novariant(o->tt) != LUA_TSTRING && o->tt != LUA_VROOTSNAPSHOT &&
                age != G_SURVIVAL_CLEAN;
    promoted = kind == SWEEP_YOUNG && age != G_NEW && age <= G_SURVIVAL_CLEAN;
    if (promoted) next = edges ? G_TOUCHED1 : G_OLD;
    else if (kind == SWEEP_YOUNG && age == G_NEW) next = G_SURVIVAL;
    else if (kind == SWEEP_OLD && age <= G_SURVIVAL_CLEAN) next = G_OLD;
    /* Changing age and claiming the remembered link are one operation.
    ** Mutators can update the age, and must leave our claimed link alone. */
    watching = ((promoted && edges) ||
                (o->tt == LUA_VTHREAD && next > G_SURVIVAL_CLEAN)) &&
               !testbit(marked, QUEUEDBIT);
    changed = cast_byte((marked & ~AGEBITS) | next);
    if (watching) changed |= bitmask(QUEUEDBIT);
    if (changed == marked) break;
  } while (!__atomic_compare_exchange_n(&o->marked, &marked, changed, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED));
  if (promoted) work->addedold += bytes;
  if ((changed & AGEBITS) <= G_SURVIVAL_CLEAN ||
      (watching && o->tt != LUA_VTHREAD)) work->minor_work = 1;
  return watching ? SWEEP_WATCH : SWEEP_LIVE;
}

/* }====================================================== */


/*
** {======================================================
** Finalization
** =======================================================
*/

static void poptaskfinalizer (lua_State *L, Udata *userdata) {
  L->task_owner->heap.finalizers = userdata->gclist;
  userdata->gclist = NULL;
  L->task_finalizable--;
}

/* Transfer the queue root before any operation that can withdraw. */
l_sinline void rootfinalizer (lua_State *L, LuaNativeRoot *root, GCObject *o) {
  lua_assert(tofinalize(o));
  setgcovalue(L, &root->value, o);
  resetbit(o->marked, FINALIZEDBIT);
  luaC_tracepointer(L, o);
}

#if !defined(HARDSTACKTESTS)
/* The caller holds a storage ticket for the current stack. Leave the
** queue unchanged unless the next method can run in a plain C frame. */
lua_CFunction luaC_nextfinalizer (lua_State *L, LuaNativeRoot *root,
                                  unsigned *hint, StkId func) {
  const LuaTaskHeap *heap = luaC_taskheap(L);
  GCObject *next = heap != NULL ? heap->finalizers : NULL;
  Udata *userdata;
  lua_CFunction method;
  if (next == NULL || gethookmask(L) || L->policy != NULL || luaTK_hasstops(L) ||
      L->stack_last.p - (func + 2) <= LUA_MINSTACK ||
      !luaC_taskuserdata(next) || !luaA_local(L, next))
    return NULL;
  userdata = gco2u(next);
  method = luaH_readlightmethod(userdata, G(L)->tmname[TM_GC], hint);
  if (method == NULL) return NULL;
  poptaskfinalizer(L, userdata);
  rootfinalizer(L, root, next);
  setfvalue(s2v(func), method);
  setobj2s(L, func + 1, &root->value);
  L->top.p = func + 2;
  return method;
}
#endif

static void runfinalizercalls (lua_State *L, void *ud) {
#if !defined(HARDSTACKTESTS)
  if (ud != NULL) {
    luaD_callfinalizers(L, cast(LuaNativeRoot *, ud));
    return;
  }
#else
  UNUSED(ud);
#endif
  luaD_callnoyield(L, L->top.p - 2, 0);
}


/* A stopped world appends new cohorts and retires objects. An admitted
** dequeue can therefore sample a node without a reclamation hazard or ABA.
** Re-registration before that rendezvous can change its link, so the fast
** path reads it atomically and follows it only if its head claim wins. */
static GCObject *takefinalizer (global_State *g) {
  uintptr_t head = __atomic_load_n(&g->tobefnz, __ATOMIC_ACQUIRE);
  while (head != 0) {
    GCObject *object;
    GCObject *next;
    if (head & FINALIZER_ROOT_SCAN) {
      luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
      head = __atomic_load_n(&g->tobefnz, __ATOMIC_ACQUIRE);
      if (head & FINALIZER_ROOT_SCAN) {
        uintptr_t updated;
        object = finalizerhead(head);
        next = object->next;
        if (g->trace_plan.pending == object) g->trace_plan.pending = next;
        updated = cast(uintptr_t, next);
        if (g->trace_plan.pending != NULL) updated |= FINALIZER_ROOT_SCAN;
        __atomic_store_n(&g->tobefnz, updated, __ATOMIC_RELEASE);
        luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
        return object;
      }
      luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
    }
    else {
      object = finalizerhead(head);
      next = __atomic_load_n(&object->next, __ATOMIC_RELAXED);
      if (__atomic_compare_exchange_n(&g->tobefnz, &head, cast(uintptr_t, next),
                                       0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return object;
    }
  }
  return NULL;
}

static void callfinalizer (lua_State *L, GCObject *o, int task) {
  LuaNativeRoot object, method;
  lua_assert(!G(L)->gcemergency);
  luaR_pushroot(L, &object);
  rootfinalizer(L, &object, o);
  luaR_pushroot(L, &method);
  luaT_gettmbyobj(L, &object.value, TM_GC, &method);
  if (!ttisnil(&method.value)) {
    TStatus status;
    lu_byte oldah = L->allowhook;
    int batch = task && checktag(&method.value, LUA_VLCF) &&
                !gethookmask(L) && L->policy == NULL && L->native_depth == 1;
    LuaWorldScope depth;
    /* Embedding limits also account for Lua finalizer instructions. */
    L->allowhook = (gethookmask(L) & LUTHR_LUA_RUNTIME_MASK_FINALIZERS) ? 1 : 0;
    setobj2s(L, L->top.p++, &method.value);  /* push finalizer... */
    setobj2s(L, L->top.p++, &object.value);  /* ... and its argument */
    L->ci->callstatus |= CIST_FIN;  /* will run a finalizer */
    depth = luaW_suspend(L);
    status = luaD_pcall(L, runfinalizercalls, batch ? &object : NULL,
                        savestack(L, L->top.p - 2), 0);
    luaW_restore(L, depth, L->native_depth);
    L->ci->callstatus &= ~CIST_FIN;  /* not running a finalizer anymore */
    L->allowhook = oldah;  /* restore hooks */
    if (l_unlikely(status != LUA_OK)) {  /* error while running __gc? */
      luaE_warnerror(L, "__gc");
      L->top.p--;  /* pops error object */
    }
  }
  luaR_poproot(L, &method);
  luaR_poproot(L, &object);
}

static int GCTM (lua_State *L) {
  global_State *g = G(L);
  GCObject *object;
  if (!luaC_hasfinalizers(g)) return 0;
  object = takefinalizer(g);
  if (object == NULL) return 0;
  callfinalizer(L, object, 0);
  return 1;
}

static void runtaskfinalizers (lua_State *L, void *argument) {
  GCObject *object;
  UNUSED(argument);
  while ((object = L->task_owner->heap.finalizers) != NULL) {
    poptaskfinalizer(L, gco2u(object));
    callfinalizer(L, object, 1);
  }
}

void luaC_runtaskfinalizers (lua_State *L) {
  GCObject **tail;
  LuaGCFrame frame;
  TStatus status;
  if (luaC_taskheap(L) == NULL) return;
  GCObject **queue = &L->task_owner->heap.finalizers;
  if (*queue == NULL) return;
  sortfinalizers(queue, &tail, 1);
  luaC_entergc(L, &frame);
  status = luaD_rawrunprotected(L, runtaskfinalizers, NULL);
  luaC_leavegc(L, &frame);
  if (status != LUA_OK) luaD_throw(L, status);
}


/* Release collector ownership once per drain. An individual callback can
** park while another execution collects and takes the next pending root. */
static l_mem drainfinalizers (lua_State *L, l_mem limit) {
  LuaWorldScope scope;
  l_mem count = 0;
  int suspend = L->object_scopes == NULL;
  if (!luaC_hasfinalizers(G(L))) return 0;
  if (suspend) scope = luaW_suspend(L);
  while (count < limit && GCTM(L)) count++;
  if (suspend) luaW_restore(L, scope, L->native_depth);
  return count;
}

static void runfinalizers (lua_State *L, void *ud) {
  UNUSED(ud);
  drainfinalizers(L, MAX_LMEM);
}

void luaC_runfinalizers (lua_State *L) {
  global_State *g = G(L);
  if (!luaC_hasfinalizers(g)) return;
  if (luaC_kind(g) == KGC_GENMINOR && gcrunning(g)) {
    TStatus status;
    __atomic_fetch_add(&g->finalizer_drains, 1, __ATOMIC_RELAXED);
    /* A finalizer's body is protected separately. A failure preparing a
    ** callback can leave the drain, so retire its announcement on unwind. */
    status = luaD_rawrunprotected(L, runfinalizers, NULL);
    __atomic_fetch_sub(&g->finalizer_drains, 1, __ATOMIC_RELAXED);
    if (status != LUA_OK) luaD_throw(L, status);
  }
  else drainfinalizers(L, MAX_LMEM);
}


/* Only a stopped collector appends. The last pop can leave a stale tail
** behind, which is ignored until a new nonempty list supplies its own tail. */
static void appendfinalizers (global_State *g, GCObject *head, GCObject **tail) {
  lua_assert(!(__atomic_load_n(&g->tobefnz, __ATOMIC_RELAXED) &
               FINALIZER_ROOT_SCAN));
  if (!luaC_hasfinalizers(g))
    __atomic_store_n(&g->tobefnz, cast(uintptr_t, head), __ATOMIC_RELEASE);
  else
    *g->tobefnz_tail = head;
  g->tobefnz_tail = tail;
}


/* Shutdown alone selects every remaining finalizer, regardless of reachability.
** Ordinary collection discovers candidates in admitted, bounded batches. */
static void separateallfinalizers (global_State *g) {
  uintptr_t pending = __atomic_load_n(&g->tobefnz, __ATOMIC_RELAXED);
  GCObject *head = finalizerhead(pending);
  lua_assert(!(pending & FINALIZER_ROOT_SCAN));
  if (head != NULL) *g->tobefnz_tail = g->finobj;
  else head = g->finobj;
  g->finobj = NULL;
  sortfinalizers(&head, &g->tobefnz_tail, 0);
  if (head == NULL) g->tobefnz_tail = NULL;
  __atomic_store_n(&g->tobefnz, cast(uintptr_t, head), __ATOMIC_RELEASE);
}


/* New registrations prepend to the stable index. Before candidate selection
** they invalidate the already checked prefix. */
static void resetfinalizercursor (lua_State *L) {
  global_State *g = G(L);
  LuaTracePlan *plan = &g->trace_plan;
  if (luaC_tracing(L) &&
      (plan->phase <= TRACE_MARK || plan->phase == TRACE_VALUES ||
       (plan->phase == TRACE_EPHEMERONS &&
        (plan->after == TRACE_VALUES || plan->after == TRACE_FINALIZERS)))) {
    plan->finalizers = &g->finobj;
    plan->finalizer_old = NULL;
  }
}

/* Finalization is an independent index. Registration never searches or
** modifies allocation membership, generation boundaries, or a sweep cursor. */
int luaC_markfinalizable (lua_State *L, GCObject *o) {
  if (tofinalize(o) || (__atomic_fetch_or(&o->marked, bitmask(FINALIZEDBIT),
                                        __ATOMIC_RELAXED) & bitmask(FINALIZEDBIT)))
    return 0;
  *finalizerstamp(o) = luaC_orderfinalizer(G(L));
  return 1;
}

void luaC_transferfinalizer (lua_State *L, GCObject *o) {
  global_State *g = G(L);
  lua_assert(tofinalize(o));
  lua_assert(__atomic_load_n(luaA_sharing(o), __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED);
  luaC_noteyoung(g);
  if (luaW_iscollector(L)) {
    o->next = g->finobj;
    g->finobj = o;
    resetfinalizercursor(L);
  }
  else {
    /* An exchange orders concurrent registrations. Producers initialize
    ** only their own link, and publication joins all admitted producers
    ** before reading either the links or the first producer's tail. */
    GCObject *next = __atomic_exchange_n(&g->new_finalizers, o, __ATOMIC_RELAXED);
    __atomic_store_n(&o->next, next, __ATOMIC_RELAXED);
    if (next == NULL) g->new_finalizers_tail = o;
  }
}

static void registerfinalizer (lua_State *L, GCObject *o) {
  if (luaC_markfinalizable(L, o)) luaC_transferfinalizer(L, o);
}

void luaC_publish (lua_State *L) {
  global_State *g = G(L);
  GCObject *finalizers;
  void *loan;
  int shard;
  lua_assert(!completestate(g) || luaW_iscollector(L));
  luaM_publishdebt(L);
  /* The stop joined both managed owners and bounded stack claims. */
  loan = __atomic_load_n(&g->host_permission, __ATOMIC_ACQUIRE);
  if (loan != NULL && loan != &g->host_allocation)
    luaE_publishhost(cast(lua_State *, loan));
  /* Only batch producers have outstanding lists. Withdrawal has already
  ** charged the other owners' local debt. */
  for (shard = 0; shard < LUA_PUBLISH_SHARDS; shard++) {
    lua_State *thread = g->publishers[shard].head;
    g->publishers[shard].head = NULL;
    while (thread != NULL) {
      lua_State *next = thread->publish_next;
      luaM_flushdebt(thread);
      if (thread->new_objects != NULL) {
        luaC_allocnext(thread->new_objects_tail) = g->allgc;
        if (luaC_sweeping(L) && g->sweep_plan.append == &g->allgc)
          g->sweep_plan.append = luaC_alloclink(thread->new_objects_tail);
        g->allgc = thread->new_objects;
        thread->new_objects = thread->new_objects_tail = NULL;
      }
      luaC_endconstruction(thread);
      luaHS_publishpending(thread);
      __atomic_store_n(&thread->publish_previous, NULL, __ATOMIC_RELAXED);
      thread->publish_next = NULL;
      thread = next;
    }
  }
  finalizers = __atomic_exchange_n(&g->new_finalizers, NULL, __ATOMIC_RELAXED);
  if (finalizers != NULL) {
    g->new_finalizers_tail->next = g->finobj;
    g->finobj = finalizers;
    g->new_finalizers_tail = NULL;
    resetfinalizercursor(L);
  }
#if defined(LUAI_ASSERT)
  {
    LuaParticipation *participant;
    for (participant = g->world.participants; participant != NULL;
         participant = participant->next) {
      lua_State *owner = participant->thread;
      lua_assert(owner->new_objects == NULL && owner->new_tables == NULL &&
                 owner->storage_retired == NULL &&
                 owner->allocation_debt.pending == 0 && owner->reclaim_credit == 0 &&
                 owner->withdrawn_debt == 0);
    }
  }
#endif
}

void luaC_checkfinalizer (lua_State *L, GCObject *o, Table *mt) {
  global_State *g = G(L);
  TValue method;
  /* Binding the metatable already roots both objects and owns their layout. */
  lua_assert(luaW_iscollector(L) ||
             luaA_lockowner(&mt->access) == luaX_token(L));
  if (tofinalize(o) || (g->gcstp & GCSTPCLS) ||
      (gettableflags(mt) & (1u << TM_GC))) return;
  /* Promotion may have crossed a weak cutoff since the layout was acquired. */
  if (luaC_tracing(L) && !luaW_iscollector(L)) luaC_prepareweak(L, mt);
  if (tagisempty(luaH_getshortowned(mt, g->tmname[TM_GC], &method))) {
    __atomic_fetch_or(&mt->flags, cast_byte(1u << TM_GC), __ATOMIC_RELAXED);
    return;
  }
  luaA_share(L, o);
  registerfinalizer(L, o);
}

void luaC_registerfinalizer (lua_State *L, GCObject *o) {
  lua_assert(__atomic_load_n(luaA_sharing(o), __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED);
  registerfinalizer(L, o);
}

/* }====================================================== */


/*
** {======================================================
** Generational Collector
** =======================================================
*/

/*
** Trace and generational-mode heuristics use 'GCmarked' and 'GCmajorminor'.
** Allocation pacing instead uses logical live storage and the pacer's targets.
** The tracing counters play several roles, depending on the collector mode:
** A full trace counts marked bytes. A young collection counts bytes that
** became old since the last full trace. GCmajorminor retains the comparison
** base across the change of cohort.
*/


static void finishincremental (lua_State *L, global_State *g) {
  luaC_setstate(g, GCSpause);
  luaP_finish(g);
  L->reclaim_pages = 1;
  __atomic_fetch_add(&g->major_completed, 1, __ATOMIC_RELEASE);
}


/*
** Shift from minor to major collections. The next major rotates its stamp;
** no sweep is required to reset the old generation's marking state.
*/
static void minor2inc (global_State *g) {
  g->GCmajorminor = g->GCmarked;  /* number of live bytes */
  luaC_setkind(g, KGC_INC);
  g->old1 = g->survival = NULL;
  g->finobjold1 = NULL;
  luaC_setstate(g, GCSpause);  /* the next major rotates its stamp in constant time */
  /* set a debt equal to the step size */
  luaE_setdebt(g, applygcparam(g, STEPSIZE, 100));
}


/*
** Decide whether to shift to major mode. It shifts if the accumulated
** number of added old bytes (counted in 'GCmarked') is larger than
** 'minormajor'% of the number of lived bytes after the last major
** collection. (This number is kept in 'GCmajorminor'.)
*/
static int checkminormajor (global_State *g) {
  l_mem limit = applygcparam(g, MINORMAJOR, g->GCmajorminor);
  if (limit == 0)
    return 0;  /* special case: 'minormajor' 0 stops major collections */
  return (g->GCmarked >= limit);
}

static void finishyoung (lua_State *L, global_State *g, l_mem marked) {
  luaP_minorsweep(g);
  luaC_beginsweep(L, SWEEP_YOUNG, marked);
}


/*
** Clears all gray lists, sweeps objects, and prepare sublists to enter
** generational mode. The sweeps remove dead objects and turn all
** surviving objects to old. Threads go back to 'grayagain'; everything
** else is turned black (not in any gray list).
*/
static void atomic2gen (lua_State *L, global_State *g) {
  luaC_beginsweep(L, SWEEP_OLD, g->GCmarked);
}

int luaC_sweepgray (GCObject *o) {
  lu_byte marked = getmarked(o), changed;
  int keep;
  do {
    unsigned age = marked & AGEBITS;
    keep = age > G_SURVIVAL_CLEAN &&
      (age == G_TOUCHED0 || age >= G_TOUCHED1 || o->tt == LUA_VTHREAD);
    changed = keep ? marked : cast_byte(marked & ~bitmask(QUEUEDBIT));
    if (changed == marked) break;
  } while (!__atomic_compare_exchange_n(&o->marked, &marked, changed, 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  return keep;
}

static void retryslot (LuaSweepWork *work, GCObject *object) {
  if (work->retry == NULL) work->retry_tail = luaC_alloclink(object);
  luaC_allocnext(object) = work->retry;
  work->retry = object;
}

static void sweepslot (lua_State *L, LuaSweepWork *work, LuaAllocBlock *block,
                       uintptr_t header) {
  GCObject *object = cast(GCObject *, block + 1);
  int result = luaC_sweepobject(L, object, work->kind, work);
  if (result == SWEEP_RETRY) retryslot(work, object);
  else if (result != SWEEP_RETIRED) {
    if (!isold(object))
      luaMP_young(luaMP_pageof(header), G(L)->sweep_plan.epoch + 1);
    if (header & LUA_BLOCK_BIRTH)
      __atomic_store_n(&block->block.page, header & ~cast(uintptr_t, LUA_BLOCK_BIRTH),
                       __ATOMIC_RELAXED);
    if (result == SWEEP_WATCH) queuework(&work->watch, object);
  }
}

l_sinline l_mem leafsize (GCObject *o) {
  lua_assert(!tofinalize(o));
  if (o->tt == LUA_VUSERDATA) return userdatasize(gco2u(o));
  lua_assert(o->tt == LUA_VLNGSTR && gco2ts(o)->shrlen >= LSTRREG);
  return luaS_size(gco2ts(o));
}

/* A bare table starts empty or uses its slot's first array cell.
** The sweep cursor already identifies that cell. Inspect separate
** storage only after the table has grown beyond it. */
l_sinline size_t barepooledsize (Table *table, const Value *cell) {
  lua_assert(table->inline_bytes == LUA_TABLE_FIRST_BYTES);
  if (table->node != &luaH_dummynode ||
      (table->arraydata != 0 && table->arraydata != cast(uintptr_t, cell + 1)))
    return luaH_pooledparts(table);
  lua_assert(luaH_pooledsize(table) == LUA_TABLE_BARE_BYTES);
  return LUA_TABLE_BARE_BYTES;
}

/* A full, unowned page of dead objects can be discarded in one operation.
** Validate every slot and backing buffer before releasing any of them.
** The young white test already excludes old objects using the same mark.
** Any backing requiring the host allocator uses ordinary deferred sweep.
** Slots before 'first' contain only verified dead userdata. Their
** payloads are inline, so both byte counts start at 'prefix'. */
static __attribute__((noinline)) int release_dead_page (
    lua_State *L, LuaSweepWork *work, uintptr_t birth, unsigned first,
    l_mem prefix) {
  global_State *g = G(L);
  LuaAllocPage *page = work->page;
  unsigned state = luaC_markstate(g);
  l_mem bytes = prefix, headers = prefix;
  size_t stride = sizeof(LuaAllocBlock) + page->blockbytes;
  unsigned count = page->capacity;
  int bare = page->pool == LUA_ALLOC_TABLE_POOL;
  for (unsigned slot = first; slot < count; slot++) {
    LuaAllocBlock *block = cast(LuaAllocBlock *, cast_charp(page) +
                                    LUA_ALLOC_PAGE_HEADER + slot * stride);
    uintptr_t header = luaMP_header(block);
    GCObject *object = cast(GCObject *, block + 1);
    size_t size;
    if (!(header & LUA_BLOCK_COLLECTABLE) || (header & LUA_BLOCK_BIRTH) == birth ||
        !luaC_unmarked(state, luaC_peekmarked(object))) return 0;
    if (bare) {
      size = barepooledsize(gco2t(object), luaMP_tablearrayat(page, slot));
      if (size == 0) return 0;
      headers += LUA_TABLE_BARE_BYTES;
    }
    else if (object->tt == LUA_VTABLE) {
      Table *table = gco2t(object);
      size = luaH_pooledsize(table);
      if (size == 0) return 0;
      headers += cast(l_mem, sizeof(*table) + luaH_inlinebytes(table));
    }
    else {
      if (object->tt == LUA_VSHRSTR) return 0;  /* must unlink weak bucket */
      size = cast_sizet(leafsize(object));
      headers += cast(l_mem, size);
    }
    bytes += cast(l_mem, size);
  }
  lua_assert(count != 0 && count == page->used);
  if (headers != bytes) {
    for (unsigned i = 0; i < count; i++) {
      LuaAllocBlock *block = luaMP_slotblock(page, i);
      GCObject *object = cast(GCObject *, block + 1);
      if (object->tt == LUA_VTABLE) luaH_freeparts(L, gco2t(object), 0);
    }
  }
  work->page = NULL;
  work->count = count;
  work->freed = bytes;
  luaM_releasepage(L, page, headers);
  return 1;
}

/* Young userdata need only a header mark and an exact size. Walk that
** prefix without the table and string dispatch. The sweep claim pins
** the page and the mark state through validation of the remaining slots.
** Keep this loop separate from hot allocation code on x86-64 Linux. */
#if defined(__linux__) && defined(__x86_64__)
__attribute__((section(".luthr_sweep")))
#endif
static __attribute__((noinline)) int tryreleasepage (lua_State *L,
    LuaSweepWork *work, uintptr_t birth) {
  LuaAllocPage *page = work->page;
  unsigned state = luaC_markstate(G(L));
  unsigned slot = 0;
  l_mem bytes = 0;
  if ((state & LUA_MARK_YOUNG) && page->pool != LUA_ALLOC_TABLE_POOL) {
    /* A white young object has a clear high age bit and the opposite
    ** minor stamp. Userdata never use the packed table mark. */
    size_t stride = sizeof(LuaAllocBlock) + page->blockbytes;
    unsigned mask = (AGEBITS & ~G_SURVIVAL_CLEAN) | bitmask(MINORBIT);
    unsigned dead = ~state & bitmask(MINORBIT);
    unsigned count = page->capacity;
    for (; slot < count; slot++) {
      LuaAllocBlock *block = cast(LuaAllocBlock *, cast_charp(page) +
                                      LUA_ALLOC_PAGE_HEADER + slot * stride);
      uintptr_t header = luaMP_header(block);
      GCObject *o = cast(GCObject *, block + 1);
      if (!(header & LUA_BLOCK_COLLECTABLE) || (header & LUA_BLOCK_BIRTH) == birth)
        return 0;
      if (o->tt != LUA_VUSERDATA) break;
      lu_byte mark = __atomic_load_n(&o->marked, __ATOMIC_RELAXED);
      lua_assert(mark != LUA_TASK_PAGE_MARK &&
                 ((mark & mask) == dead) == luaC_unmarked(state, mark));
      if ((mark & mask) != dead) return 0;
      lua_assert(!tofinalize(o));
      bytes += userdatasize(gco2u(o));
    }
  }
  return release_dead_page(L, work, birth, slot, bytes);
}

typedef struct LuaSweepReturns {
  LuaAllocBlock *first, *last;
  l_mem bytes;
  unsigned count;
} LuaSweepReturns;

static void returnswept (lua_State *L, LuaSweepWork *work, LuaAllocPage *page,
                         LuaSweepReturns *returned) {
  if (returned->count == 0) return;
  luaM_freeobjectbatch(L, page, returned->first, returned->last,
                        returned->count, returned->bytes, 0);
  work->freed += returned->bytes;
  *returned = (LuaSweepReturns){0};
}

l_sinline void linkreturn (LuaSweepReturns *returned, LuaAllocBlock *block,
                          l_mem bytes) {
  block->block.link.next = returned->first;
  if (returned->first == NULL) returned->last = block;
  returned->first = block;
  returned->bytes += bytes;
  returned->count++;
}

/* Only slots enumerated by the page sweep carry publication flags. */
l_sinline void appendswept (LuaSweepReturns *returned, LuaAllocPage *page,
                            LuaAllocBlock *block, l_mem bytes) {
  __atomic_store_n(&block->block.page, cast(uintptr_t, page), __ATOMIC_RELAXED);
  linkreturn(returned, block, bytes);
}

/* Return adjacent inline stack blocks together, as for other pooled sweep
** records. Ordinary detached stacks can free without queueing when their
** destruction cannot call back into Lua. */
static void sweepdetachedthreads (lua_State *L, LuaSweepWork *work) {
  GCObject *ready = work->detached;
  LuaSweepReturns returned = {0};
  LuaAllocPage *page = NULL;
  unsigned count = 0;
  while (ready != NULL) {
    lua_State *thread = gco2th(ready);
    GCObject *next = luaC_allocnext(ready);
    count++;
    if (!luaE_hostinline(thread)) {
      work->freed += luaC_retiredetached(L, thread);
      ready = next;
      continue;
    }
    LX *body = cast(LX *, cast_charp(thread) - offsetof(LX, l));
    LuaAllocBlock *block = cast(LuaAllocBlock *, body) - 1;
    /* Host stacks stay on the object list until detachment. Their
    ** allocation prefix already holds the untagged page address. */
    LuaAllocPage *owner = cast(LuaAllocPage *, luaMP_header(block));
    lua_assert(owner == luaMP_page(block));
    lua_assert(luaE_hostinline(thread) && luaC_alloclink(ready) == &block->block.link.object);
    ready = next;
    lua_assert(thread->storage_retired == NULL && thread->storage_bytes == 0);
    lua_assert(owner != NULL && owner->pool == LUA_ALLOC_HOST_THREAD_POOL);
    luaX_checkidlegate(&thread->stack_gate);
    if (owner != page) {
      returnswept(L, work, page, &returned);
      page = owner;
    }
    linkreturn(&returned, block, luaE_inlinebytes(HOST_STACK_SIZE));
  }
  returnswept(L, work, page, &returned);
  /* Mixed claims already count the detached and ordinary objects. */
  if (work->next == NULL) work->count = count;
}

/* The sweep claim pins the mark state. Use the same mark for age and
** colour after checking publication and the birth stamp. Only bare table
** pages have packed marks. Their slots keep the same header charge even
** when a table grows separate array or hash storage. */
l_sinline unsigned sweeppagedslot (lua_State *L, LuaSweepWork *work,
                                  LuaSweepReturns *returned, LuaAllocBlock *block,
                                  uintptr_t birth, unsigned state,
                                  const Value *cell) {
  int bare = cell != NULL;
  uintptr_t header = luaMP_header(block);
  GCObject *object = cast(GCObject *, block + 1);
  lu_byte marked;
  int tt, dead;
  lua_assert(!(state & LUA_MARK_ACTIVE));
  if (!(header & LUA_BLOCK_COLLECTABLE) || (header & LUA_BLOCK_BIRTH) == birth)
    return 0;
  lua_assert((work->kind == SWEEP_YOUNG) == ((state & LUA_MARK_YOUNG) != 0));
  /* Userdata always carry their own mark. A dead payload and its user
  ** values occupy one block. Survivors still need ordinary aging. */
  if (!bare && object->tt == LUA_VUSERDATA) {
    marked = __atomic_load_n(&object->marked, __ATOMIC_RELAXED);
    if ((state & LUA_MARK_YOUNG) && (marked & AGEBITS) > G_SURVIVAL_CLEAN)
      return 0;
    lua_assert(!luaC_taskobject(object) && marked != LUA_TASK_PAGE_MARK);
    if (luaC_unmarked(state, marked)) {
      lua_assert(!tofinalize(object));
      appendswept(returned, work->page, block, userdatasize(gco2u(object)));
    }
    else sweepslot(L, work, block, header);
    return 1;
  }
  marked = luaC_peekmarked(object);
  if ((state & LUA_MARK_YOUNG) && (marked & AGEBITS) > G_SURVIVAL_CLEAN)
    return 0;
  tt = bare ? LUA_VTABLE : object->tt;
  lua_assert(tt == object->tt);
  lua_assert(!bare || gco2t(object)->inline_bytes == LUA_TABLE_FIRST_BYTES);
  /* Shared pages publish individual slots after promotion. Whole task
  ** pages lose private ownership before joining the sweep directory. */
  lua_assert(!luaC_taskobject(object));
  dead = luaC_unmarked(state, marked);
  if (dead && tt == LUA_VLNGSTR) {
    appendswept(returned, work->page, block, leafsize(object));
  }
  else if (tt == LUA_VSHRSTR) {
    /* A lookup can revive a white string until the bucket is claimed.
    ** Only batch the return after unlinking. A busy bucket leaves the
    ** slot allocated for the ordinary page retry pass. */
    if (dead) {
      TString *str = gco2ts(object);
      int result = luaS_tryretire(L, str);
      if (result == SWEEP_RETIRED) {
        appendswept(returned, work->page, block, sizestrshr(tsslen(str)));
        return 1;
      }
      if (result == SWEEP_RETRY) {
        retryslot(work, object);
        return 1;
      }
    }
    if (work->kind != SWEEP_MAJOR || (header & LUA_BLOCK_BIRTH))
      sweepslot(L, work, block, header);
  }
  else if (tt == LUA_VTABLE && dead) {
    Table *table = gco2t(object);
    size_t size, bytes;
    (void)getmarked(object);  /* detach before the allocator can reuse the slot */
    size = bare ? barepooledsize(table, cell) : luaH_pooledsize(table);
    if (size == 0) sweepslot(L, work, block, header);
    else {
      bytes = bare ? LUA_TABLE_BARE_BYTES : sizeof(*table) + luaH_inlinebytes(table);
      if (size != bytes) {
        luaH_freeparts(L, table, 0);
        work->freed += cast(l_mem, size - bytes);
      }
      appendswept(returned, work->page, block, cast(l_mem, bytes));
    }
  }
  else sweepslot(L, work, block, header);
  return 1;
}

/* A slot born during sweep keeps its original block flags until it becomes
** eligible. Clear those flags before retiring the packed birth bit so that
** a simultaneous materialization still leaves an ordinary valid header. */
l_sinline uint64_t deferredleaves (LuaAllocPage *page, unsigned first,
                                  uint64_t pending, uintptr_t birth) {
  unsigned slots = luaMP_markbits(pending);
  uint64_t deferred = 0;
  while (slots != 0) {
    unsigned lane = cast_uint(__builtin_ctz(slots));
    LuaAllocBlock *block = luaMP_slotblock(page, first + lane);
    uintptr_t header = luaMP_header(block);
    if ((header & LUA_BLOCK_BIRTH) == birth)
      deferred |= UINT64_C(1) << (lane * 8);
    else if (header & LUA_BLOCK_BIRTH)
      __atomic_store_n(&block->block.page,
                       header & ~cast(uintptr_t, LUA_BLOCK_BIRTH),
                       __ATOMIC_RELAXED);
    slots &= slots - 1;
  }
  return deferred;
}

/* The page stamps of live leaves settle sweep without loading their headers.
** A writer either detaches before the age exchange, or inherits the new age
** and remembers its young references through the ordinary barrier. */
static unsigned __attribute__((noinline)) sweepleafpage (
    lua_State *L, LuaSweepWork *work, LuaSweepReturns *returned,
    uint64_t *marks, uintptr_t birth) {
  LuaAllocPage *page = work->page;
  unsigned first, visited = 0;
  unsigned state = luaC_markstate(G(L));
  int minor = work->kind == SWEEP_YOUNG;
  int hasyoung = 0;
  uint64_t current = LUA_PAGE_MARK_LANES * (state & MARKSTAMPS);
  lua_assert(minor == ((state & LUA_MARK_YOUNG) != 0));
  for (first = work->first; first < work->end; first += 8) {
    unsigned slots = work->end - first;
    uint64_t *stamp = &marks[first / 8];
    uint64_t before = __atomic_load_n(stamp, __ATOMIC_ACQUIRE);
    uint64_t live, young, promoted, deferred, next;
    unsigned remaining;
    if (slots > 8) slots = 8;
    remaining = (1u << slots) - 1;
    do {
      uint64_t active = LUA_PAGE_MARK_LANES &
                        ~(before >> LUA_PAGE_MARK_DETACHED_BIT);
      /* With every lane detached, the ordinary slot pass owns all marks.
      ** This also applies if the last leaf detached during a retry. */
      if (active == 0) goto individual;
      uint64_t pending = active & (before >> LUA_PAGE_MARK_BIRTH_BIT);
      deferred = pending != 0 ? deferredleaves(page, first, pending, birth) : 0;
      live = (active ^ deferred) & ~leafwhite(before, current, minor);
      young = live & ~(before >> 2);
      promoted = minor ? young & before : 0;
      next = before & ~((pending ^ deferred) << LUA_PAGE_MARK_BIRTH_BIT);
      if (minor)
        next = (next & ~(young * AGEBITS)) | promoted * G_OLD |
               (young ^ promoted);
      else if (work->kind == SWEEP_OLD)
        next = (next & ~(young * AGEBITS)) | young * G_OLD;
    } while (next != before &&
             !__atomic_compare_exchange_n(stamp, &before, next, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    visited += luaMP_countmarks(minor ? young : live);
    hasyoung |= ((live & ~(next >> 2)) != 0);
    work->addedold += luaMP_countmarks(promoted) * LUA_TABLE_BARE_BYTES;
    remaining &= ~luaMP_markbits(live | deferred);
  individual:
    while (remaining != 0) {
      unsigned slot = first + cast_uint(__builtin_ctz(remaining));
      LuaAllocBlock *block = luaMP_slotblock(page, slot);
      remaining &= remaining - 1;
      visited += sweeppagedslot(L, work, returned, block, birth, state,
                                luaMP_tablearrayat(page, slot));
    }
  }
  if (minor && hasyoung) work->minor_work = 1;
  if (hasyoung || (minor && work->minor_work))
    luaMP_young(page, G(L)->sweep_plan.epoch + 1);
  return visited;
}

static void deferthread (LuaSweepWork *work, GCObject *object) {
  GCObject **link = luaC_alloclink(object);
  if (work->threads == NULL) work->threads_tail = link;
  *link = work->threads;
  work->threads = object;
}

/* A fully dead slab can return its backing as one allocation. The slot
** pass has established liveness, so only ownership remains to check. */
static int releasethreadpage (lua_State *L, LuaSweepWork *work) {
  global_State *g = G(L);
  LuaAllocPage *page = work->page;
  unsigned slots = page->capacity;
  size_t size = luaE_inlinebytes(page->pool == LUA_ALLOC_HOST_THREAD_POOL
                               ? HOST_STACK_SIZE : luaE_managedcapacity());
  unsigned i;
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  /* Another sweep worker can still own an open upvalue's link to a
  ** coroutine. Only this claim can be outstanding during bulk retirement. */
  if (g->sweep_plan.busy != 1) i = 0;
  else for (i = 0; i < slots; i++) {
    lua_State *thread = &cast(LX *, luaMP_slotblock(page, i) + 1)->l;
    if (!luaC_canbulkthread(thread)) break;
  }
  if (i == slots) {
    work->page = NULL;
    work->count = slots;
    work->freed = cast(l_mem, slots * size);
    luaM_releasepage(L, page, work->freed);
  }
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  return i == slots;
}

/* Thread slabs own their sweep membership. A dead stack with auxiliary
** state goes through the ordinary thread phase after upvalue retirement. */
static void sweepthreadpage (lua_State *L, LuaSweepWork *work, uintptr_t birth) {
  global_State *g = G(L);
  LuaAllocPage *page = work->page;
  LuaSweepReturns returned = {0};
  uint64_t dead[LUA_PAGE_TRACE_WORDS] = {0};
  unsigned state = luaC_markstate(g), count = 0, dead_count = 0;
  unsigned end = __atomic_load_n(&page->thread_slots, __ATOMIC_ACQUIRE);
  if (end > work->end) end = work->end;
  for (unsigned i = work->first; i < end; i++) {
    LuaAllocBlock *block = luaMP_slotblock(page, i);
    uintptr_t header = luaMP_header(block);
    if (!(header & LUA_BLOCK_COLLECTABLE) || (header & LUA_BLOCK_BIRTH) == birth)
      continue;
    lua_State *thread = &cast(LX *, block + 1)->l;
    GCObject *object = obj2gco(thread);
    lu_byte mark = __atomic_load_n(&object->marked, __ATOMIC_RELAXED);
    if ((state & LUA_MARK_YOUNG) && (mark & AGEBITS) > G_SURVIVAL_CLEAN)
      continue;
    count++;
    if (luaC_unmarked(state, mark)) {
      dead[i / 64] |= UINT64_C(1) << (i % 64);
      dead_count++;
    }
    else {
      int result = luaC_sweepobject(L, object, work->kind, work);
      lua_assert(result == SWEEP_LIVE || result == SWEEP_WATCH);
      if (!isold(object)) luaMP_young(page, g->sweep_plan.epoch + 1);
      if (header & LUA_BLOCK_BIRTH)
        __atomic_store_n(&block->block.page, header & ~cast(uintptr_t, LUA_BLOCK_BIRTH),
                         __ATOMIC_RELAXED);
      if (result == SWEEP_WATCH) queuework(&work->watch, object);
    }
  }
  if (work->full_page && page->pool != LUA_ALLOC_THREAD_RECORD_POOL &&
      dead_count == page->capacity && releasethreadpage(L, work))
    return;
  for (unsigned word = 0; dead_count != 0 && word < (end + 63) / 64; word++) {
    uint64_t slots = dead[word];
    while (slots != 0) {
      unsigned slot = 64 * word + cast_uint(__builtin_ctzll(slots));
      LuaAllocBlock *block = luaMP_slotblock(page, slot);
      lua_State *thread = &cast(LX *, block + 1)->l;
      slots &= slots - 1;
      if (luaE_hostinline(thread) && luaC_canbulkthread(thread))
        appendswept(&returned, page, block, luaE_inlinebytes(HOST_STACK_SIZE));
      else {
        /* Remove the frozen slot before exposing its thread-phase link. */
        __atomic_store_n(&block->block.page, cast(uintptr_t, page), __ATOMIC_RELEASE);
        deferthread(work, obj2gco(thread));
      }
    }
  }
  returnswept(L, work, page, &returned);
  work->count = count;
}

/* Keep the page loops out of the linked-object and stack sweep driver. */
static __attribute__((noinline)) void sweep_page_batch (
    lua_State *L, LuaSweepWork *work) {
  global_State *g = G(L);
  if (work->page != NULL) {
    LuaAllocPage *page = work->page;
    uint64_t *marks = luaMP_leafmarks(page);
    size_t stride = sizeof(LuaAllocBlock) + page->blockbytes;
    uintptr_t birth = luaMP_birth(g->sweep_plan.epoch);
    LuaSweepReturns returned = {0};
    if (luaMP_threadpool(page->pool)) {
      sweepthreadpage(L, work, birth);
      return;
    }
    /* A birth during sweep schedules this page for the next epoch.
    ** Skip the whole-page probe in that case. The hint can race with
    ** publication, so both scans still check each block's birth flags. */
    if (work->full_page &&
        __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) <= g->sweep_plan.epoch &&
        tryreleasepage(L, work, birth)) {
      /* release_dead_page accounted for the whole page. */
    }
    else if (marks != NULL)
      work->count = sweepleafpage(L, work, &returned, marks, birth);
    else {
      unsigned count = 0;
      unsigned state = luaC_markstate(g);
      unsigned stamp = work->kind == SWEEP_MAJOR ? state & MAJORBITS : 0;
      char *slots = cast_charp(page) + LUA_ALLOC_PAGE_HEADER;
      char *cursor = slots + work->first * stride;
      char *limit = slots + work->end * stride;
      for (; cursor != limit; cursor += stride) {
        LuaAllocBlock *block = cast(LuaAllocBlock *, cursor);
        /* Our claim pins the mark stamp. A major sweep neither ages nor
        ** rewrites a survivor. Before any minor cycle, SWEEP_OLD visits
        ** every enrolled page regardless of its young epoch. Only skip
        ** published slots without birth flags. */
        if (stamp && luaMP_header(block) ==
                     (cast(uintptr_t, page) | LUA_BLOCK_COLLECTABLE)) {
          GCObject *o = cast(GCObject *, block + 1);
          lu_byte marked = __atomic_load_n(&o->marked, __ATOMIC_RELAXED);
          if ((marked & MAJORBITS) == stamp) {
            count++;
            continue;
          }
        }
        count += sweeppagedslot(L, work, &returned, block, birth, state, NULL);
      }
      work->count = count;
    }
    returnswept(L, work, page, &returned);
  }
  else {
    GCObject *object = work->next;
    while (object != NULL) {
      GCObject *next = luaC_allocnext(object);
      LuaAllocBlock *block = cast(LuaAllocBlock *, object) - 1;
      sweepslot(L, work, block, luaMP_header(block));
      object = next;
    }
    if (work->next == NULL) work->count = 0;
  }
}

static void settlesweep (lua_State *L, LuaSweepWork *work) {
  if (work->freed != 0) {
    global_State *g = G(L);
    /* Freeing a slot already credits heap debt. Settle the frozen cohort's
    ** estimate before publishing the batch, alongside deferred retirement. */
    if (!(g->gcstp & GCSTPCLS))
      __atomic_fetch_sub(&g->GCcyclelive, work->freed, __ATOMIC_RELAXED);
    luaM_flushdebt(L);
  }
}

luaAT_entry(, void, luaC_scansweep,
            (lua_State *L, LuaSweepWork *work), (L, work)) {
  global_State *g = G(L);
  GCObject *object = work->next;
  if (work->paged) {
    sweep_page_batch(L, work);
    settlesweep(L, work);
    return;
  }
  if (work->phase == SWEEP_GRAY) {
    while (object != NULL) {
      GCObject *next = *luaC_graylink(object);
      if (luaC_sweepgray(object)) {
        queuework(&work->watch, object);
        /* Threads stay on the root list even when they have no young edges.
        ** Other remembered owners still need to age out of that list. */
        if (object->tt != LUA_VTHREAD) work->minor_work = 1;
      }
      object = next;
    }
    return;
  }
  if (work->detached != NULL) sweepdetachedthreads(L, work);
  work->live = work->next;
  work->tail = &work->live;
  while ((object = *work->tail) != NULL) {
    GCObject *next = luaC_allocnext(object);
    int result;
    if (work->phase == SWEEP_OBJECTS && object->tt == LUA_VTHREAD &&
        isdead(g, object)) {
      *work->tail = next;
      deferthread(work, object);
      continue;
    }
    result = luaC_sweepobject(L, object, work->kind, work);
    if (result == SWEEP_RETRY) {
      *work->tail = next;
      if (work->phase == SWEEP_THREADS) deferthread(work, object);
      else {
        if (work->retry == NULL) work->retry_tail = luaC_alloclink(object);
        luaC_allocnext(object) = work->retry;
        work->retry = object;
      }
    }
    else if (result == SWEEP_RETIRED)
      *work->tail = next;
    else {
      work->tail = luaC_alloclink(object);
      if (result == SWEEP_WATCH) queuework(&work->watch, object);
    }
  }
  settlesweep(L, work);
}

void luaC_endsweep (lua_State *L) {
  global_State *g = G(L);
  LuaSweepPlan *plan = &g->sweep_plan;
  if (plan->kind == SWEEP_MAJOR) {
    /* Pending finalizers run in a separate incremental step. */
    if (luaC_hasfinalizers(g) && !g->gcemergency) {
      luaC_setstate(g, GCScallfin);
      luaE_setdebt(g, 0);
    }
    else finishincremental(L, g);
    return;
  }
  /* Joining the lists also fills empty band heads with the following band. */
  g->survival = plan->live[0];
  g->old1 = plan->kind == SWEEP_YOUNG ? plan->live[1] : plan->live[0];
  if (plan->kind == SWEEP_YOUNG) {
    g->GCmarked = plan->base_marked + plan->addedold;
    if (checkminormajor(g)) {
      minor2inc(g);
      g->GCmarked = 0;
      return;
    }
  }
  else {
    g->GCmajorlive = getgcbytes(g);
    g->GCmajorminor = plan->base_marked;
    g->GCmarked = 0;
  }
  L->reclaim_pages = 1;
  luaC_setstate(g, GCSpropagate);  /* skip restart */
  luaP_finish(g);
  if (plan->kind == SWEEP_OLD)
    __atomic_fetch_add(&g->major_completed, 1, __ATOMIC_RELEASE);
}

/* Rehash intern tables only after joining mutators and sweep workers. */
void luaC_shrinkstrings (lua_State *L) {
  global_State *g = G(L);
  lu_byte stopem = g->gcstopem;
  lua_assert(luaW_iscollector(L));
  if (g->gcemergency) return;
  __atomic_store_n(&g->shrink_strings, 0, __ATOMIC_RELAXED);
  g->gcstopem = 1;
  luaS_shrink(L);
  g->gcstopem = stopem;
}

/*
** Finish physical page reclamation independently of the cycle's fixed budget.
*/
void luaC_finishreclaim (lua_State *L) {
  if (G(L)->gcstp & GCSTPCLS) return;
  /* Reclamation pays physical credits without rebasing logical pacing. Page
  ** lifetime work owns its own protocol; accounting needs no rendezvous. */
  luaM_reclaimpages(L);
}


/*
** Enter generational mode. Must go until the end of an atomic cycle
** to ensure that all objects are correctly marked and weak tables
** are cleared. Then, turn all objects into old and finishes the
** collection.
*/
static void entergen (lua_State *L, global_State *g) {
  luaC_runtilstate(L, GCSpause, 1);
  if (luaC_kind(g) == KGC_GENMINOR) return;
  restartcollection(L, g, TRACE_GENERATIONAL);
  luaC_setstate(g, GCSpropagate);
  atomic(L);
  luaC_waitsweep(L);
  L->reclaim_pages = 1;
}


/*
** Change an idle collector to 'newmode'.
*/
static void changemode (lua_State *L, int newmode) {
  global_State *g = G(L);
  if (newmode != luaC_kind(g)) {  /* does it need to change? */
    if (newmode == KGC_INC)  /* entering incremental mode? */
      minor2inc(g);
    else {
      lua_assert(newmode == KGC_GENMINOR);
      entergen(L, g);
    }
  }
  luaC_waitsweep(L);
}

int luaC_selectmode (lua_State *L, int mode) {
  global_State *g = G(L);
  int previous;
  waitcollection(L);
  previous = luaC_policy(g);
  /* An explicit transition to generational mode enters through the
  ** full mark required by the Lua API, even after an automatic minor. */
  if (previous == 0 && mode == LUA_GCGEN && luaC_kind(g) == KGC_GENMINOR)
    minor2inc(g);
  __atomic_store_n(&g->gc_policy, cast_byte(mode), __ATOMIC_RELAXED);
  changemode(L, mode == LUA_GCGEN ? KGC_GENMINOR : KGC_INC);
  return previous == 0 ? LUA_GCINC : previous;
}


/*
** Does a full collection in generational mode.
*/
static void fullgen (lua_State *L, global_State *g) {
  minor2inc(g);
  entergen(L, g);
}


/*
** After an atomic incremental step from a major collection,
** check whether collector could return to minor collections.
** It checks whether the number of bytes 'tobecollected'
** is greater than 'majorminor'% of the number of bytes added
** since the last collection ('addedbytes').
*/
static int checkmajorminor (lua_State *L, global_State *g, unsigned finish) {
  if (luaC_policy(g) == LUA_GCGEN ||
      (finish == TRACE_ADAPTIVE && gcrunning(g) && !g->gcemergency)) {
    l_mem numbytes = gettotalbytes(g);
    l_mem addedbytes = numbytes - g->GCmajorminor;
    l_mem limit = applygcparam(g, MAJORMINOR, addedbytes);
    l_mem tobecollected = numbytes - g->GCmarked;
    if (tobecollected > limit) {
      atomic2gen(L, g);  /* return to generational mode */
      return 1;  /* exit incremental collection */
    }
  }
  g->GCmajorminor = g->GCmarked;  /* prepare for next collection */
  return 0;  /* stay doing incremental collections */
}

/* }====================================================== */


/*
** {======================================================
** GC control
** =======================================================
*/


/*
** Detach the completed mark's cohort. Later publications stay outside it.
*/
static void entersweep (lua_State *L) {
  global_State *g = G(L);
  luaC_beginsweep(L, SWEEP_MAJOR, g->GCmarked);
}


/*
** Delete all objects in list 'p' until (but not including) object
** 'limit'.
*/
static void deletelist (lua_State *L, GCObject *p, GCObject *limit, int fixed) {
  while (p != limit) {
    GCObject *next = fixed ? p->next : luaC_allocnext(p);
    luaC_retireobject(L, p);
    p = next;
  }
}

static void retire_pages (lua_State *L) {
  global_State *g = G(L);
  unsigned i, pools = luaMP_sweepcount(g);
  for (i = 0; i < pools; i++) {
    LuaAllocPage *page;
    unsigned pool = luaMP_sweeppool(i);
    for (page = luaMP_poolhead(g, pool); page != NULL; page = page->next) {
      size_t stride = sizeof(LuaAllocBlock) + page->blockbytes;
      size_t offset, limit = luaMP_threadpool(pool)
        ? LUA_ALLOC_PAGE_HEADER + page->thread_slots * stride : luaMP_slotend(page);
      if (__atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) == 0) continue;
      for (offset = LUA_ALLOC_PAGE_HEADER; offset + stride <= limit;
           offset += stride) {
        LuaAllocBlock *block = cast(LuaAllocBlock *, cast_charp(page) + offset);
        if (luaMP_header(block) & LUA_BLOCK_COLLECTABLE) {
          GCObject *object = luaMP_threadpool(pool)
            ? obj2gco(&cast(LX *, block + 1)->l) : cast(GCObject *, block + 1);
          luaC_retireobject(L, object);
        }
      }
    }
  }
}


/*
** Call all finalizers of the objects in the given Lua state, and
** then free all objects, except for the main thread.
*/
void luaC_freeallobjects (lua_State *L) {
  global_State *g = G(L);
  luaC_sealtasks(L);
  g->gcstp = GCSTPCLS;  /* no extra finalizers after here */
  if (luaC_tracing(L)) {
    lu_byte emergency = g->gcemergency;
    /* An automatic slice has no suspended driver to finish at shutdown.
    ** Join its graph work without running finalizers or releasing the world;
    ** the complete finalization list is separated below. */
    g->gcemergency = 1;
    atomic(L);
    g->gcemergency = emergency;
  }
  luaC_selectmode(L, LUA_GCINC);
  separateallfinalizers(g);  /* teardown finalizes every remaining object */
  lua_assert(g->finobj == NULL);
  luaC_runfinalizers(L);
  retire_pages(L);
  deletelist(L, g->allgc, obj2gco(mainthread(g)), 0);
  lua_assert(g->finobj == NULL);  /* no new finalizers */
  luaC_reclaim(L);
  deletelist(L, g->fixedgc, NULL, 1);  /* collect fixed objects */
  luaC_reclaim(L);  /* shutdown owns the complete VM until destruction ends */
  luaL_freeclibs(L);  /* unload after the last external-object callback */
  { int i; for (i = 0; i < LUA_STRING_SHARDS; i++)
      lua_assert(g->strt[i].nuse == 0); }
}


void luaC_initialtrace (lua_State *L) {
  global_State *g = G(L);
  lua_assert(luaC_tracing(L) && (L->world_depth != 0 || luaW_ownsheap(L)));
  g->trace_plan.again = g->grayagain;
  g->grayagain = NULL;
  lua_assert(g->ephemeron == NULL && g->weak == NULL);
  markobject(g, mainthread(g));
  luaC_setstate(g, GCSatomic);
  luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
  __atomic_store_n(&g->trace_plan.phase,
    g->trace_plan.pending != NULL ? TRACE_PENDING : TRACE_MARK, __ATOMIC_RELAXED);
  luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
  markobject(g, L);  /* mark running thread */
  if (!g->trace_plan.roots_pending) {
    marknativeframes(g);
    markvalue(g, &g->l_registry);
  }
  else {
    /* A concurrent replacement is covered by the stopped root closure. */
    TValue registry;
    if (luaA_tryregistry(g, &registry)) markvalue(g, &registry);
  }
  markglobalroots(L);
}

/* Close roots whose owners can be paused across startup before making any
** weak decisions. This includes a registry slot busy during the handshake. */
void luaC_finishroots (lua_State *L) {
  global_State *g = G(L);
  lua_assert(L->world_depth != 0);
  if (g->trace_plan.roots_pending) {
    g->trace_plan.roots_pending = 0;
    marknativeframes(g);
    markvalue(g, &g->l_registry);
  }
}

void luaC_finishtrace (lua_State *L) {
  global_State *g = G(L);
  unsigned finish = g->trace_plan.finish;
  l_mem marked = g->trace_plan.base_marked;
  lua_assert(L->world_depth != 0 && luaC_tracing(L));
  luaS_clearcache(g);
  /* A previous cycle's callbacks may still be running. Publish this cohort
  ** only after its reachability and weak decisions are complete. */
  if (g->trace_plan.finalizer_new != NULL) {
    appendfinalizers(g, g->trace_plan.finalizer_new,
                     g->trace_plan.finalizer_newtail);
    g->trace_plan.finalizer_new = NULL;
    g->trace_plan.finalizer_newtail = &g->trace_plan.finalizer_new;
  }
  endtrace(L);
  g->trace_plan.finish = 0;
  lua_assert(g->gray == NULL && !luaC_pagetracepending(g));
  if (finish == TRACE_YOUNG) {
    if (g->trace_plan.finalizer_old != NULL)
      g->finobjold1 = g->trace_plan.finalizer_old;
    finishyoung(L, g, marked);
  }
  else if (finish == TRACE_GENERATIONAL) {
    atomic2gen(L, g);
    L->reclaim_pages = 1;
  }
  else if (!checkmajorminor(L, g, finish))
    entersweep(L);
}

/* Only one complete assist queues for a phase transition. Others either scan
** newly published work or wait for progress without reserving metadata. */
static void waittraceprogress (lua_State *L, uint64_t epoch) {
  global_State *g = G(L);
  int advance = 0;
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  if (luaC_tracing(L) && luaC_traceepoch(g) == epoch) {
    int blocked = luaC_traceblocked(g);
    if (!blocked && !luaC_tracepending(g)) {
      __atomic_store_n(&g->trace_advance, 1, __ATOMIC_RELEASE);
      advance = 1;
    }
    else if (blocked && !luaC_markready(g))
      luaW_waitcollector(L, LUA_WAIT_TRACE);
  }
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  if (advance) {
    luaW_collectenter(L);
    if (luaC_tracing(L) && luaC_traceepoch(g) == epoch)
      luaC_advancetrace(L);
    luaW_heapleave(L);
    /* Pair with wait registration under trace_mutex. No lock or collector
    ** scope is kept by followers while the claimant seeks admission. */
    luaX_checksync(pthread_mutex_lock(&g->trace_mutex));
    __atomic_store_n(&g->trace_advance, 0, __ATOMIC_RELEASE);
    luaQ_wake(&g->trace_changed, &g->trace_waiters);
    luaX_checksync(pthread_mutex_unlock(&g->trace_mutex));
  }
}

/* Only scalar tickets and ownership scopes survive a scheduler poll. Every
** graph cursor is shared, so another execution can finish this very job. */
static lu_mem traceslice (lua_State *L, uint64_t epoch, lu_mem budget,
                          int complete, lu_mem host) {
  global_State *g = G(L);
  lu_mem worked = 0;
  if (luaC_markstate(g) & LUA_MARK_ARMING) {
    /* Wait for ready work without queuing a metadata grant for every
    ** allocator or explicit step that joins the same startup. */
    luaX_checksync(pthread_mutex_lock(&g->world.mutex));
    if (luaC_traceepoch(g) == epoch && (luaC_markstate(g) & LUA_MARK_ARMING))
      luaW_waitcollector(L, LUA_WAIT_ARM);
    luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  }
  if (!luaC_tracing(L) || luaC_traceepoch(g) != epoch) return 0;
  if (g->gcemergency || L->object_scopes != NULL || luaW_scope(L).heap != 0) {
    /* These callers may borrow mutable storage which cannot cross admission.
    ** Emergency retries must finish before their allocator resumes. */
    while (luaC_tracing(L) && luaC_traceepoch(g) == epoch) {
      luaC_advancetrace(L);
      if (!luaC_tracing(L) || luaC_traceepoch(g) != epoch) break;
      luaC_tracebatch(L, LUA_TRACE_BATCH);
    }
  }
  else {
    LuaWorldScope scope;
    unsigned batches = 0;
    if (!luaC_tracepending(g))
      luaC_advancetrace(L);
    if (L->world_depth != 0) g->gcstopem = 0;
    scope = luaW_suspend(L);
    while (luaC_tracing(L) && luaC_traceepoch(g) == epoch) {
      lu_mem done;
      if (!luaC_tracepending(g))
        luaC_advancetrace(L);
      if (!luaC_tracing(L) || luaC_traceepoch(g) != epoch) break;
      done = luaC_tracebatch(L, LUA_TRACE_BATCH);
      batches++;
      worked = done > cast(lu_mem, MAX_LMEM) - worked
        ? cast(lu_mem, MAX_LMEM) : worked + done;
      if (!complete && (done == 0 ||
          (worked >= budget && (worked >= host || batches >= 32)))) {
        /* The last publisher also services termination. Deferring an empty
        ** job until another allocation slice would retain every black object
        ** allocated in that gap and inflate the following cycle's live base. */
        if (luaC_tracing(L) && luaC_traceepoch(g) == epoch &&
            !luaC_tracepending(g))
          luaC_advancetrace(L);
        break;
      }
      /* A table writer can hold the layout while it waits for old storage
      ** readers. This batch has returned every borrowed view. Publish that
      ** boundary before retrying a weak table owned by the parked writer. */
      if (l_unlikely(luaW_control(&g->world) & LUA_WORLD_STORAGE_WAIT))
        luaHS_quiescent(L);
      luaX_pollrequests(L);
      luaQ_poll(L);
      if (done == 0) waittraceprogress(L, epoch);
    }
    luaW_restore(L, scope, L->native_depth);
  }
  if (luaC_traceepoch(g) == epoch && L->assist_epoch ==
      __atomic_load_n(&g->world.work_epoch, __ATOMIC_ACQUIRE))
    L->trace_debt = worked >= L->trace_debt ? 0 : L->trace_debt - worked;
  return worked;
}

static lu_mem tracework (lua_State *L, uint64_t epoch, lu_mem budget,
                         int complete) {
  return traceslice(L, epoch, budget, complete, 0);
}

static int atomic (lua_State *L) {
  global_State *g = G(L);
  uint64_t epoch = luaC_traceepoch(g);
  tracework(L, epoch, cast(lu_mem, MAX_LMEM), 1);
  return luaC_traceepoch(g) == epoch;
}

/* Each slice returns all claimed records before a poll or ownership handoff.
** Explicit and emergency callers pay the complete job; allocation assists and
** VM polls can supply bounded work without retaining a driver. */
static lu_mem sweepwork (lua_State *L, lu_mem budget, int complete) {
  global_State *g = G(L);
  uint64_t epoch = g->sweep_plan.epoch;
  lu_mem worked = 0;
  int quiescent = g->gcemergency || L->object_scopes != NULL ||
                  luaW_scope(L).heap != 0;
  LuaWorldScope scope = {0};
  if (!quiescent) {
    if (L->world_depth != 0) g->gcstopem = 0;
    scope = luaW_suspend(L);
  }
  lu_mem start = __atomic_load_n(&g->sweep_plan.scanned, __ATOMIC_RELAXED);
  while (luaC_sweeping(L) && g->sweep_plan.epoch == epoch) {
    lu_mem done = luaC_sweepbatch(L, LUA_TRACE_BATCH, complete && !quiescent);
    worked = done > cast(lu_mem, MAX_LMEM) - worked
      ? cast(lu_mem, MAX_LMEM) : worked + done;
    if (!complete) {
      /* Page scans are charged to the shared work counter. Count progress
      ** by other sweepers towards this slice, but return only the objects
      ** this driver handled for its local allocation debt. */
      lu_mem now = __atomic_load_n(&g->sweep_plan.scanned, __ATOMIC_RELAXED);
      if (done == 0 || worked >= budget || now - start >= budget) break;
    }
    if (!quiescent) {
      luaX_pollrequests(L);
      luaQ_poll(L);
      if (done == 0) {
        luaX_checksync(pthread_mutex_lock(&g->world.mutex));
        if (luaC_sweeping(L) && g->sweep_plan.epoch == epoch &&
            g->sweep_plan.busy != 0 && !luaC_sweepready(g))
          luaW_waitcollector(L, LUA_WAIT_PHASE);
        luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
      }
    }
  }
  if (!quiescent) luaW_restore(L, scope, L->native_depth);
  return worked;
}

void luaC_waitsweep (lua_State *L) {
  LuaGCFrame frame;
  if (!luaC_sweeping(L)) return;
  luaC_entergc(L, &frame);
  while (luaC_sweeping(L)) sweepwork(L, cast(lu_mem, MAX_LMEM), 1);
  luaC_leavegc(L, &frame);
}

/* Restoring a caller's quiescent scope can admit a later cycle before the
** scope is reacquired. Recheck both shared jobs before changing collector
** mode; draining marking and sweeping only once leaves that handoff open. */
static void waitcollection (lua_State *L) {
  while (luaC_tracing(L) || luaC_sweeping(L)) {
    if (luaC_tracing(L)) atomic(L);
    luaC_waitsweep(L);
  }
}

static void assistsweep (lua_State *L, int allocating) {
  LuaGCFrame frame;
  lu_mem budget;
  int pressure = allocating && luaC_cyclepressure(L);
  if (!luaC_sweeping(L) || !gcrunning(G(L)) || luaC_ingc(L) ||
      L->reclaiming || L->object_scopes != NULL || luaW_scope(L).heap != 0)
    return;
  budget = allocating && L->trace_debt >= LUA_GC_ASSIST_BYTES
    ? L->trace_debt : 1;
  luaC_entergc(L, &frame);
  {
    /* The shared allowance applies to sweeping as well as marking. A worker
    ** with little local debt must help finish an overdue cohort before its
    ** next allocation; concurrent helpers retain ordinary batch ownership. */
    lu_mem due = pressure || !allocating ? budget : luaP_sweepbudget(L, budget);
    lu_mem worked = pressure || due != 0 ? sweepwork(L, due, pressure) : 0;
    if (!pressure && due == 0) L->trace_debt = 0;
    L->trace_debt = worked >= L->trace_debt ? 0 : L->trace_debt - worked;
  }
  if (luaC_retired(L) != NULL || L->reclaim_pages) luaC_reclaim(L);
  luaC_leavegc(L, &frame);
}

void luaC_pollsweep (lua_State *L) {
  assistsweep(L, 0);
}

void luaC_assistsweep (lua_State *L) {
  assistsweep(L, 1);
}


/*
** Do a sweep step. The normal case (not fast) sweeps at most GCSWEEPMAX
** elements. The fast case sweeps the whole list.
*/
static int sweepstep (lua_State *L, global_State *g, int fast) {
  uint64_t interrupted = g->trace_interrupt, epoch = luaC_traceepoch(g);
  sweepwork(L, GCSWEEPMAX * sizeof(GCObject), fast);
  return interrupted == g->trace_interrupt && epoch == luaC_traceepoch(g);
}


/*
** Performs one incremental "step" in an incremental garbage collection.
** Marking drives the shared concurrent job; any execution may complete its
** phases. Sweeping retires GCSWEEPMAX objects, or the whole list when 'fast'.
*/

#define step2pause	-3  /* finished collection; entered pause state */
#define atomicstep	-2  /* atomic step */
#define step2minor	-1  /* moved to minor collections */
#define stepinterrupted -4  /* an emergency completed suspended collection */


static unsigned majorfinish (global_State *g, int user) {
  return !user && luaC_policy(g) == 0 && luaC_defaultsteps(g)
       ? TRACE_ADAPTIVE : TRACE_MAJOR;
}

static l_mem singlestep (lua_State *L, int fast, l_mem budget, int user) {
  global_State *g = G(L);
  l_mem stepresult;
  lua_assert(!g->gcstopem);  /* collector is not reentrant */
  g->gcstopem = 1;  /* no emergency collections while collecting */
  switch (luaC_state(g)) {
    case GCSpause: {
      restartcollection(L, g, majorfinish(g, user));
      luaC_setstate(g, GCSpropagate);
      stepresult = luaC_tracing(L) ? 0 : 1;
      break;
    }
    case GCSpropagate: {
      lua_assert(luaC_tracing(L));
      luaC_setstate(g, GCSenteratomic);
      stepresult = 0;
      break;
    }
    case GCSenteratomic: case GCSatomic: {
      if (!atomic(L)) {
        stepresult = stepinterrupted;
        break;
      }
      if (luaC_kind(g) == KGC_GENMINOR)
        stepresult = step2minor;
      else
        stepresult = atomicstep;
      break;
    }
    case GCSswpallgc: {  /* sweep every allocation exactly once */
      if (!sweepstep(L, g, fast)) stepresult = stepinterrupted;
      else stepresult = luaC_state(g) == GCSpause ? step2pause : GCSWEEPMAX;
      break;
    }
    case GCScallfin: {  /* call finalizers */
      if (luaC_hasfinalizers(g) && !g->gcemergency && luaD_checkminstack(L)) {
        uint64_t epoch = luaC_traceepoch(g);
        l_mem limit = budget == 0 ? MAX_LMEM : 1 + (budget - 1) / CWUFIN;
        l_mem count;
        g->gcstopem = 0;  /* ok collections during finalizers */
        count = drainfinalizers(L, limit);
        if (luaC_traceepoch(g) != epoch || luaC_state(g) != GCScallfin)
          return stepinterrupted;
        if (luaC_hasfinalizers(g)) {
          stepresult = count > MAX_LMEM / CWUFIN ? MAX_LMEM : count * CWUFIN;
          break;
        }
      }
      /* No pending work can run in this collection. */
      finishincremental(L, g);
      stepresult = step2pause;
      break;
    }
    default: lua_assert(0); return 0;
  }
  g->gcstopem = 0;
  return stepresult;
}


/*
** Advances the garbage collector until it reaches the given state.
** (The option 'fast' is only for testing; in normal code, 'fast'
** here is always true.)
*/
void luaC_runtilstate (lua_State *L, int state, int fast) {
  global_State *g = G(L);
  lua_assert(luaC_kind(g) != KGC_GENMINOR);
  while (state != luaC_state(g) && luaC_kind(g) != KGC_GENMINOR) {
    l_mem result = singlestep(L, fast, 0, 1);
    if (result == stepinterrupted || result == step2minor) return;
  }
}



/*
** Performs a basic incremental step. The step size is
** converted from bytes to "units of work"; then the function loops
** running single steps until adding that many units of work or
** finishing a cycle (pause state). Finally, it sets the debt that
** controls when next step will be performed.
*/
static l_mem incrementalwork (global_State *g, l_mem bytes) {
  return applygcparam(g, STEPMUL, bytes / cast_int(sizeof(void *)));
}

static l_mem incstepwork (global_State *g, l_mem stepsize, l_mem debt) {
  l_mem work = incrementalwork(g, stepsize);
  /* Admission and local accounting can accumulate several workers' bytes
  ** beyond the trigger. Pay for that overshoot before resetting the debt;
  ** otherwise a faster allocator can outrun a fixed tracing quantum forever.
  ** Explicit basic steps pass zero and retain the configured work size. */
  if (work != 0 && debt < 0) {
    l_mem allocated = stepsize > MAX_LMEM + debt ? MAX_LMEM : stepsize - debt;
    work = incrementalwork(g, allocated);
  }
  return work;
}

static lu_mem tracebudget (l_mem work) {
  return work > MAX_LMEM / cast_int(sizeof(void *))
    ? cast(lu_mem, MAX_LMEM) : cast(lu_mem, work * cast_int(sizeof(void *)));
}

static void incstep (lua_State *L, global_State *g, l_mem debt, int concurrent,
                     int user) {
  l_mem stepsize = applygcparam(g, STEPSIZE, 100);
  l_mem work2do = incstepwork(g, stepsize, debt);
  l_mem stres;
  int fast = (work2do == 0);  /* special case: do a full collection */
  do {  /* repeat until enough work */
    if (!fast && luaC_tracing(L)) {
      uint64_t epoch = luaC_traceepoch(g);
      lu_mem budget = tracebudget(work2do);
      if (concurrent && L->world_depth != 0) {
        /* Initialize under this request's existing boundary. The automatic
        ** request borrows no mutable Lua fields while doing graph work, so
        ** it owes no restoration of a global pause when its slice returns. */
        if (luaC_tracephase(g) == TRACE_INIT) luaC_advancetrace(L);
        g->gcstopem = 0;
        luaW_start(L);
      }
      tracework(L, epoch, budget, 0);
      if (concurrent) return;  /* shared completion owns the next idle budget */
      if (luaC_traceepoch(g) != epoch || luaC_kind(g) == KGC_GENMINOR) return;
      break;
    }
    stres = singlestep(L, fast, fast ? 0 : work2do, user);
    if (stres == stepinterrupted) return;
    if (stres == step2minor)  /* returned to minor collections? */
      return;  /* nothing else to be done here */
    else if (stres == step2pause || (stres == atomicstep && !fast))
      break;  /* end of cycle or atomic */
    else
      work2do -= stres;
  } while (fast || work2do > 0);
  if (luaC_state(g) != GCSpause)
    luaE_setdebt(g, stepsize);
}


#if !defined(luai_tracegc)
#define luai_tracegc(L,f)		((void)0)
#endif

/* Ordinary bounded traces use the barrier handshake. The first major after a
** young trace closes admission so outstanding remembered publications give
** up their intrusive links before rotating the major mark stamp. */
static void preparestep (lua_State *L, int concurrent) {
  global_State *g = G(L);
  if (!concurrent ||
      (luaC_kind(g) != KGC_GENMINOR && (luaC_state(g) != GCSpause ||
        (luaC_markstate(g) & LUA_MARK_YOUNG) ||
        incrementalwork(g, applygcparam(g, STEPSIZE, 100)) == 0)) ||
      (g->gcstp & GCSTPCLS) ||
      luaC_weakstamp(g) > UINT64_MAX - LUA_WEAK_STAMP_STEP) {
    luaW_stop(L);
    luaW_heapleave(L);
  }
}

static void finishrequest (global_State *g) {
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  __atomic_store_n(&g->gcstep_pending, 0, __ATOMIC_RELEASE);
  luaQ_wake(&g->phase_changed, &g->phase_waiters);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
}

/* Start an automatic major trace with at least one assist's worth of
** work. Otherwise even a short remaining queue can keep marking active
** until the mutator owes a full assist. Honor smaller configured steps
** and multipliers, and never raise the budget of an explicit step. */
static lu_mem majorbudget (global_State *g, l_mem size, l_mem debt, int user) {
  lu_mem budget = tracebudget(incstepwork(g, size, debt));
  if (user || budget >= LUA_GC_ASSIST_BYTES || !luaC_defaultsteps(g))
    return budget;
  return LUA_GC_ASSIST_BYTES;
}

static int markstep (lua_State *L, l_mem debt, int concurrent, int user,
                     LuaGCFrame *driver) {
  global_State *g = G(L);
  int young = luaC_kind(g) == KGC_GENMINOR;
  int arming = L->world_depth == 0;
  l_mem size = applygcparam(g, STEPSIZE, 100);
  lu_mem budget = young ? cast(lu_mem, applygcparam(g, STEPMUL, size))
                       : majorbudget(g, size, debt, user);
  int complete = young && (user || budget == 0);
  lu_mem host = 0;
  uint64_t epoch;
  lua_assert(young ? luaC_state(g) == GCSpropagate : (arming && budget != 0));
  /* A small host graph can finish before the next coroutine needs
  ** allocation barriers, even when there are no idle carriers to help.
  ** Limit extra work to the last live estimate and a bounded batch count.
  ** Only this execution delays its own wakeups. Other publishers and
  ** already running helpers can still share every batch. */
  if (arming && !young && !user && g->GCcyclelive > 0 &&
      g->GCcyclelive <= 16 * LUA_GC_ASSIST_BYTES &&
      cast(lu_mem, g->GCcyclelive) > budget && luaC_defaultsteps(g) &&
      luaQ_current() == NULL) {
    host = cast(lu_mem, g->GCcyclelive);
    driver->host_mark = 1;
  }
  starttrace(L, young ? TRACE_YOUNG : majorfinish(g, user), user && !young);
  if (arming && !user) finishrequest(g);
  epoch = luaC_traceepoch(g);
  if (arming) {
    luaW_heapleave(L);
    luaC_checksnapshot(L);
  }
  else if (concurrent) {
    luaC_advancetrace(L);
    g->gcstopem = 0;
    luaW_start(L);
  }
  if (user || complete || luaC_scanready(g))
    traceslice(L, epoch, budget, complete, host);
  if (driver->host_mark) {
    driver->host_mark = 0;
    if (luaC_scanready(g)) luaSC_notifygc(g);
  }
  if (young && user && luaC_sweeping(L) && luaC_traceepoch(g) == epoch)
    sweepwork(L, cast(lu_mem, MAX_LMEM), 1);
  if (luaC_traceepoch(g) != epoch) return 0;
  if (luaC_tracing(L)) return 0;
  if (!young) return luaC_state(g) == GCSpause || luaC_kind(g) == KGC_GENMINOR;
  if (luaC_sweeping(L)) return 0;
  return 1;
}

/* Consume the step's metadata admission or existing world stop. */
static void runstep (lua_State *L, l_mem debt, int concurrent, int user) {
  global_State *g = G(L);
  LuaGCFrame frame;
  int reclaim = 0;
  luaC_entergc(L, &frame);
  lua_assert(!g->gcemergency);
  luai_tracegc(L, 1);  /* for internal debugging */
  if (L->world_depth == 0 && luaC_state(g) == GCScallfin) {
    /* The sweep has already published the queue. Metadata ownership
    ** serializes step accounting. drainfinalizers releases it around the
    ** callbacks and singlestep rechecks the epoch after reacquiring it. */
    lua_assert(concurrent && !user && luaW_ownsheap(L));
    finishrequest(g);
    incstep(L, g, debt, concurrent, user);
    luaW_heapleave(L);
  }
  else if (L->world_depth == 0 || luaC_kind(g) == KGC_GENMINOR)
    reclaim = markstep(L, debt, concurrent, user, &frame);
  else {
    incstep(L, g, debt, concurrent, user);
    reclaim = !luaC_tracing(L) &&
              (luaC_state(g) == GCSpause || luaC_kind(g) == KGC_GENMINOR);
  }
  luai_tracegc(L, 0);  /* for internal debugging */
  /* Retiring all allocation caches and scanning every page belongs to a
  ** completed collection, not each marking/partial-sweep step. Emergency and
  ** explicit full collections still reclaim before retrying an allocation. */
  if (reclaim) L->reclaim_pages = 1;
  if (L->world_depth != 0) luaW_start(L);
  if (!L->reclaiming && L->world_depth == 0 &&
      (luaC_retired(L) != NULL || L->reclaim_pages))
    luaC_reclaim(L);
  luaC_leavegc(L, &frame);
}


l_sinline int finalizersdraining (lua_State *L) {
  global_State *g = G(L);
  /* A pending queue is a root in the next trace. Give its active drain
  ** a chance to finish before tracing and aging those same objects again.
  ** Hard pressure still starts a cycle if a callback blocks. */
  return luaC_kind(g) == KGC_GENMINOR && luaC_hasfinalizers(g) &&
         __atomic_load_n(&g->finalizer_drains, __ATOMIC_RELAXED) != 0 &&
         !luaC_cyclepressure(L);
}

/*
** Performs a basic GC step while automatic collection is enabled.
*/
void luaC_step (lua_State *L) {
  global_State *g = G(L);
  LuaGCFrame frame;
  int automatic = L->world_depth == 0;
  l_mem debt;
  if (luaC_sweeping(L)) {
    l_mem stepsize = applygcparam(g, STEPSIZE, 100);
    l_mem allocated = stepsize;
    l_mem outstanding = L->world_depth == 0
      ? luaE_getdebt(g) : 0;
    lu_mem budget;
    if (stepsize != 0 && outstanding < 0)
      allocated = stepsize > MAX_LMEM + outstanding
        ? MAX_LMEM : stepsize - outstanding;
    budget = cast(lu_mem, applygcparam(g, STEPMUL, allocated));
    uint64_t trace_epoch = luaC_traceepoch(g);
    if ((!gcrunning(g) && !luaC_ingc(L)) ||
        (L->world_depth == 0 &&
         (L->object_scopes != NULL || luaW_scope(L).heap != 0))) return;
    luaC_entergc(L, &frame);
    sweepwork(L, budget, budget == 0);
    if (budget == 0 && luaC_traceepoch(g) == trace_epoch &&
        luaC_kind(g) != KGC_GENMINOR && luaC_state(g) != GCSpause) {
      luaW_stop(L);
      luaC_runtilstate(L, GCSpause, 1);
      luaW_start(L);
    }
    luaC_leavegc(L, &frame);
    if (!L->reclaiming && L->world_depth == 0 &&
        (luaC_retired(L) != NULL || L->reclaim_pages)) luaC_reclaim(L);
    return;
  }
  if (luaC_tracing(L)) { luaC_assisttrace(L); return; }
  if (L->world_depth == 0 &&
      (L->object_scopes != NULL || luaW_scope(L).heap != 0)) return;
  if ((!gcrunning(g) && !luaC_ingc(L)) ||
      (!luaC_needstep(L) && !luaC_cyclepressure(L))) return;
  if (automatic) {
    if (finalizersdraining(L)) return;
    luaC_collectnursery(L);
    if (!gcrunning(g) || luaC_tracing(L) || luaC_sweeping(L) ||
        (!luaC_needstep(L) && !luaC_cyclepressure(L))) return;
  }
  if (L->world_depth == 0 && luaC_needassist(L))
    luaC_assistreclaim(L);
  if (automatic) {
    unsigned expected = 0;
    /* One automatic request seeks metadata while other mutators keep working. */
    if (!__atomic_compare_exchange_n(&g->gcstep_pending, &expected, 1, 0,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      if (!luaC_cyclepressure(L)) return;
      /* Allocators at the hard limit wait for the startup decision. They can
      ** assist the resulting cycle, but need no separate metadata grant. */
      luaX_checksync(pthread_mutex_lock(&g->world.mutex));
      if (__atomic_load_n(&g->gcstep_pending, __ATOMIC_ACQUIRE)) {
        L->native_depth++;
        luaW_waitcollector(L, LUA_WAIT_START);
        L->native_depth--;
      }
      luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
      if (luaC_tracing(L)) luaC_assisttrace(L);
      else if (luaC_sweeping(L)) luaC_assistsweep(L);
      return;
    }
  }
  /* An automatic step needs no queued metadata grant until shared allocation
  ** reaches the pressure limit. A full collector preparing its trace can
  ** still need the allocating task to reach a nursery checkpoint. */
  if (automatic && !luaC_cyclepressure(L)) {
    if (!luaW_trycollectenter(L)) {
      finishrequest(g);
      return;
    }
  }
  else luaW_collectenter(L);
  /* Revalidate under metadata ownership, including unpublished local debt. */
  if (luaC_tracing(L) || luaC_sweeping(L) || (!gcrunning(g) && !luaC_ingc(L)) ||
      (!luaC_needstep(L) && !luaC_cyclepressure(L)) ||
      (automatic && finalizersdraining(L))) {
    if (automatic) finishrequest(g);
    luaW_heapleave(L);
    return;
  }
  /* An automatic finalizer slice needs no new root rendezvous. */
  if (!automatic || luaC_state(g) != GCScallfin)
    preparestep(L, automatic);
  if (automatic && L->world_depth != 0)
    finishrequest(g);  /* followers wait for the world to resume */
  debt = automatic ? luaE_getdebt(g) : 0;
  runstep(L, debt, automatic, 0);
}


static void completefinalizers (lua_State *L, uint64_t epoch) {
  global_State *g = G(L);
  if (luaC_traceepoch(g) != epoch || luaC_state(g) != GCScallfin) return;
  luaW_collectenter(L);
  if (luaC_traceepoch(g) == epoch && luaC_state(g) == GCScallfin &&
      luaD_checkminstack(L)) {
    luaW_heapleave(L);
    luaC_runfinalizers(L);
    luaW_collectenter(L);
  }
  if (luaC_traceepoch(g) == epoch && luaC_state(g) == GCScallfin)
    finishincremental(L, g);
  luaW_heapleave(L);
}

/* Join the current cohort. A basic incremental request lends one slice;
** a young-generation request finishes the minor collection it joined. */
static void stepactive (lua_State *L) {
  global_State *g = G(L);
  uint64_t epoch = luaC_traceepoch(g);
  int marking = luaC_tracing(L);
  int young = marking ? g->trace_plan.finish == TRACE_YOUNG
                       : g->sweep_plan.kind == SWEEP_YOUNG;
  l_mem size = applygcparam(g, STEPSIZE, 100);
  l_mem work = incrementalwork(g, size);
  int complete = young || work == 0;
  if (marking) {
    lu_mem budget = young ? cast(lu_mem, applygcparam(g, STEPMUL, size))
                         : tracebudget(work);
    tracework(L, epoch, budget, complete);
  }
  if (luaC_traceepoch(g) == epoch && luaC_sweeping(L) && (!marking || complete))
    sweepwork(L, cast(lu_mem, applygcparam(g, STEPMUL, size)), complete);
  if (!young && complete) completefinalizers(L, epoch);
  if (!L->reclaiming && L->world_depth == 0 &&
      (luaC_retired(L) != NULL || L->reclaim_pages)) luaC_reclaim(L);
}


typedef struct LuaUserStep {
  uint64_t major, epoch;
} LuaUserStep;

static void userstep (lua_State *L, void *argument) {
  global_State *g = G(L);
  LuaUserStep *step = argument;
  if (!luaC_tracing(L) && !luaC_sweeping(L)) {
    luaW_collectenter(L);
    /* Another admitted request may have started or completed this step
    ** while we waited. Keep the permit only when starting new work. */
    if (!luaC_tracing(L) && !luaC_sweeping(L) && luaC_traceepoch(g) == step->epoch &&
        __atomic_load_n(&g->major_completed, __ATOMIC_ACQUIRE) == step->major) {
      LuaWorldScope scope = luaW_scope(L);
      int concurrent = scope.collection == 0 && scope.heap == 1 &&
                       L->object_scopes == NULL;
      preparestep(L, concurrent);
      runstep(L, 0, concurrent, 1);
      return;
    }
    luaW_heapleave(L);
  }
  if (luaC_tracing(L) || luaC_sweeping(L)) stepactive(L);
}

/* world.mutex orders ownership, completion and wait registration. Odd
** request numbers distinguish the current driver from an older caller
** which may still be unwinding or running post-collection callbacks. */
static void releaseminor (global_State *g) {
  LuaScheduler *s = __atomic_load_n(&g->scheduler, __ATOMIC_ACQUIRE);
  lua_assert(g->minor_request & 1);
  g->minor_request++;
  if (s != NULL) __atomic_store_n(&s->minor_driver, NULL, __ATOMIC_RELEASE);
  luaQ_wake(&g->phase_changed, &g->minor_waiters);
}

void luaC_publishminor (global_State *g) {
  g->minor_completed++;
  if (g->minor_request & 1) releaseminor(g);
}

static int joinminor (lua_State *L, uint64_t *request, int basic) {
  global_State *g = G(L);
  uint64_t completed;
  int assist;
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  completed = g->minor_completed;
  while (g->minor_completed == completed && luaC_kind(g) == KGC_GENMINOR &&
         (!luaC_sweeping(L) || g->sweep_plan.kind == SWEEP_YOUNG)) {
    if (!(g->minor_request & 1)) {
      /* A basic step has no shared minor work when all previous survivors
      ** were promoted or retired and there is no remembered work left. */
      if (basic &&
          __atomic_load_n(&g->young_work, __ATOMIC_ACQUIRE) == 0 &&
          !__atomic_load_n(&g->barrier_ready, __ATOMIC_ACQUIRE) &&
          !luaC_tracing(L) && !luaC_sweeping(L) && !luaW_stopped(&g->world)) {
        luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
        return 0;
      }
      *request = ++g->minor_request;
      if (!luaC_tracing(L) && !luaC_sweeping(L)) luaSC_leadminor(L);
      break;
    }
    /* An abandoned request publishes no completion. Try again as a driver. */
    luaW_waitcollector(L, LUA_WAIT_MINOR);
  }
  assist = g->minor_completed == completed;
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  return assist;
}

int luaC_userstep (lua_State *L, l_mem bytes) {
  global_State *g = G(L);
  LuaUserStep step = {__atomic_load_n(&g->major_completed, __ATOMIC_ACQUIRE),
                      luaC_traceepoch(g)};
  LuaGCFrame frame;
  int status = LUA_OK;
  int hosttables = 0;
  if (g->gcstp & (GCSTPGC | GCSTPCLS)) return -1;
  if (bytes > 0) {
    luaP_spend(g, bytes);
    if (!luaC_needstep(L)) return 0;
  }
  /* A manual step of the default incremental policy can drive a full
  ** cycle. Leave automatic selection available for future allocations. */
  if (luaC_policy(g) == 0 && luaC_kind(g) != KGC_INC) {
    luaW_stop(L);
    if (luaC_policy(g) == 0) {
      waitcollection(L);
      changemode(L, KGC_INC);
    }
    luaW_start(L);
  }
  luaC_entergc(L, &frame);
  if (luaC_kind(g) == KGC_GENMINOR && L->object_scopes == NULL &&
      !luaW_ownsheap(L)) {
    uint64_t request = 0;
    /* A shared collection clears the construction list. Remember the
    ** pressure now, but finish this step before changing allocation. */
    hosttables = L->task_owner == NULL && L->resume_active && !L->host_cache &&
                 L->nursery_tables >= LUA_NURSERY_MIN_TABLES;
    if (joinminor(L, &request, bytes == 0)) {
      step.epoch = luaC_traceepoch(g);
      if (request == 0) userstep(L, &step);
      else {
        status = luaD_rawrunprotected(L, userstep, &step);
        luaX_checksync(pthread_mutex_lock(&g->world.mutex));
        if (g->minor_request == request) releaseminor(g);
        luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
      }
    }
  }
  else userstep(L, &step);
  luaC_leavegc(L, &frame);
  if (status != LUA_OK) luaD_throw(L, status);
  /* Keep short-lived tables local between minor requests. Allow one
  ** default GC step of initial growth per host. */
  if (hosttables && L->task_owner == NULL && luaC_kind(g) == KGC_GENMINOR &&
      g->gcparams[LUA_GCPSTEPSIZE] && g->gcparams[LUA_GCPSTEPMUL])
    luaTK_openhostheap(L, LUAI_GCSTEPSIZE);
  return __atomic_load_n(&g->major_completed, __ATOMIC_ACQUIRE) != step.major;
}


/*
** Perform a full collection in incremental mode.
** A new major rotates its stamp, so no preparatory whitening sweep is needed.
*/
static void fullinc (lua_State *L, global_State *g) {
  uint64_t interrupted = g->trace_interrupt;
  /* finish any pending sweep phase to start a new cycle */
  luaC_runtilstate(L, GCSpause, 1);
  if (g->trace_interrupt != interrupted || luaC_kind(g) == KGC_GENMINOR) return;
  singlestep(L, 1, 0, 1);  /* begin exactly one fresh cycle */
  luaC_runtilstate(L, GCSpause, 1);  /* finish collection */
}

/* Each phase can be completed by a helper. Check the trace epoch before
** driving the next phase so a caller never takes over a later collection. */
static void completecycle (lua_State *L, uint64_t epoch) {
  global_State *g = G(L);
  if (luaC_traceepoch(g) != epoch) return;
  if (luaC_tracing(L)) tracework(L, epoch, cast(lu_mem, MAX_LMEM), 1);
  if (luaC_traceepoch(g) == epoch && luaC_sweeping(L))
    sweepwork(L, cast(lu_mem, MAX_LMEM), 1);
  completefinalizers(L, epoch);
}

/* Publish the upcoming epoch before sealing its first nursery. A follower
** entering during preparation can already have objects in a new cohort
** and must wait for a fresh full cycle. Metadata ownership prevents other
** cycles from starting before this epoch has been installed. */
static uint64_t startfullcycle (lua_State *L) {
  global_State *g = G(L);
  unsigned finish = TRACE_MAJOR;
  uint64_t epoch = luaC_traceepoch(g) + 1;
  __atomic_store_n(&g->full_trace_epoch, epoch, __ATOMIC_RELEASE);
  luaC_preparefull(L);
  luaW_stop(L);
  luaW_heapleave(L);
  if (g->allocator.function != luaAL_builtin) luaM_drainsparepages(L);
  if (luaC_kind(g) == KGC_GENMINOR) {
    minor2inc(g);
    finish = TRACE_GENERATIONAL;
  }
  starttrace(L, finish, 0);
  luaC_advancetrace(L);
  lua_assert(epoch == luaC_traceepoch(g));
  __atomic_fetch_and(&g->world.control, ~cast(LuaWorldControl, LUA_WORLD_SEAL_NURSERIES),
                     __ATOMIC_SEQ_CST);
  luaW_start(L);
  return epoch;
}

/* Wait for a cycle that starts after this caller entered. Drivers own no
** private continuation, so a follower can finish the published cycle even
** if its starter parks or unwinds. */
static void fullconcurrent (lua_State *L) {
  global_State *g = G(L);
  uint64_t before = __atomic_load_n(&g->full_trace_epoch, __ATOMIC_ACQUIRE);
  uint64_t epoch, interrupted = g->trace_interrupt;
  int started = 0;
  for (;;) {
    luaW_collectenter(L);
    epoch = __atomic_load_n(&g->full_trace_epoch, __ATOMIC_RELAXED);
    if (epoch != before) {
      luaW_heapleave(L);
      break;
    }
    if (!luaC_tracing(L) && !luaC_sweeping(L) && luaC_state(g) != GCScallfin) {
      interrupted = g->trace_interrupt;
      epoch = startfullcycle(L);
      started = 1;
      break;
    }
    epoch = luaC_traceepoch(g);
    luaW_heapleave(L);
    completecycle(L, epoch);
  }
  completecycle(L, epoch);
  if (g->trace_interrupt != interrupted && luaC_hasfinalizers(g))
    luaC_runfinalizers(L);
  if (started) {
    trimstacks(L, epoch);
    L->reclaim_pages = 1;
  }
  /* Idle carriers publish retired batches on the main state's stable queue.
  ** Reclaim unclaimed work using this caller's execution and allocator scope. */
  luaC_adoptretired(L, mainthread(g));
  if (luaC_retired(L) != NULL || L->reclaim_pages) luaC_reclaim(L);
}

/*
** Performs a full GC cycle; if 'isemergency', set a flag to avoid
** some operations which could change the interpreter state in some
** unexpected ways (running finalizers and shrinking some structures).
** Emergency retries complete the shared trace under quiescence, including
** fields held by the failing allocator, before returning reclaimed storage.
*/
void luaC_fullgc (lua_State *L, int isemergency) {
  global_State *g = G(L);
  LuaGCFrame frame;
  uint64_t interrupted;
  if (!isemergency && L->world_depth == 0 && !luaW_ownsheap(L) &&
      L->object_scopes == NULL && !L->reclaiming) {
    luaC_entergc(L, &frame);
    fullconcurrent(L);
    luaC_leavegc(L, &frame);
    luaHS_reclaim(L, LUAHS_DRAIN);
    return;
  }
  luaW_stop(L);
  luaC_sealtasks(L);
  luaC_entergc(L, &frame);
  lua_assert(!g->gcemergency);
  interrupted = g->trace_interrupt;
  g->gcemergency = cast_byte(isemergency);  /* set flag */
  if (isemergency) {
    luaM_drainsparepages(L);
    luaE_trimstringcaches(L);
  }
  if (isemergency && luaC_sweeping(L)) g->trace_interrupt++;
  if (isemergency && luaC_tracing(L)) {
    g->trace_interrupt++;
    L->trace_snapshot = 0;
    luaC_snapshot(L, L);
  }
  waitcollection(L);
  if (luaC_kind(g) == KGC_GENMINOR) fullgen(L, g);
  else fullinc(L, g);
  luaC_waitsweep(L);
  L->reclaim_pages = 1;
  /* An allocation retry may still borrow its caller's stack/object storage.
  ** Finish emergency destruction before relinquishing that quiescent scope. */
  if (isemergency) {
    luaHS_reclaim(L, LUAHS_DRAIN);
    luaC_reclaim(L);
  }
  g->gcemergency = 0;
  if (!isemergency && g->trace_interrupt != interrupted && luaC_hasfinalizers(g))
    luaC_runfinalizers(L);
  if (!isemergency) trimstacks(L, luaC_traceepoch(g));
  if (g->allocator.function != luaAL_builtin) luaM_drainsparepages(L);
  luaW_start(L);
  if (!L->reclaiming && L->world_depth == 0 &&
      (luaC_retired(L) != NULL || L->reclaim_pages))
    luaC_reclaim(L);
  luaC_leavegc(L, &frame);
  luaHS_reclaim(L, LUAHS_DRAIN);
}

/* }====================================================== */


