/* Reachability-based sharing, before publication. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"
#include "laccess.h"
#include "lfunc.h"
#include "lgc.h"
#include "ltable.h"
#include "ltableaccess.h"
#include "ltm.h"


l_sinline void packrecordfield (Table *table, Value *payload, unsigned index,
                                 lu_byte tag) {
  TValue value = {0};
  uint64_t packed;
  if (tag == LUA_VNUMFLT) {
    if (payload->bits < LUA_RECORD_FLOAT_EMPTY)
      luaH_setrecordtag(&table->arraydata, index, LUA_RECORD_FLOAT);
    return;
  }
  settt_(&value, tag);
  if (tag == LUA_VNUMINT) val_(&value) = *payload;
  packed = luaH_packrecord(&value);
  if (packed != LUA_RECORD_FROZEN) {
    __atomic_store_n(&payload->bits, packed, __ATOMIC_RELEASE);
    luaH_setrecordtag(&table->arraydata, index, LUA_RECORD_PACKED);
  }
}

/* The owner is still the only mutator. During tracing leave record fields
** intact for any scanner that sampled them. Packing an integer array keeps
** its tag lane free of references for both layouts. */
luaAT_entry(static, int, shareleaf,
    (lua_State *L, Table *table), (L, table)) {
  enum { LEAF_SLOTS = 4 };
  Node *nodes = table->node;
  LuaRecordShape keys = luaH_recordshape(nodes);
  unsigned i, size;
  int tracing = luaC_tracing(L);
  if (table->metatable != NULL ||
      (__atomic_load_n(&table->sequence, __ATOMIC_RELAXED) & 1) ||
      luaC_tasktable(table) || (tracing && !luaC_strongtable(G(L), table)))
    return 0;
  if (keys != 0) {
    uintptr_t tags = table->arraydata;
    lua_assert((tags & (LUA_RECORD_TAGS | LUA_RECORD_BACKING)) == LUA_RECORD_TAGS);
    for (i = 0; i < luaH_recordcount(keys); i++)
      if (luaH_recordtag(tags, i) & BIT_ISCOLLECTABLE) return 0;
    if (!tracing) {
      for (i = 0; i < luaH_recordcount(keys); i++)
        packrecordfield(table, luaH_inlinerecordvalues(table) + i, i,
                         luaH_recordtag(tags, i));
    }
  }
  else {
    unsigned limit = nodes == &luaH_dummynode ? LUA_SHARED_INTEGER_ARRAY_MIN
                                             : LEAF_SLOTS;
    if (table->asize > limit || luaH_hashdir(nodes) != NULL) return 0;
    size = luaH_nodesize(nodes);
    if (size > limit - table->asize) return 0;
    for (i = 0; i < table->asize; i++)
      if (*getArrTag(table, i) & BIT_ISCOLLECTABLE) return 0;
    for (i = 0; i < size; i++)
      if (!isempty(gval(nodes + i)) && (iscollectable(gval(nodes + i)) ||
          (keyiscollectable(nodes + i) && !keyisshrstr(nodes + i))))
        return 0;
    if (table->asize == LUA_SHARED_INTEGER_ARRAY_MIN)
      luaH_shareintegerarray(table);
  }
  if (tracing) luaC_traceobject(L, obj2gco(table));
  __atomic_store_n(&table->sharing, LUA_OBJECT_SHARED, __ATOMIC_RELEASE);
  return 1;
}

int luaA_tryshareleaf (lua_State *L, Table *table) {
  return __atomic_load_n(&table->sharing, __ATOMIC_ACQUIRE) == cast(uintptr_t, L) &&
         shareleaf(L, table);
}

/* A row still bound to its page has no outgoing graph. One release publishes
** all such rows on that page, including rows visible through other roots. */
l_sinline void publishrowpage (lua_State *L, LuaAllocPage *page,
                                uintptr_t pageowner) {
  if (pageowner != 0) {
    lua_assert((pageowner & ~LUA_PAGE_TASK_PRIVATE) == cast(uintptr_t, L));
    if (pageowner & LUA_PAGE_TASK_PRIVATE) luaC_publishtask(L);
    __atomic_store_n(&page->task_owner, 0, __ATOMIC_RELEASE);
  }
}

l_sinline int sharepage (lua_State *L, GCObject *object, uintptr_t owner) {
  LuaAllocPage *page = luaA_ownerpage(owner);
  if (page == NULL) return 0;
  lua_assert(object->tt == LUA_VTABLE);
  UNUSED(object);
  publishrowpage(L, page, luaMP_pageowner(page));
  return 1;
}

static void enqueue (lua_State *L, GCObject *object, GCObject **pending,
                      int strong) {
  uintptr_t *state;
  uintptr_t owner;
  if (object == NULL || (state = luaA_sharing(object)) == NULL) return;
  owner = __atomic_load_n(state, __ATOMIC_ACQUIRE);
  if ((owner & LUA_OBJECT_SHARED) || sharepage(L, object, owner)) return;
  lua_assert(owner == cast(uintptr_t, L));
  if ((object->tt == LUA_VTABLE && luaC_tasktable(gco2t(object))) ||
      luaC_taskuserdata(object))
    luaC_publishtask(L);
  /* A strong edge keeps the leaf alive without a temporary queue link.
  ** For a weak edge the pending list is also a root across ownership waits. */
  if (strong && object->tt == LUA_VTABLE && shareleaf(L, gco2t(object)))
    return;
  /* The queue is a temporary root even for a graph reached through weak edges.
  ** Table ownership resolves the current weak cutoff before enqueueing them. */
  luaC_tracepointer(L, object);
  if (object->tt == LUA_VUPVAL) luaF_publishupval(L, gco2upv(object));
  if (*pending != NULL) luaC_objbarrier(L, object, *pending);
  __atomic_store_n(state, cast(uintptr_t, *pending) | LUA_OBJECT_SHARED,
                    __ATOMIC_RELEASE);
  *pending = object;
}

/* Layout ownership keeps the array's slots stable. A row detached for
** mutation may have outgoing edges and must follow the normal promotion
** path. Once the page is shared, any new detachment inherits that state. */
static int sharerowrun (lua_State *L, GCObject *anchor, unsigned count,
                         GCObject **pending) {
  LuaAllocBlock *block = cast(LuaAllocBlock *, anchor) - 1;
  LuaAllocPage *page = luaMP_page(block);
  uintptr_t owner;
  uint64_t *marks;
  unsigned first;
  if (page == NULL || (marks = luaMP_leafmarks(page)) == NULL) return 0;
  owner = luaMP_pageowner(page);
  if (owner & LUA_PAGE_TASK_PRIVATE) return 0;
  first = luaMP_slotindex(page, block);
  if (count > page->capacity - first) return 0;
  while (count != 0) {
    unsigned start = first % 8, span = 8 - start, fallback;
    uint64_t lanes, detached, word;
    if (span > count) span = count;
    lanes = luaMP_markmask(start, span);
    word = __atomic_load_n(&marks[first / 8], __ATOMIC_ACQUIRE);
    detached = (word >> LUA_PAGE_MARK_DETACHED_BIT) & lanes;
    if (detached != lanes && owner != 0) {
      publishrowpage(L, page, owner);
      owner = 0;
    }
    fallback = luaMP_markbits(detached);
    while (fallback != 0) {
      unsigned slot = first - start + cast_uint(__builtin_ctz(fallback));
      enqueue(L, cast(GCObject *, luaMP_slotblock(page, slot) + 1), pending, 1);
      fallback &= fallback - 1;
    }
    first += span;
    count -= span;
  }
  return 1;
}

static void sharearraypart (lua_State *L, const Table *table, unsigned first,
                            unsigned end, GCObject **pending, int strong) {
  unsigned i;
  for (i = first; i < end; i++)
    if (*getArrTag(table, i) & BIT_ISCOLLECTABLE)
      enqueue(L, getArrVal(table, i)->gc, pending, strong);
}

static void __attribute__((noinline)) sharearraycards (
    lua_State *L, const Table *table, GCObject **pending) {
  uint64_t *cards = luaH_arraycards(table);
  unsigned first;
  for (first = 0; first < table->asize; first += LUA_ARRAY_CARD_SLOTS) {
    unsigned end = first + LUA_ARRAY_CARD_SLOTS;
    uint64_t stamp = __atomic_load_n(&cards[first / LUA_ARRAY_CARD_SLOTS],
                                      __ATOMIC_ACQUIRE);
    if (stamp == LUA_ARRAY_CARD_SCALAR) continue;
    if (end > table->asize) end = table->asize;
    if (luaH_cardhasrun(stamp)) {
      unsigned start = first + luaH_cardrunstart(stamp);
      unsigned count = luaH_cardruncount(stamp);
      if (start + count <= end && *getArrTag(table, start) == ctb(LUA_VTABLE) &&
          sharerowrun(L, getArrVal(table, start)->gc, count, pending)) {
        sharearraypart(L, table, first, start, pending, 1);
        sharearraypart(L, table, start + count, end, pending, 1);
        continue;
      }
    }
    sharearraypart(L, table, first, end, pending, 1);
  }
}

static void value (lua_State *L, const TValue *edge, GCObject **pending,
                    int strong) {
  if (iscollectable(edge)) enqueue(L, gcvalue(edge), pending, strong);
}

void luaA_share (lua_State *L, GCObject *object) {
  LuaSharingRoots roots;
  uintptr_t *initial, owner;
  if (object == NULL) return;
  initial = luaA_sharing(object);
  if (initial == NULL) {
    if (luaC_taskstring(object)) luaC_publishtask(L);
    return;
  }
  owner = __atomic_load_n(initial, __ATOMIC_ACQUIRE);
  if ((owner & LUA_OBJECT_SHARED) || sharepage(L, object, owner)) return;
  /* Keep children discovered by transitive promotion on the pending root
  ** list. In particular a weak edge must survive a later promotion wait. */
  if (object->tt == LUA_VTABLE && owner == cast(uintptr_t, L) &&
      shareleaf(L, gco2t(object))) return;
  roots.previous = L->sharing_roots;
  roots.pending = roots.current = NULL;
  L->sharing_roots = &roots;
  enqueue(L, object, &roots.pending, 0);
  while (roots.pending != NULL) {
    GCObject *current = roots.pending;
    uintptr_t *state = luaA_sharing(current);
    roots.current = current;
    roots.pending = cast(GCObject *, __atomic_load_n(state, __ATOMIC_RELAXED) &
                                 ~LUA_OBJECT_SHARED);
    /* The temporary heap link is a GC edge too. Preserve it before removal,
    ** including if a new epoch began while this promoter was parked. */
    if (roots.pending != NULL) luaC_tracepointer(L, roots.pending);
    __atomic_store_n(state, LUA_OBJECT_SHARED, __ATOMIC_RELEASE);
    if (current->tt == LUA_VUPVAL) {
      /* Enqueue materialized an open binding before switching its storage. */
      TValue edge;
      luaF_loadshared(gco2upv(current), &edge);
      value(L, &edge, &roots.pending, 1);
    }
    else {
      LuaObjectScope scope;
      unsigned i;
      luaA_begin(L, current, &scope);
      switch (current->tt) {
        case LUA_VTABLE: {
          Table *table = gco2t(current);
          LuaRecordShape keys = luaH_recordshape(table->node);
          unsigned p, parts = luaH_hashparts(table);
          int strong = table->metatable == NULL && luaH_strongaccess(L, table);
          enqueue(L, cast(GCObject *, table->metatable), &roots.pending, 1);
          if (keys != 0) {
            uintptr_t tags = table->arraydata;
            Value *values = luaH_inlinerecordvalues(table);
            lua_assert(luaH_recordbacking(tags) == NULL);
            for (i = 0; i < luaH_recordcount(keys); i++) {
              lu_byte tag = luaH_recordtag(tags, i);
              if (tag & BIT_ISCOLLECTABLE)
                enqueue(L, values[i].gc, &roots.pending, strong);
              else packrecordfield(table, values + i, i, tag);
            }
            break;
          }
          if (strong && table->asize >= LUA_ARRAY_CARD_MIN)
            sharearraycards(L, table, &roots.pending);
          else sharearraypart(L, table, 0, table->asize, &roots.pending, strong);
          if (table->asize >= LUA_SHARED_INTEGER_ARRAY_MIN)
            luaH_shareintegerarray(table);
          for (p = 0; p < parts; ++p) {
            Node *node = luaH_hashnodes(table, p), *end = node + luaH_nodesize(node);
            for (; node < end; ++node) {
              if (!isempty(gval(node))) {
                if (keyiscollectable(node))
                  enqueue(L, gckey(node), &roots.pending, strong);
                value(L, gval(node), &roots.pending, strong);
              }
            }
          }
          break;
        }
        case LUA_VLCL: {
          LClosure *closure = gco2lcl(current);
          for (i = 0; i < closure->nupvalues; i++)
            enqueue(L, cast(GCObject *, closure->upvals[i]), &roots.pending, 1);
          break;
        }
        case LUA_VCCL: {
          CClosure *closure = gco2ccl(current);
          for (i = 0; i < closure->nupvalues; i++)
            value(L, &closure->upvalue[i], &roots.pending, 1);
          break;
        }
        default: {
          Udata *userdata = gco2u(current);
          enqueue(L, cast(GCObject *, userdata->metatable), &roots.pending, 1);
          for (i = 0; i < userdata->nuvalue; i++)
            value(L, &userdata->uv[i].uv, &roots.pending, 1);
          break;
        }
      }
      luaA_end(L, &scope);
    }
    roots.current = NULL;
  }
  L->sharing_roots = roots.previous;
}

void luaA_sharevalue (lua_State *L, const TValue *edge) {
  if (iscollectable(edge)) luaA_share(L, gcvalue(edge));
}

void luaA_publish (lua_State *L, GCObject *owner, const TValue *edge) {
  uintptr_t *state = luaA_sharing(owner);
  if (__atomic_load_n(state, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED)
    luaA_sharevalue(L, edge);
}

/* Borrow a layout lane for the finalizer decision. A __gc edit must close
** that layout and drain the lanes, so the mark and its ordering stay inside
** the binding operation. Publish receivers with user values before taking
** the lane. A receiver without user values can publish its sole edge here. */
int luaA_bindprivateuserdata (lua_State *L, Udata *userdata, Table *mt) {
  global_State *g = G(L);
  GCObject *owner = obj2gco(userdata);
  LuaObjectScope receiver;
  LuaTableWriter *lane;
  TValue method;
  uint64_t layout;
  int ready, shared = 0;
  int leaf = userdata->nuvalue == 0 || luaC_taskuserdata(owner);
  if (!luaA_local(L, owner) || luaW_iscollector(L) || (g->gcstp & GCSTPCLS) ||
      !(luaA_tableowner(mt) & LUA_OBJECT_SHARED))
    return 0;
  if (!leaf) {
    if (!luaH_readshortstr(g, L, mt, g->tmname[TM_GC], &method)) return 0;
    shared = !ttisnil(&method);
    if (shared) luaA_share(L, owner);
    luaA_begin(L, owner, &receiver);
  }
  layout = __atomic_load_n(&mt->sequence, __ATOMIC_ACQUIRE);
  lane = (layout & 1) ? NULL : luaH_borrowlayout(L, mt, owner, layout);
  ready = lane != NULL && luaH_readshortstr(g, L, mt, g->tmname[TM_GC], &method) &&
          (leaf || shared || ttisnil(&method));
  if (ready) {
    if (leaf && luaC_taskuserdata(owner) &&
        luaC_bindtaskuserdata(L, userdata, mt, !ttisnil(&method))) {
      luaH_releasewriter(L, mt, lane);
      return 1;
    }
    luaC_prewriteptr(L, __atomic_load_n(&userdata->metatable, __ATOMIC_ACQUIRE), mt);
    luaA_storeudatameta(userdata, mt);
    luaC_objbarrier(L, userdata, mt);
    if (!ttisnil(&method)) {
      /* The stack still owns this receiver. Its new metatable is already
      ** shared, so there is no remaining graph to promote. */
      if (leaf)
        __atomic_store_n(&userdata->sharing, LUA_OBJECT_SHARED, __ATOMIC_RELEASE);
      luaC_registerfinalizer(L, owner);
    }
  }
  if (lane != NULL) luaH_releasewriter(L, mt, lane);
  if (!leaf) luaA_end(L, &receiver);
  return ready;
}
