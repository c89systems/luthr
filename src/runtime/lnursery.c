/* Private nurseries. See Copyright Notice in lua.h. */
#define LUA_CORE
#include "lprefix.h"

#include <string.h>

#include "laccess.h"
#include "ldebug.h"
#include "lfunc.h"
#include "lgc.h"
#include "lmem.h"
#include "lmempage.h"
#include "lnursery.h"
#include "lpacer.h"
#include "lstring.h"
#include "ltable.h"
#include "ltablestorage.h"

#define TASK_NURSERY_BYTES (2u * 1024 * 1024)
#define TASK_MATURE_BYTES (192u * 1024 * 1024)
/* Bound objects that need individual publication outside private pages. */
#define TASK_UNPAGED_BYTES (48u * 1024 * 1024)
#define TASK_YOUNG_BYTES (4 * LUA_TASK_NURSERY_START)
#define TASK_MATURE_START (TASK_NURSERY_BYTES - TASK_YOUNG_BYTES)
_Static_assert(TASK_MATURE_BYTES < UINT_MAX - TASK_YOUNG_BYTES,
               "nursery limit and retained userdata fit in unsigned");
/* Outgoing roots use 16-bit indices and a bounded snapshot directory. */
#define TASK_NURSERY_ROOT_MAX 32768u
#define TASK_MARK_BUDGET 8192u

typedef enum NurseryScan {
  NURSERY_CONSTRUCTION, NURSERY_TASK_YOUNG, NURSERY_TASK_FULL, NURSERY_TASK_ROOTS
} NurseryScan;

static void visitnursery (lua_State *L, GCObject *object, GCObject **gray,
                          NurseryScan scan);

/* The hash stores dense indices, so root snapshots visit only actual roots.
** During a local trace the low pointer bit records which roots remain live. */
l_sinline uint16_t *rootslot (lua_State *L, uintptr_t root) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  unsigned mask = heap->root_capacity * 2 - 1;
  unsigned slot = luaC_taskroothash(root) & mask;
  uint16_t *index = heap->root_index;
  while (index[slot] != 0 &&
         (heap->roots[index[slot] - 1] & ~LUA_TASK_ROOT_FLAGS) != root)
    slot = (slot + 1) & mask;
  return &index[slot];
}

static void indexroots (lua_State *L) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  unsigned i;
  memset(heap->root_index, 0, heap->root_capacity * 2 * sizeof(*heap->root_index));
  for (i = 0; i < heap->root_count; i++)
    *rootslot(L, cast(uintptr_t, luaC_taskrootat(L, i))) = cast(uint16_t, i + 1);
}

static void clearroots (lua_State *L) {
  LuaTaskHeap *heap = &L->task_owner->heap;
#if LUA_TASK_FINALIZER_HINT
  heap->finalizing_meta = NULL;
#endif
  heap->trace = (LuaNurseryTrace){0};
  L->task_mark_scan = 0;
  L->task_nursery_pending = 0;
  if (heap->root_count > heap->root_capacity / 32) {
    heap->root_count = 0;
    indexroots(L);
  }
  else {
    /* Both insertion and rehashing visit dense roots in order. Removing
    ** the newest slot first cannot break a probe for an older one. */
    while (heap->root_count != 0) {
      GCObject *root = luaC_taskrootat(L, --heap->root_count);
      *rootslot(L, cast(uintptr_t, root)) = 0;
    }
  }
}

static int growroots (lua_State *L) {
  unsigned capacity = L->task_owner->heap.root_capacity * 2;
  size_t oldsize;
  uintptr_t *old, *storage, *roots;
  LuaRootSnapshot *snapshot = NULL;
  if (capacity > TASK_NURSERY_ROOT_MAX) return 0;
  storage = cast(uintptr_t *, luaM_tryalloc(L, luaC_taskrootsize(capacity)));
  if (storage == NULL) return 0;
  if (capacity > LUA_TASK_DIRECT_ROOTS)
    snapshot = cast(LuaRootSnapshot *, luaM_tryalloc(L, luaC_rootsnapshotbytes(capacity)));
  if (!luaC_hastaskheap(L) || (capacity > LUA_TASK_DIRECT_ROOTS && snapshot == NULL)) {
    /* An allocator wait can seal the cohort. Leave the old directory in
    ** place unless both replacements are available. */
    if (snapshot != NULL)
      luaM_free_(L, snapshot, luaC_rootsnapshotbytes(capacity));
    luaM_free_(L, storage, luaC_taskrootsize(capacity));
    return 0;
  }
  if (snapshot != NULL) {
    snapshot->tt = LUA_VROOTSNAPSHOT;
    setmarked(snapshot, luaC_newmark(G(L)));
    snapshot->next = snapshot->gclist = NULL;
    snapshot->capacity = capacity;
    snapshot->epoch = 0;
    luaC_publishobjects(L, obj2gco(snapshot), obj2gco(snapshot));
    *storage = cast(uintptr_t, snapshot);
  }
  roots = storage + (snapshot != NULL);
  old = luaC_taskrootallocation(L);
  oldsize = luaC_taskrootbytes(L);
  memcpy(roots, L->task_owner->heap.roots, L->task_owner->heap.root_count * sizeof(*roots));
  L->task_owner->heap.roots = roots;
  L->task_owner->heap.root_index = cast(uint16_t *, roots + capacity);
  L->task_owner->heap.root_capacity = capacity;
  indexroots(L);
  if (oldsize != 0) luaM_free_(L, old, oldsize);
  return 1;
}

/* A mature trace can run across several polls. Reserve room for new edges
** while it decides whether the directory needs to grow. */
l_sinline unsigned rootlimit (const lua_State *L) {
  unsigned capacity = L->task_owner->heap.root_capacity;
  if (L->task_owner->heap.old_bytes >= TASK_MATURE_START &&
      capacity < TASK_NURSERY_ROOT_MAX)
    return capacity - capacity / 8;
  return capacity - 1;
}

void luaC_freetaskroots (lua_State *L) {
  LuaTaskRoot *task = L->task_owner;
  size_t size = luaC_taskrootbytes(L);
  /* Error cleanup may execute arbitrary Lua and poll after the task has
  ** returned. It must not reopen a nursery that is about to lose its owner. */
  L->task_nursery = LUA_NURSERY_INACTIVE;
  L->task_nursery_pending = 0;
  lua_assert(task->heap.root_count == 0);
  if (size != 0) {
    uintptr_t *roots = luaC_taskrootallocation(L);
    task->heap.roots = task->roots;
    task->heap.root_index = task->root_index;
    task->heap.root_capacity = LUA_TASK_INLINE_ROOTS;
    indexroots(L);
    luaM_free_(L, roots, size);
  }
}

static void taskresize (lua_State *L, l_mem change) {
  lua_assert(change >= 0 || cast(size_t, -change) <= L->task_owner->heap.live_bytes);
  L->task_owner->heap.live_bytes += change;
  luaM_privatebytes(L, change);
}

/* A private page ages its live slots together when it clears its young
** bitmap. Only tables outside those pages need an age in the header. */
l_sinline int taskslotold (LuaAllocPage *page, unsigned slot) {
  return !(luaMP_taskbits(page)->young[slot / 64] &
           (UINT64_C(1) << (slot % 64)));
}

l_sinline int tasktableold (const Table *table, uint64_t state) {
  if (state & NURSERY_PAGED) {
    const LuaAllocBlock *block = cast(const LuaAllocBlock *, table) - 1;
    LuaAllocPage *page = luaMP_page(block);
    return taskslotold(page, luaMP_slotindex(page, block));
  }
  return (state & NURSERY_TASKOLD) != 0;
}

void luaC_taskresize (lua_State *L, Table *t, l_mem change) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  lua_assert(luaC_tasktable(t));
  if (heap->trace.table == t) heap->trace.offset = 0;
  if (tasktableold(t, luaC_tablestate(t))) {
    lua_assert(change >= 0 || cast(size_t, -change) <= heap->old_bytes);
    heap->old_bytes += change;
  }
  taskresize(L, change);
}

static size_t taskcapacity (const lua_State *L) {
  return L->task_owner->heap.old_bytes >= TASK_MATURE_START
    ? TASK_MATURE_BYTES + TASK_YOUNG_BYTES : TASK_NURSERY_BYTES;
}

static int taskspace (const lua_State *L, size_t bytes) {
  size_t used = L->task_owner->heap.nursery_bytes;
  size_t capacity;
  if (used < TASK_NURSERY_BYTES && bytes <= TASK_NURSERY_BYTES - used)
    return 1;
  capacity = taskcapacity(L);
  return used <= capacity && bytes <= capacity - used;
}

static int nurseryopen (lua_State *L) {
  return L->task_nursery == LUA_NURSERY_OPEN && !gethookmask(L) && gcrunning(G(L));
}

int luaC_tasktableeligible (lua_State *L, size_t bytes) {
  return nurseryopen(L) && taskspace(L, bytes);
}

l_sinline unsigned tasktablebatch (lua_State *L, size_t size, unsigned count) {
  if (!nurseryopen(L)) return 0;
  size_t used = L->task_owner->heap.nursery_bytes;
  size_t capacity = taskcapacity(L);
  size_t limit = used != 0 ? L->task_owner->heap.nursery_limit
                           : L->task_owner->nursery_start;
  size_t room;
  if (used >= capacity || used >= limit) return 0;
  /* The last slot may reach the poll threshold, but must start below
  ** it and fit entirely within capacity. Bound bytes before dividing. */
  if (limit < capacity && size <= capacity - limit)
    capacity = limit + size - 1;
  room = (capacity - used) / size;
  return count > room ? cast_uint(room) : count;
}

/* Limit fragmented private pages independently of the live payload. The
** mature allowance is granted only after a local scan finds survivors. */
int luaC_taskpagefits (lua_State *L, size_t bytes) {
  size_t capacity = taskcapacity(L);
  size_t limit = capacity + capacity / 4;
  return L->task_owner->heap.page_bytes <= limit &&
         bytes <= limit - L->task_owner->heap.page_bytes;
}

static void charge (lua_State *L, size_t bytes) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  if (heap->nursery_bytes == 0) heap->nursery_limit = L->task_owner->nursery_start;
  heap->nursery_bytes += bytes;
  /* A C API allocation has no NEWTABLE instruction to check the budget.
  ** Let the next Lua poll collect after the native roots are restored. */
  if (heap->nursery_bytes >= heap->nursery_limit) {
    L->task_nursery_pending = 1;
    L->poll_remaining = 1;
  }
}

/* The page allocator has already accounted for these private bytes. */
l_sinline void chargepage (lua_State *L, size_t bytes) {
  charge(L, bytes);
  L->task_owner->heap.live_bytes += bytes;
}

/* Reacquire the current page and root at each native entry. A skipped
** constructor must neither insert a root nor consume a slot. */
void luaC_begintablebatch (lua_State *L, LuaTableBatch *batch,
                           LuaRecordShape keys) {
  size_t size;
  LuaAllocPage *page;
  unsigned limit;
  if (L->task_mark_scan || L->task_nursery != LUA_NURSERY_OPEN) return;
  if (batch->retained != keys) {
    uint16_t index;
    if (!L->task_owner->heap.root_count || luaW_iscollector(L)) return;
    index = *rootslot(L, cast(uintptr_t, luaH_recordobject(keys)));
    if (!index || !(L->task_owner->heap.roots[index - 1] & LUA_TASK_ROOT_LAYOUT)) return;
  }
  size = sizeof(Table) + luaH_recordcount(keys) * sizeof(Value);
  page = L->task_owner->pages[luaMP_sizeclass(size)];
  if (!page || !luaMP_haslocal(page)) return;
  lua_assert(luaMP_taskprivate(page) && luaMP_rowowner(page) == L);
  /* Use the contiguous suffix first, as in taketablerun. Never mix a
  ** virgin run and individually marked free-list slots in one batch. */
  unsigned unused = page->capacity - page->virgin;
  limit = tasktablebatch(L, size, unused ? unused : page->capacity - page->used);
  if (limit != 0) {
    batch->retained = keys;
    batch->page = page;
    batch->size = size;
    batch->count = 0;
    batch->limit = limit;
    batch->cursor = unused ? luaMP_slotblock(page, page->virgin) : NULL;
  }
}

void luaC_endtablebatch (lua_State *L, LuaTableBatch *batch) {
  lua_assert(luaMP_taskprivate(batch->page) && batch->count <= batch->limit);
  if (batch->count != 0) {
    size_t bytes = batch->size * batch->count;
    luaM_committasktables(L, batch, bytes);
    chargepage(L, bytes);
  }
  batch->page = NULL;
  batch->cursor = NULL;
}

unsigned luaC_trytasktablerun (lua_State *L, size_t size, unsigned count,
                               LuaTableRun *run) {
  size_t bytes;
  count = tasktablebatch(L, size, count);
  if (count == 0) return 0;
  count = luaM_trytasktablerun(L, size, count, run);
  if (count == 0) return 0;
  bytes = size * count;
  chargepage(L, bytes);
  return count;
}

/* A collector can allocate while the world is stopped. Ordinary page
** refills only need the ownership check during that interval. */
l_sinline int taskallocation (lua_State *L, size_t size, int refill) {
  return L->task_owner != NULL && nurseryopen(L) && taskspace(L, size) &&
         (!refill || !luaW_stopped(&G(L)->world) || !luaW_iscollector(L));
}

GCObject *luaC_trytaskstring (lua_State *L, size_t size, int refill) {
  GCObject *object;
  if (size > LUA_ALLOC_MAX || !taskallocation(L, size, refill)) return NULL;
  object = luaM_trytaskstring(L, size, refill);
  if (object == NULL) return NULL;
  object->tt = LUA_VLNGSTR;
  object->next = NULL;
  luaC_initmark(object, luaC_newmark(G(L)));
  gco2ts(object)->extra = LSTR_TASK | LSTR_TASKPAGE;
  L->task_owner->heap.last_string = gco2ts(object);
  chargepage(L, size);
  return object;
}

/* Tables live in the page bitmap. Userdata also need the linked sweep
** for finalization and publication, even in a table size class. */
GCObject *luaC_trytasktable (lua_State *L, size_t size, int refill) {
  GCObject *object;
  if (!taskallocation(L, size, refill)) return NULL;
  object = luaM_trytasktable(L, size, refill);
  if (object == NULL) return NULL;
  luaC_inittasktable(object);
  chargepage(L, size);
  return object;
}

GCObject *luaC_trytaskuserdata (lua_State *L, size_t size, int refill) {
  GCObject *object;
  if (size > LUA_ALLOC_USERDATA_MAX || !taskallocation(L, size, refill)) return NULL;
  object = luaM_trytaskuserdata(L, size, refill);
  if (object == NULL) return NULL;
  object->tt = LUA_VUSERDATA;
  object->next = NULL;
  luaC_initmark(object, luaC_newmark(G(L)));
  gco2u(object)->task_flags = TASK_UDATA;
  luaC_allocnext(object) = L->task_owner->heap.objects;
  L->task_owner->heap.objects = object;
  chargepage(L, size);
  return object;
}

/* Objects allocated outside private pages require individual retirement. */
int luaC_taskallocate (lua_State *L, GCObject *o, size_t bytes) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  lua_assert(luaMP_page(cast(LuaAllocBlock *, o) - 1) == NULL ||
             !luaMP_taskprivate(luaMP_page(cast(LuaAllocBlock *, o) - 1)));
  if (!nurseryopen(L)) return 0;
  if (!taskspace(L, bytes) || bytes > TASK_UNPAGED_BYTES - heap->unpaged_bytes) {
    luaC_sealtask(L);
    return 0;
  }
  if (o->tt == LUA_VTABLE)
    gco2t(o)->gcstate = NURSERY_TAG | NURSERY_TASK;
  else if (o->tt == LUA_VUSERDATA) gco2u(o)->task_flags = TASK_UDATA;
  else {
    gco2ts(o)->extra = LSTR_TASK;
    L->task_owner->heap.last_string = gco2ts(o);
  }
  luaC_allocnext(o) = L->task_owner->heap.objects;
  L->task_owner->heap.objects = o;
  heap->unpaged_bytes += cast_uint(bytes);
  charge(L, bytes);
  taskresize(L, cast(l_mem, bytes));
  return 1;
}

static LuaAllocPage *detachtaskpages (lua_State *thread) {
  LuaTaskHeap *heap = &thread->task_owner->heap;
  LuaAllocPage *pages = heap->page_list;
  heap->page_list = heap->young_pages = NULL;
  memset(thread->task_owner->pages, 0, sizeof(thread->task_owner->pages));
  heap->page_bytes = 0;
  return pages;
}

/* The allocating task still owns these slots. Initialize the shared mark
** before adoption exposes the page to the shared sweep. */
static void sealtaskstrings (LuaAllocPage *page, lu_byte mark) {
  unsigned word, words = (page->virgin + 63) / 64;
  for (word = 0; word < words; ++word) {
    uint64_t slots = page->trace_slots[word];
    while (slots != 0) {
      unsigned slot = word * 64 + cast_uint(__builtin_ctzll(slots));
      GCObject *object = cast(GCObject *, luaMP_slotblock(page, slot) + 1);
      if (object->tt == LUA_VLNGSTR) {
        TString *string = gco2ts(object);
        setmarked(object, mark);
        __atomic_fetch_and(&string->extra,
                           cast_byte(~(LSTR_TASK | LSTR_TASKPAGE | LSTR_RECYCLE)),
                           __ATOMIC_RELEASE);
      }
      slots &= slots - 1;
    }
  }
}

static void sealtaskpages (lua_State *L, lua_State *thread, lu_byte mark,
                           uint64_t epoch) {
  LuaAllocPage *page = detachtaskpages(thread);
  while (page != NULL) {
    LuaAllocPage *next = page->next;
    page->dirty_next = NULL;
    if (page->pool < LUA_ALLOC_TABLE_POOL) sealtaskstrings(page, mark);
    luaM_adopttaskpage(L, page, epoch, mark);
    page = next;
  }
}

void luaC_pinnursery (lua_State *L, Table *t) {
  luaC_settablestate(t, luaC_tablestate(t) | NURSERY_ROOT);
  L->nursery_pinned = 1;
}

/* Both publication and private disposal end ownership of the cohort.
** The caller accounts for the live bytes and detaches the pages first. */
static void resettaskheap (lua_State *thread) {
  LuaTaskHeap *heap = &thread->task_owner->heap;
  heap->objects = NULL;
  heap->last_string = NULL;
  heap->old_objects = NULL;
  heap->remembered = obj2gco(thread);
  heap->old_bytes = 0;
  heap->finalizing_bytes = 0;
  heap->minor_budget = 0;
  heap->unpaged_bytes = 0;
  clearroots(thread);
  heap->nursery_bytes = 0;
  thread->task_nursery = LUA_NURSERY_SEALED;
}

/* Escape transfers the entire bounded cohort without moving any object.
** The existing root/write barriers cover an edge added by the triggering
** operation. Publish the outgoing roots before making the cohort black. */
static void sealtask (lua_State *L, lua_State *thread) {
  global_State *g = G(L);
  uintptr_t flags = LUA_BLOCK_COLLECTABLE;
  uint64_t epoch;
  GCObject *o, *next, *strings = NULL, *tail = NULL, *finalizers = NULL;
  lu_byte mark;
  unsigned i;
  if (!luaC_hastaskheap(thread)) return;
  LuaTaskHeap *heap = &thread->task_owner->heap;
  luaC_noteyoung(g);
  luaM_privatebytes(L, -cast(l_mem, heap->live_bytes));
  heap->live_bytes = 0;
  /* Arming can rotate the stamp during the transfer. A single stamp makes
  ** the whole cohort black in this trace or visible from its roots in the
  ** next one. A black parent must never hide a child with the old stamp. */
  mark = luaC_newmark(g);
  epoch = g->sweep_plan.epoch;
  if (luaC_sweeping(L)) flags |= luaMP_birth(epoch);
  for (i = 0; i < heap->root_count; i++) {
    GCObject *root = luaC_taskrootat(thread, i);
    /* The outgoing directory is about to disappear. The published cohort
    ** can still refer into this thread's current construction nursery. */
    if (root->tt == LUA_VTABLE && !luaC_tracingglobal(g)) {
      Table *table = gco2t(root);
      if (luaC_nurserytable(thread, table))
        luaC_pinnursery(thread, table);
    }
    luaC_traceobject(L, root);
  }
  for (o = heap->remembered; o != obj2gco(thread); o = next) {
    next = o->next;
    o->next = NULL;
  }
  for (o = heap->objects; o != NULL; o = next) {
    int finalizable = o->tt == LUA_VUSERDATA && tofinalize(o);
    next = luaC_allocnext(o);
    o->next = NULL;
    setmarked(o, mark | (finalizable ? bitmask(FINALIZEDBIT) : 0));
    if (o->tt == LUA_VTABLE) {
      LuaAllocBlock *block = cast(LuaAllocBlock *, o) - 1;
      LuaAllocPage *page = luaMP_page(block);
      luaC_settablestate(gco2t(o), 0);
      __atomic_store_n(&block->block.page, cast(uintptr_t, page) | flags,
                       __ATOMIC_RELEASE);
      luaMP_publishslot(L, page, epoch + 1);
    }
    else if (o->tt == LUA_VUSERDATA) {
      gco2u(o)->gclist = NULL;
      luaC_publishtaskuserdata(L, o);
      if (finalizable) {
        o->next = finalizers;
        finalizers = o;
      }
    }
    else {
      TString *s = gco2ts(o);
      LuaAllocPage *page = luaMP_page(cast(LuaAllocBlock *, o) - 1);
      __atomic_fetch_and(&s->extra, cast_byte(~(LSTR_TASK | LSTR_TASKOLD | LSTR_TASKLIVE)),
                         __ATOMIC_RELEASE);
      /* Private slots enter the page sweep when the page is adopted. */
      if (page == NULL || !luaMP_taskprivate(page)) {
        luaC_allocnext(o) = strings;
        strings = o;
        if (tail == NULL) tail = o;
      }
    }
  }
  while (finalizers != NULL) {
    Udata *userdata = gco2u(finalizers);
    next = finalizers->next;
    __atomic_store_n(&userdata->sharing, LUA_OBJECT_SHARED, __ATOMIC_RELEASE);
    luaC_transferfinalizer(L, finalizers);
    finalizers = next;
  }
  heap->finalizers = NULL;
  thread->task_finalizable = 0;
  if (strings != NULL) luaC_publishobjects(L, strings, tail);
  sealtaskpages(L, thread, mark, epoch);
  resettaskheap(thread);
}

void luaC_sealtask (lua_State *L) {
  sealtask(L, L);
}

/* A large publication can finish one graph just before Lua starts another.
** Poll at the next instruction so the new root and its children can use
** the same nursery. Small escapes still share the normal poll interval. */
void luaC_publishtask (lua_State *L) {
  if (luaC_hastaskheap(L) && L->native_depth == 0 &&
      L->task_owner->heap.nursery_bytes >= LUA_TASK_NURSERY_START)
    L->poll_remaining = 1;
  sealtask(L, L);
}

void luaC_sealtasks (lua_State *L) {
  global_State *g = G(L);
  LuaTaskRoot *task;
  if (!completestate(g)) return;
  lua_assert(luaW_iscollector(L));
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  luaTK_lockroots(g);
  luaTK_eachheap(g, task)
    sealtask(L, task->thread);
  luaTK_unlockroots(g);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
}

void luaC_retireseal (lua_State *L) {
  global_State *g = G(L);
  LuaTaskRoot *task;
  if (__atomic_load_n(&L->task_seal_requested, __ATOMIC_RELAXED) == 0) return;
  task = L->task_owner;
  lua_assert(task != NULL && task->seal_link != NULL);
  if (g->seal_cursor == task) g->seal_cursor = task->seal_next;
  *task->seal_link = task->seal_next;
  if (task->seal_next != NULL) task->seal_next->seal_link = task->seal_link;
  task->seal_next = NULL;
  task->seal_link = NULL;
  /* A detached collector can now retire the record under just its
  ** shard lock. Publish completion of all accesses to the seal links. */
  __atomic_store_n(&L->task_seal_requested, 0, __ATOMIC_RELEASE);
  if (g->seal_pending == NULL)
    luaQ_wake(&g->world.changed, &g->world.waiters);
}

static void __attribute__((cold)) sealowned (lua_State *L, lua_State *thread) {
  LuaWorld *world = &G(L)->world;
  if (__atomic_load_n(&thread->task_seal_requested, __ATOMIC_ACQUIRE) == 0)
    return;
  sealtask(L, thread);
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  luaC_retireseal(thread);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
}

void __attribute__((cold)) luaC_pollseal (lua_State *L) {
  sealowned(L, L);
  if (L->stack_peer != NULL) sealowned(L, L->stack_peer);
}

/* The full collector keeps metadata ownership so colors cannot roll over.
** Active tasks transfer their own cohorts. An idle stack may be borrowed
** under its gate, and a parked owner's cohort is stable under world.mutex.
** A task can open a new cohort after acknowledging. The shared trace
** sees its outgoing roots, as it does for cohorts born during marking. */
void __attribute__((cold)) luaC_preparefull (lua_State *L) {
  global_State *g = G(L);
  LuaWorld *world = &g->world;
  LuaTaskRoot *task;
  lua_assert(luaW_ownsheap(L) && L->world_depth == 0);
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  lua_assert(g->seal_pending == NULL && g->seal_cursor == NULL);
  __atomic_fetch_or(&world->control, LUA_WORLD_SEAL_NURSERIES, __ATOMIC_SEQ_CST);
  luaTK_lockroots(g);
  luaTK_eachheap(g, task) {
    lua_State *thread = task->thread;
    if (thread->task_owner == task) {
      task->seal_next = g->seal_pending;
      task->seal_link = &g->seal_pending;
      if (task->seal_next != NULL) task->seal_next->seal_link = &task->seal_next;
      g->seal_pending = task;
      __atomic_store_n(&thread->task_seal_requested, 1, __ATOMIC_RELEASE);
    }
  }
  luaTK_unlockroots(g);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  luaC_pollseal(L);
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  while (g->seal_pending != NULL) {
    int released = 0;
    g->seal_cursor = g->seal_pending;
    while (g->seal_cursor != NULL) {
      lua_State *idle[8];
      unsigned count = 0, i;
      while ((task = g->seal_cursor) != NULL) {
        lua_State *thread = task->thread;
        int reservation = __atomic_load_n(&thread->root_waiting, __ATOMIC_RELAXED)
          ? 2 : luaX_tryreserve(thread);
        g->seal_cursor = task->seal_next;
        if (reservation == 2) {
          sealtask(L, thread);
          luaC_retireseal(thread);
          break;  /* bound the work under the world mutex */
        }
        if (reservation == 1) {
          idle[count++] = thread;
          if (count == sizeof(idle) / sizeof(idle[0])) break;
        }
      }
      if (count != 0 || task != NULL) {
        luaX_checksync(pthread_mutex_unlock(&world->mutex));
        for (i = 0; i < count; i++) {
          sealowned(L, idle[i]);
          luaX_endreserve(idle[i], 1);
        }
        luaX_checksync(pthread_mutex_lock(&world->mutex));
        released = 1;
      }
    }
    /* A skipped owner may have withdrawn while the mutex was released.
    ** Retry only outstanding requests before sleeping on a stable pass. */
    if (!released && g->seal_pending != NULL) {
      L->native_depth++;
      luaW_deactivate(L);
      luaQ_wait(L, &world->mutex, &world->changed, &world->waiters);
      luaW_resume(L);
      L->native_depth--;
    }
  }
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
}

/* Remember the target until its first local collection. Overwriting a slot
** can leave a floating survivor until the next full pass. Private objects
** can use the header link until publication. The thread sentinel lets a
** non-null link identify even the last entry and deduplicate repeated writes. */
static void remembertarget (lua_State *L, GCObject *value) {
  int old;
  if (value->next != NULL) return;
  if (value->tt == LUA_VTABLE) {
    Table *table = gco2t(value);
    old = tasktableold(table, luaC_tablestate(table));
  }
  else if (value->tt == LUA_VUSERDATA)
    old = (gco2u(value)->task_flags & TASK_UDATA_OLD) != 0;
  else {
    lu_byte flags = __atomic_load_n(&gco2ts(value)->extra, __ATOMIC_RELAXED);
    if (flags & LSTR_TASKPAGE) {
      const LuaAllocBlock *block = cast(const LuaAllocBlock *, value) - 1;
      LuaAllocPage *page = luaMP_page(block);
      old = taskslotold(page, luaMP_slotindex(page, block));
    }
    else old = (flags & LSTR_TASKOLD) != 0;
  }
  if (old) return;
  value->next = L->task_owner->heap.remembered;
  L->task_owner->heap.remembered = value;
}

/* The range can count untouched rows as live without tracing them. Once
** a scope can give a row an outgoing edge, use the normal remembered list. */
void luaC_unbindtaskrow (lua_State *L, LuaAllocPage *page, Table *row) {
  const LuaAllocBlock *block = cast(const LuaAllocBlock *, row) - 1;
  unsigned slot = luaMP_slotindex(page, block);
  uint64_t *word = &luaMP_taskbits(page)->remembered[slot / 64];
  uint64_t bit = UINT64_C(1) << (slot % 64);
  lua_assert(luaMP_taskprivate(page) && luaMP_rowowner(page) == L);
  luaMP_leafmarks(page)[slot / 64] &= ~bit;
  if (*word & bit) {
    *word &= ~bit;
    if (L->task_mark_scan == 0) remembertarget(L, obj2gco(row));
  }
}

l_sinline int tryretaintaskroot (lua_State *L, GCObject *value, uintptr_t flags) {
  uintptr_t root = cast(uintptr_t, value);
  uint16_t *slot = rootslot(L, root);
  lua_assert(!(root & LUA_TASK_ROOT_FLAGS));
  if (L->task_mark_scan != 0) flags |= LUA_TASK_ROOT_LIVE;
  if (*slot != 0) {
    if (flags != 0) L->task_owner->heap.roots[*slot - 1] |= flags;
    return 1;
  }
  if (L->task_owner->heap.root_count < L->task_owner->heap.root_capacity) {
    L->task_owner->heap.roots[L->task_owner->heap.root_count++] = root | flags;
    *slot = cast(uint16_t, L->task_owner->heap.root_count);
    /* Grow or prune at the next instruction, including loops that only
    ** update tables. The barrier itself cannot park or allocate. */
    if (L->task_owner->heap.root_count == rootlimit(L) ||
        L->task_owner->heap.root_count == L->task_owner->heap.root_capacity - 1) {
      L->task_nursery_pending = 1;
      L->poll_remaining = 1;
    }
    luaC_traceobject(L, value);
    return 1;
  }
  return 0;
}

int luaC_trybindtaskmeta (lua_State *L, Udata *userdata, Table *mt, int cached) {
#if LUA_TASK_FINALIZER_HINT
  LuaTaskHeap *heap;
#endif
  global_State *g = G(L);
  GCObject *owner = obj2gco(userdata);
  uint64_t layout, order = 0;
  int hit, registergc;
  if (!luaA_local(L, owner) || !luaC_taskuserdata(owner) ||
      (g->gcstp & GCSTPCLS) ||
      !(luaA_tableowner(mt) & LUA_OBJECT_SHARED))
    return 0;
#if LUA_TASK_FINALIZER_HINT
  heap = &L->task_owner->heap;
#endif
  layout = __atomic_load_n(&mt->sequence, __ATOMIC_ACQUIRE);
  if (layout & 1) return 0;
  /* A retained strong metatable cannot lose __gc without a layout
  ** change. The carrier alone can validate this fact, but following
  ** the hash on a miss requires a storage ticket. */
#if LUA_TASK_FINALIZER_HINT
  hit = mt == heap->finalizing_meta &&
        luaH_equallayout(layout, heap->finalizing_layout);
#else
  hit = 0;
#endif
  registergc = !tofinalize(owner);
  if (!hit) {
    TValue method;
    if (cached || !luaH_readshortstr(g, L, mt, g->tmname[TM_GC], &method))
      return 0;
    registergc = registergc && !ttisnil(&method);
  }
  /* Reserve the order inside the validated interval. Even on a hit
  ** an active nursery scan must record the root as live. */
  if (registergc) order = luaC_orderfinalizer(g);
  if (!luaH_samelayout(mt, layout)) return 0;
  if (!hit || L->task_mark_scan != 0) {
    if (!tryretaintaskroot(L, obj2gco(mt), 0)) return 0;
#if LUA_TASK_FINALIZER_HINT
    if (registergc && __atomic_load_n(&mt->metatable, __ATOMIC_ACQUIRE) == NULL) {
      heap->finalizing_meta = mt;
      heap->finalizing_layout = layout;
    }
#endif
  }
  luaA_storeudatameta(userdata, mt);
  if (registergc) {
    userdata->finalizer_order = order;
    __atomic_fetch_or(&owner->marked, bitmask(FINALIZEDBIT), __ATOMIC_RELAXED);
    L->task_finalizable++;
  }
  return 1;
}

int luaC_bindtaskuserdata (lua_State *L, Udata *userdata, Table *mt,
                           int finalizable) {
  if (mt != NULL && !tryretaintaskroot(L, obj2gco(mt), 0)) {
    luaC_sealtask(L);
    return 0;
  }
  luaA_storeudatameta(userdata, mt);
  if (finalizable && luaC_markfinalizable(L, obj2gco(userdata)))
    L->task_finalizable++;
  return 1;
}

/* Immutable key layouts belong to the cohort's root directory. Only the
** pass that prunes that directory needs to visit each record's layout. */
int luaC_trytasklayout (lua_State *L, GCObject *keys) {
  lua_assert(keys->tt == LUA_VSHRSTR || !luaC_tasktable(gco2t(keys)));
  return tryretaintaskroot(L, keys, LUA_TASK_ROOT_LAYOUT);
}

int luaC_tasklayout (lua_State *L, Table *table, GCObject *keys) {
  if (!luaC_tasktable(table)) return 0;
  if (luaC_trytasklayout(L, keys)) return 1;
  luaC_sealtask(L);
  return 0;
}

int luaC_trytaskedge (lua_State *L, Table *table, uint64_t state,
                     GCObject *value) {
  /* Set the edge flag before visiting a possible self-reference. Visiting
  ** can add another bit to this same nursery header. */
  if (value->tt != LUA_VSHRSTR) luaC_notetaskedges(table, state);
  if (luaC_taskobject(value)) {
    if (l_unlikely(L->task_mark_scan != 0))
      visitnursery(L, value, &L->task_owner->heap.trace.gray,
                   cast(NurseryScan, L->task_mark_scan));
    else if (tasktableold(table, state)) remembertarget(L, value);
  }
  else if (!tryretaintaskroot(L, value, 0)) return 0;
  return 1;
}

/* Rows contain no collectable field values. The root directory retains
** any record layout. An old owner remembers the entire range at once. */
void luaC_linktasktablerun (lua_State *L, Table *parent,
                            const LuaTableRun *run) {
  uint64_t state = luaC_tablestate(parent);
  LuaTaskPageBits *bits = luaMP_taskbits(run->page);
  lua_assert(luaC_tasktablestate(parent, state));
  lua_assert(luaMP_taskprivate(run->page) && luaMP_rowowner(run->page) == L);
  luaC_notetaskedges(parent, state);
  if (l_unlikely(L->task_mark_scan != 0))
    luaMP_setrange(bits->live, NULL, run->first, run->count);
  else if (tasktableold(parent, state))
    luaMP_setrange(bits->remembered, NULL, run->first, run->count);
}

int luaC_taskedge (lua_State *L, GCObject *owner, GCObject *value) {
  Table *table = owner->tt == LUA_VTABLE ? gco2t(owner) : NULL;
  uint64_t state = table != NULL ? luaC_tablestate(table) : 0;
  lua_assert(luaC_hastaskheap(L));
  if (luaC_tasktablestate(table, state)) {
    if (luaC_trytaskedge(L, table, state, value)) return 1;
    luaC_sealtask(L);
  }
  else if (value->tt == LUA_VTHREAD && luaC_taskuserdata(owner)) {
    if (tryretaintaskroot(L, value, 0)) return 1;
    luaC_sealtask(L);
  }
  else if (luaC_taskobject(value)) luaC_sealtask(L);
  return 0;
}

void luaC_taskbacking (lua_State *L, Table *table, size_t bytes) {
  if (luaC_tasktable(table)) {
    LuaAllocPage *page = luaMP_page(cast(LuaAllocBlock *, table) - 1);
    lua_assert(luaC_hastaskheap(L));
    if (!taskspace(L, bytes)) luaC_sealtask(L);
    else {
      if (luaMP_taskprivate(page))
        page->task_backing = 1;
      charge(L, bytes);
    }
  }
}

static void pacenursery (lua_State *L, size_t live) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  global_State *g = G(L);
  size_t dead = heap->live_bytes - live;
  /* Userdata kept for __gc stays young for tracing. It already paid its
  ** allocation charge at the preceding scan. Count it again only as
  ** reclamation, including when a finalizer resurrects it temporarily. */
  lua_assert(heap->old_bytes <= heap->live_bytes);
  lua_assert(heap->finalizing_bytes <= heap->live_bytes - heap->old_bytes);
  size_t young = heap->live_bytes - heap->old_bytes - heap->finalizing_bytes;
  /* The private heap governs its own live bytes. Charge a fraction of local
  ** allocation or reclamation to keep shared weak references and finalizers
  ** progressing even in programs which mostly use private objects. */
  size_t work = young > dead ? young : dead;
  heap->live_bytes = live;
  if (work != 0 && gcrunning(g) && !luaC_tracing(L) && !luaC_sweeping(L))
    luaP_nursery(L, cast(l_mem, work / 16 + 1));
}

/* Task-private headers never enter shared sweep. Return contiguous
** runs from the same page together after disposing of their backing parts. */
l_sinline void freeset (lua_State *L, GCObject *o, int allocation_links) {
  while (o != NULL) {
    LuaAllocBlock *last = cast(LuaAllocBlock *, o) - 1, *first = NULL;
    LuaAllocPage *page = luaMP_page(last);
    int inlineonly = page != NULL &&
      luaMP_taskprivate(page) && !page->task_backing;
    unsigned count = 0;
    l_mem bytes = 0;
    if (page == NULL) {
      GCObject *next = allocation_links ? luaC_allocnext(o) : o->next;
      lua_assert(o->tt == LUA_VUSERDATA || luaC_taskstring(o));
      luaM_freeprivate_(L, o, cast_sizet(luaC_objsize(o)));
      o = next;
      continue;
    }
    for (;;) {
      LuaAllocBlock *block = cast(LuaAllocBlock *, o) - 1;
      GCObject *next = allocation_links ? luaC_allocnext(o) : o->next;
      if (o->tt != LUA_VTABLE)
        __atomic_store_n(&block->block.page, cast(uintptr_t, page),
                          __ATOMIC_RELAXED);
      lua_assert(luaMP_header(block) == cast(uintptr_t, page));
      if (o->tt == LUA_VTABLE) {
        Table *table = gco2t(o);
        lua_assert(luaC_tasktable(table) && luaA_lockowner(&table->access) == NULL);
        bytes += sizeof(*table) + luaH_inlinebytes(table);
        if (!inlineonly) luaH_freeparts(L, table, 1);
      }
      else if (o->tt == LUA_VUSERDATA) {
        Udata *userdata = gco2u(o);
        lua_assert(luaC_taskuserdata(o) && !tofinalize(o));
        bytes += sizeudata(userdata->nuvalue, userdata->len);
      }
      else {
        lua_assert(luaC_taskstring(o));
        bytes += luaS_size(gco2ts(o));
      }
      o = next;
      count++;
      block->block.link.next = first;
      first = block;
      if (o == NULL || luaMP_page(cast(LuaAllocBlock *, o) - 1) != page) break;
    }
    luaM_freeobjectbatch(L, page, first, last, count, bytes, 1);
  }
}

static void discardtaskpages (lua_State *L, LuaAllocPage *page) {
  while (page != NULL) {
    LuaAllocPage *next = page->next;
    if (page->task_backing) {
      unsigned word;
      for (word = 0; word < LUA_PAGE_TRACE_WORDS; word++) {
        uint64_t slots = page->trace_slots[word];
        while (slots != 0) {
          unsigned index = word * 64 + cast_uint(__builtin_ctzll(slots));
          LuaAllocBlock *block = luaMP_slotblock(page, index);
          GCObject *object = cast(GCObject *, block + 1);
          if (object->tt == LUA_VTABLE) luaH_freeparts(L, gco2t(object), 1);
          slots &= slots - 1;
        }
      }
    }
    luaM_discardtaskpage(L, page);
    page = next;
  }
}

void luaC_endtask (lua_State *L) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  StkId slot;
  GCObject *o;
  LuaAllocPage *pages;
  unsigned i;
  lua_assert(L->task_owner != NULL && luaC_hastaskheap(L));
  if (!gcrunning(G(L)) || L->openupval != NULL || L->native_roots != NULL ||
      L->task_finalizable != 0) {
    luaC_sealtask(L);
    return;
  }
  for (slot = L->stack.p; slot < L->top.p; slot++) {
    if (iscollectable(s2v(slot)) && luaC_taskobject(gcvalue(s2v(slot)))) {
      luaC_sealtask(L);
      return;
    }
  }
  for (; slot < L->stack_last.p + EXTRA_STACK; slot++) setnilvalue2s(slot);
  for (i = 0; i < L->task_owner->heap.root_count; i++)
    luaC_traceobject(L, luaC_taskrootat(L, i));
  /* When all linked objects are private userdata the pages already own
  ** their full byte charge. Discard them without rebuilding free lists. */
  o = heap->unpaged_bytes != 0 ? L->task_owner->heap.objects : NULL;
  pages = detachtaskpages(L);
  pacenursery(L, 0);
  resettaskheap(L);
  freeset(L, o, 1);
  discardtaskpages(L, pages);
  luaM_flushdebt(L);
}

l_sinline int marktaskslot (LuaAllocPage *page, unsigned slot,
                            NurseryScan scan) {
  uint64_t bit = UINT64_C(1) << (slot % 64);
  uint64_t *live = &luaMP_taskbits(page)->live[slot / 64];
  if ((scan == NURSERY_TASK_YOUNG && taskslotold(page, slot)) ||
      (*live & bit)) return 0;
  *live |= bit;
  return 1;
}

/* A private userdata has at most one user value. Only thread references
** and shared metatables can be collectable edges while it remains private.
** Keep both roots through the finalizer's last opportunity to read them. */
static void visituserdata (lua_State *L, Udata *userdata, GCObject **gray,
                           NurseryScan scan) {
  if (scan < NURSERY_TASK_FULL) return;
  if (userdata->metatable != NULL)
    visitnursery(L, obj2gco(userdata->metatable), gray, scan);
  if (userdata->nuvalue && ttisthread(&userdata->uv[0].uv))
    visitnursery(L, gcvalue(&userdata->uv[0].uv), gray, scan);
}

l_sinline int marknursery (lua_State *L, GCObject *object, GCObject **gray,
                            NurseryScan scan) {
  if (object->tt == LUA_VTABLE) {
    Table *t = gco2t(object);
    uint64_t state = luaC_tablestate(t);
    if (scan != NURSERY_CONSTRUCTION &&
        (state & LUA_TASK_PAGE_STATE) == LUA_TASK_PAGE_STATE) {
      const LuaAllocBlock *block = cast(const LuaAllocBlock *, t) - 1;
      LuaAllocPage *page = luaMP_page(block);
      if (!luaMP_taskprivate(page)) return 0;
      if (!marktaskslot(page, luaMP_slotindex(page, block), scan)) return 1;
    }
    else {
      if (scan == NURSERY_CONSTRUCTION ? !luaC_nurserytable(L, t)
                                       : !luaC_tasktablestate(t, state))
        return 0;
      if ((state & NURSERY_LIVE) ||
          (scan == NURSERY_TASK_YOUNG && (state & NURSERY_TASKOLD)))
        return 1;
      luaC_settablestate(t, state | NURSERY_LIVE);
    }
    if (scan == NURSERY_CONSTRUCTION || scan == NURSERY_TASK_ROOTS ||
        (state & NURSERY_TASK_EDGES)) {
      t->gclist = *gray;
      *gray = object;
    }
  }
  else if (object->tt == LUA_VUSERDATA) {
    Udata *userdata = gco2u(object);
    lu_byte flags = __atomic_load_n(&userdata->task_flags, __ATOMIC_RELAXED);
    if (scan == NURSERY_CONSTRUCTION || !(flags & TASK_UDATA)) return 0;
    if (scan == NURSERY_TASK_YOUNG && (flags & TASK_UDATA_OLD)) return 1;
    if (!(flags & TASK_UDATA_LIVE)) {
      __atomic_store_n(&userdata->task_flags, flags | TASK_UDATA_LIVE,
                       __ATOMIC_RELAXED);
      visituserdata(L, userdata, gray, scan);
    }
  }
  else {
    TString *s;
    lu_byte flags;
    if (scan == NURSERY_CONSTRUCTION || object->tt != LUA_VLNGSTR) return 0;
    s = gco2ts(object);
    flags = __atomic_load_n(&s->extra, __ATOMIC_RELAXED);
    if (!(flags & LSTR_TASK)) return 0;
    if (flags & LSTR_TASKPAGE) {
      const LuaAllocBlock *block = cast(const LuaAllocBlock *, s) - 1;
      LuaAllocPage *page = luaMP_page(block);
      marktaskslot(page, luaMP_slotindex(page, block), scan);
      return 1;
    }
    if (scan == NURSERY_TASK_YOUNG && (flags & LSTR_TASKOLD)) return 1;
    if (!(flags & LSTR_TASKLIVE))
      __atomic_store_n(&s->extra, flags | LSTR_TASKLIVE, __ATOMIC_RELAXED);
  }
  return 1;
}

l_sinline int nurseryedge (lu_byte tag, NurseryScan scan) {
  if (scan == NURSERY_CONSTRUCTION) return tag == ctb(LUA_VTABLE);
  if (scan == NURSERY_TASK_YOUNG)
    return tag == ctb(LUA_VTABLE) || tag == ctb(LUA_VLNGSTR) ||
           tag == ctb(LUA_VUSERDATA);
  return (tag & BIT_ISCOLLECTABLE) &&
    (scan == NURSERY_TASK_ROOTS || tag != ctb(LUA_VSHRSTR));
}

l_sinline void visitnursery (lua_State *L, GCObject *object, GCObject **gray,
                              NurseryScan scan) {
  if (!marknursery(L, object, gray, scan) && scan >= NURSERY_TASK_FULL) {
    uint16_t index = *rootslot(L, cast(uintptr_t, object));
    lua_assert(index != 0 && index <= L->task_owner->heap.root_count);
    if (index != 0) L->task_owner->heap.roots[index - 1] |= LUA_TASK_ROOT_LIVE;
  }
}

/* In-place insertion may move an unscanned pair behind the cursor. Unlike
** backing replacement, it can preserve progress by visiting just that pair. */
void luaC_taskrelocate (lua_State *L, const Node *base, const Node *slot) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  NurseryScan scan = cast(NurseryScan, L->task_mark_scan);
  lua_assert(scan == NURSERY_TASK_FULL || scan == NURSERY_TASK_ROOTS);
  if (heap->trace.table == NULL || heap->trace.table->node != base) return;
  if (nurseryedge(keytt(slot), scan))
    visitnursery(L, gckey(slot), &heap->trace.gray, scan);
  if (nurseryedge(rawtt(gval(slot)), scan))
    visitnursery(L, gcvalue(gval(slot)), &heap->trace.gray, scan);
}

/* Keep immutable layouts and interned strings until the bounded directory
** needs room or the cohort dies. Removed roots still belong to any shared
** snapshot already in progress. */
static void prunetaskroots (lua_State *L, int prune_cached) {
  unsigned i, count = 0;
  for (i = 0; i < L->task_owner->heap.root_count; i++) {
    uintptr_t root = L->task_owner->heap.roots[i];
    if ((root & LUA_TASK_ROOT_LIVE) || (!prune_cached &&
          ((root & LUA_TASK_ROOT_LAYOUT) || luaC_taskrootat(L, i)->tt == LUA_VSHRSTR)))
      L->task_owner->heap.roots[count++] = root & ~LUA_TASK_ROOT_LIVE;
    else luaC_traceobject(L, luaC_taskrootat(L, i));
  }
  if (count != L->task_owner->heap.root_count) {
#if LUA_TASK_FINALIZER_HINT
    L->task_owner->heap.finalizing_meta = NULL;
#endif
    L->task_owner->heap.root_count = count;
    indexroots(L);
  }
}

static void markstack (lua_State *L, GCObject **gray, NurseryScan scan) {
  StkId slot;
  for (slot = L->stack.p; slot < L->top.p; slot++)
    if (nurseryedge(rawtt(s2v(slot)), scan))
      marknursery(L, gcvalue(s2v(slot)), gray, scan);
}

static void seednursery (lua_State *L, LuaNurseryTrace *trace, NurseryScan scan) {
  if (scan != NURSERY_CONSTRUCTION) {
    GCObject *o = L->task_owner->heap.remembered;
    while (o != obj2gco(L)) {
      GCObject *next = o->next;
      o->next = NULL;
      if (scan == NURSERY_TASK_YOUNG) marknursery(L, o, &trace->gray, scan);
      o = next;
    }
    L->task_owner->heap.remembered = obj2gco(L);
  }
  markstack(L, &trace->gray, scan);
}

/* Only rows still attached to their page are leaves. Individual mutations
** clear their bit, forcing a normal visit even if the parent keeps its run. */
static int marktaskrows (lua_State *L, GCObject *anchor, unsigned offset,
                          unsigned count, GCObject **gray, NurseryScan scan) {
  const LuaAllocBlock *block = cast(const LuaAllocBlock *, anchor) - 1;
  LuaAllocPage *page = luaMP_page(block);
  LuaTaskPageBits *bits;
  uint64_t *leaves;
  unsigned slot;
  if (page == NULL || !luaMP_taskprivate(page) ||
      (leaves = luaMP_leafmarks(page)) == NULL) return 0;
  lua_assert(luaMP_rowowner(page) == L);
  slot = luaMP_slotindex(page, block);
  if (offset + count > page->capacity - slot) return 0;
  bits = luaMP_taskbits(page);
  slot += offset;
  while (count != 0) {
    unsigned word = slot / 64, shift = slot % 64;
    unsigned width = 64 - shift;
    uint64_t range, fallback;
    if (width > count) width = count;
    range = (UINT64_MAX >> (64 - width)) << shift;
    if (scan == NURSERY_TASK_YOUNG) range &= bits->young[word];
    bits->live[word] |= range & leaves[word];
    fallback = range & ~leaves[word];
    while (fallback != 0) {
      unsigned index = 64 * word + cast_uint(__builtin_ctzll(fallback));
      GCObject *row = cast(GCObject *, luaMP_slotblock(page, index) + 1);
      visitnursery(L, row, gray, scan);
      fallback &= fallback - 1;
    }
    slot += width;
    count -= width;
  }
  return 1;
}

l_sinline void visitarraypart (lua_State *L, const Value *array, unsigned first,
                                unsigned end, GCObject **gray, NurseryScan scan) {
  unsigned i;
  for (i = first; i < end; i++)
    if (nurseryedge(*arraytag(array, i), scan))
      visitnursery(L, arrayval(array, i)->gc, gray, scan);
}

/* A bounded trace may resume partway through a card. Visit only the
** intersection with its current budget and keep detached rows visible. */
static void visitarray (lua_State *L, Table *table, unsigned first,
                         unsigned end, GCObject **gray, NurseryScan scan) {
  Value *array = luaH_array(table);
  if (scan == NURSERY_CONSTRUCTION || table->asize < LUA_ARRAY_CARD_MIN) {
    visitarraypart(L, array, first, end, gray, scan);
    return;
  }
  const uint64_t *cards = luaH_arraycards(table);
  while (first < end) {
    unsigned card = first / LUA_ARRAY_CARD_SLOTS;
    unsigned begin = card * LUA_ARRAY_CARD_SLOTS;
    unsigned stop = begin + LUA_ARRAY_CARD_SLOTS;
    uint64_t stamp = __atomic_load_n(&cards[card], __ATOMIC_RELAXED);
    if (stop > end) stop = end;
    if (luaH_cardhasrun(stamp)) {
      unsigned anchor = begin + luaH_cardrunstart(stamp);
      unsigned limit = anchor + luaH_cardruncount(stamp);
      unsigned start = anchor > first ? anchor : first;
      unsigned finish = limit < stop ? limit : stop;
      if (start < finish && limit <= table->asize &&
          *arraytag(array, anchor) == ctb(LUA_VTABLE) &&
          marktaskrows(L, arrayval(array, anchor)->gc, start - anchor,
                       finish - start, gray, scan)) {
        visitarraypart(L, array, first, start, gray, scan);
        visitarraypart(L, array, finish, stop, gray, scan);
        first = stop;
        continue;
      }
    }
    if (stamp != LUA_ARRAY_CARD_SCALAR)
      visitarraypart(L, array, first, stop, gray, scan);
    first = stop;
  }
}

/* Charge slots as well as tables. A single large array or hash image must
** be resumable even when the rest of the gray queue is empty. */
static int drainnursery (lua_State *L, LuaNurseryTrace *trace, NurseryScan scan,
                         size_t budget) {
  GCObject *gray = trace->gray;
  Table *t = trace->table;
  size_t offset = trace->offset;
  while (budget != 0 && (gray != NULL || t != NULL)) {
    size_t start, stop, end;
    if (t == NULL) {
      t = gco2t(gray);
      gray = t->gclist;
      offset = 0;
      budget--;
    }
    start = offset;
    if (start == 0) {
      LuaRecordShape keys = luaH_recordshape(t->node);
      if (t->metatable != NULL)
        visitnursery(L, obj2gco(t->metatable), &gray, scan);
      if (keys != 0) {
        Value *values = luaH_inlinerecordvalues(t);
        uintptr_t tags = luaH_recordtags(t->arraydata);
        unsigned i;
        if (scan == NURSERY_CONSTRUCTION || scan == NURSERY_TASK_ROOTS)
          visitnursery(L, luaH_recordobject(keys), &gray, scan);
        for (i = 0; i < luaH_recordcount(keys); i++) {
          lu_byte tag = luaH_recordtag(tags, i);
          if (tag == LUA_RECORD_WIDE) {
            TValue value = {0};
            if (nurseryedge(luaH_ownedrecordvalue(t, t->arraydata, i,
                                                  tag, &value), scan))
              visitnursery(L, gcvalue(&value), &gray, scan);
          }
          else if (nurseryedge(tag, scan))
            visitnursery(L, values[i].gc, &gray, scan);
        }
        budget -= budget < luaH_recordcount(keys) ? budget : luaH_recordcount(keys);
        t = NULL;
        continue;
      }
    }
    end = cast(size_t, t->asize) + luaH_nodesize(t->node);
    stop = budget < end - start ? start + budget : end;
    budget -= stop - start;
    if (start < t->asize && start < stop) {
      unsigned past = stop < t->asize ? cast_uint(stop) : t->asize;
      visitarray(L, t, cast_uint(start), past, &gray, scan);
      start = past;
    }
    for (; start < stop; start++) {
      Node *node = gnode(t, start - t->asize);
      if (isempty(gval(node))) continue;
      if (nurseryedge(keytt(node), scan))
        visitnursery(L, gckey(node), &gray, scan);
      if (nurseryedge(rawtt(gval(node)), scan))
        visitnursery(L, gcvalue(gval(node)), &gray, scan);
    }
    offset = stop;
    if (stop == end) t = NULL;
  }
  *trace = (LuaNurseryTrace){gray, t, offset};
  return t == NULL && gray == NULL;
}

static void tracenursery (lua_State *L, GCObject *gray, NurseryScan scan) {
  LuaNurseryTrace trace = {gray, NULL, 0};
  seednursery(L, &trace, scan);
  while (!drainnursery(L, &trace, scan, MAX_SIZET)) {}
}

/* Sweep whole words and leave mature survivors' headers untouched. Remove
** dead slots from the directory before a backing-buffer free can release
** admission. The outstanding slots pin their allocation page. */
static size_t sweeptaskpages (lua_State *L, NurseryScan scan, GCObject **dead) {
  int young = scan == NURSERY_TASK_YOUNG;
  LuaAllocPage *page = young ? L->task_owner->heap.young_pages : L->task_owner->heap.page_list;
  size_t reclaimed = 0;
  L->task_owner->heap.young_pages = NULL;
  while (page != NULL) {
    LuaAllocPage *next = young ? page->dirty_next : page->next;
    LuaTaskPageBits *bits = luaMP_taskbits(page);
    uint64_t *leafmarks = luaMP_leafmarks(page);
    uint64_t retired[LUA_PAGE_TRACE_WORDS], remaining = 0;
    unsigned word, words = (page->virgin + 63) / 64;
    unsigned count = 0;
    size_t bytes = 0;
    LuaAllocBlock *first = NULL, *last = NULL;
    if (page->pool >= LUA_ALLOC_USERDATA_POOL) {
      page = next;
      continue;
    }
    page->task_dirty = 0;
    for (word = 0; word < words; word++) {
      uint64_t live = bits->live[word] | (young ? bits->remembered[word] : 0);
      uint64_t youngslots = bits->young[word];
      uint64_t slots = (young ? youngslots : page->trace_slots[word]) & ~live;
      bits->young[word] = bits->live[word] = 0;
      bits->remembered[word] = 0;
      page->trace_slots[word] &= ~slots;
      remaining |= page->trace_slots[word];
      retired[word] = slots;
      if (slots != 0 && leafmarks != NULL) leafmarks[word] &= ~slots;
    }
    /* Small userdata share these size classes. Their liveness is
    ** resolved separately by the linked-object sweep. */
    if (remaining == 0 && !page->task_backing && !page->task_listed &&
        page->used != 0) {
      reclaimed += luaM_resetemptypage(L, page);
      page = next;
      continue;
    }
    for (word = 0; word < words; ++word) {
      uint64_t slots = retired[word];
      while (slots != 0) {
        unsigned bit = cast_uint(__builtin_ctzll(slots));
        LuaAllocBlock *block = luaMP_slotblock(page, word * 64 + bit);
        GCObject *object = cast(GCObject *, block + 1);
        slots &= slots - 1;
        /* A backing-buffer free can permit publication of this page. */
        __atomic_store_n(&block->block.page, cast(uintptr_t, page),
                          __ATOMIC_RELAXED);
        if (object->tt == LUA_VTABLE && page->task_backing) {
          Table *table = gco2t(object);
          reclaimed += luaH_size(table, table);
          object->next = *dead;
          *dead = object;
        }
        else {
          if (object->tt == LUA_VTABLE)
            bytes += sizeof(Table) + luaH_inlinebytes(gco2t(object));
          else {
            TString *string = gco2ts(object);
            lua_assert(object->tt == LUA_VLNGSTR && (string->extra & LSTR_TASKPAGE));
            bytes += string->shrlen == LSTRREG ? sizestrreg(string->u.lnglen)
                                             : luaS_size(string);
          }
          if (last == NULL) last = block;
          block->block.link.next = first;
          first = block;
          count++;
        }
      }
    }
    if (count != 0) {
      luaM_freeobjectbatch(L, page, first, last, count, cast(l_mem, bytes), 1);
      reclaimed += bytes;
    }
    page = next;
  }
  return reclaimed;
}

/* Detached construction tables can return to the same allocation page
** together. Flush before freeing separate backing: that may release
** admission and allow a shared collection. */
static __attribute__((noinline)) void freeconstruction (lua_State *L,
                                                        GCObject *dead) {
  LuaAllocBlock *first = NULL, *last = NULL;
  LuaAllocPage *page = NULL;
  unsigned count = 0;
  l_mem bytes = 0;
  while (dead != NULL) {
    Table *t = gco2t(dead);
    LuaAllocBlock *block = cast(LuaAllocBlock *, dead) - 1;
    LuaAllocPage *owner = luaMP_page(block);
    size_t size = sizeof(*t) + luaH_inlinebytes(t);
    dead = dead->next;
    if (owner != NULL && luaH_pooledsize(t) != size) owner = NULL;
    if (owner != page) {
      if (count) luaM_freeobjectbatch(L, page, first, last, count, bytes, 0);
      first = NULL;
      last = block;
      page = owner;
      count = 0;
      bytes = 0;
    }
    if (page == NULL) luaH_free(L, t);
    else {
      lua_assert(luaMP_header(block) == cast(uintptr_t, page));
      block->block.link.next = first;
      first = block;
      count++;
      bytes += size;
    }
  }
  if (count) luaM_freeobjectbatch(L, page, first, last, count, bytes, 0);
}

static size_t sweepnursery (lua_State *L, GCObject **link, NurseryScan scan) {
  int task = scan != NURSERY_CONSTRUCTION;
  GCObject *end = scan == NURSERY_TASK_YOUNG
    ? L->task_owner->heap.old_objects : NULL;
  GCObject *dead = NULL, *o, *finalizing = NULL;
  GCObject **finalizers = &L->task_owner->heap.finalizers;
  GCObject **finalizing_tail = &finalizing;
  size_t live = 0, reclaimed = task ? sweeptaskpages(L, scan, &dead) : 0;
  size_t finalizing_bytes = 0;
  StkId slot;
  while ((o = *link) != end) {
    if (o->tt == LUA_VTABLE) {
      Table *t = gco2t(o);
      if (task || luaC_nurserytable(L, t)) {
        uint64_t state = luaC_tablestate(t);
        lua_assert(!task || luaC_tasktablestate(t, state));
        if (!(state & NURSERY_LIVE)) goto detach;
        state &= ~cast(uint64_t, NURSERY_LIVE);
        if (task) state |= NURSERY_TASKOLD;
        luaC_settablestate(t, state);
      }
    }
    else if (task && o->tt == LUA_VUSERDATA) {
      Udata *userdata = gco2u(o);
      lu_byte flags = __atomic_load_n(&userdata->task_flags, __ATOMIC_RELAXED);
      if (!(flags & TASK_UDATA_LIVE)) {
        GCObject *gray = NULL;
        if (!tofinalize(o)) goto detach;
        *finalizers = o;
        finalizers = &userdata->gclist;
        visituserdata(L, userdata, &gray, scan);
        lua_assert(gray == NULL);
        /* Finalizer retention lasts until the next nursery scan. Treat it
        ** as young so dead objects cannot accumulate among old survivors. */
        finalizing_bytes += sizeudata(userdata->nuvalue, userdata->len);
        *link = luaC_allocnext(o);
        *finalizing_tail = o;
        finalizing_tail = luaC_alloclink(o);
        __atomic_store_n(&userdata->task_flags, TASK_UDATA, __ATOMIC_RELAXED);
        continue;
      }
      __atomic_store_n(&userdata->task_flags,
                       (flags & ~TASK_UDATA_LIVE) | TASK_UDATA_OLD,
                       __ATOMIC_RELAXED);
    }
    else if (task) {
      TString *s = gco2ts(o);
      lu_byte flags = __atomic_load_n(&s->extra, __ATOMIC_RELAXED);
      lua_assert(flags & LSTR_TASK);
      if (!(flags & LSTR_TASKLIVE)) goto detach;
      __atomic_store_n(&s->extra, (flags & ~LSTR_TASKLIVE) |
                                  LSTR_TASKOLD, __ATOMIC_RELAXED);
    }
    link = luaC_alloclink(o);
    continue;
  detach:
    *link = luaC_allocnext(o);
    if (task) {
      size_t bytes;
      if (o->tt == LUA_VTABLE) {
        Table *table = gco2t(o);
        bytes = sizeof(*table) + luaH_inlinebytes(table);
        reclaimed += luaH_size(table, table);
      }
      else if (o->tt == LUA_VUSERDATA) {
        Udata *userdata = gco2u(o);
        bytes = sizeudata(userdata->nuvalue, userdata->len);
        reclaimed += bytes;
      }
      else {
        bytes = luaS_size(gco2ts(o));
        reclaimed += bytes;
      }
      {
        LuaAllocPage *page = luaMP_page(cast(LuaAllocBlock *, o) - 1);
        if (page == NULL ||
            !luaMP_taskprivate(page)) {
          lua_assert(bytes <= L->task_owner->heap.unpaged_bytes);
          L->task_owner->heap.unpaged_bytes -= cast_uint(bytes);
        }
      }
    }
    else {
      LuaAllocBlock *block = cast(LuaAllocBlock *, o) - 1;
      /* Detach from the sweep directory before a backing free can wait. */
      __atomic_store_n(&block->block.page, cast(uintptr_t, luaMP_page(block)),
                       __ATOMIC_RELAXED);
      L->nursery_tables--;
    }
    o->next = dead;
    dead = o;
  }
  if (task) {
    L->task_owner->heap.last_string = NULL;
    *finalizers = NULL;
    lua_assert(reclaimed <= L->task_owner->heap.live_bytes);
    live = L->task_owner->heap.live_bytes - reclaimed;
    if (scan >= NURSERY_TASK_FULL)
      prunetaskroots(L, scan == NURSERY_TASK_ROOTS || live == 0);
    pacenursery(L, live);
    L->task_owner->heap.old_objects = L->task_owner->heap.objects;
    L->task_owner->heap.old_bytes = live - finalizing_bytes;
    lua_assert(finalizing_bytes <= TASK_MATURE_BYTES + TASK_YOUNG_BYTES);
    L->task_owner->heap.finalizing_bytes = cast_uint(finalizing_bytes);
    if (finalizing != NULL) {
      *finalizing_tail = L->task_owner->heap.objects;
      L->task_owner->heap.objects = finalizing;
    }
  }
  if (dead == NULL && reclaimed == 0) return live;
  /* A later safepoint can widen top. Discard stale registers before freeing
  ** any of their referents, including frees that release admission. */
  for (slot = L->top.p; slot < L->stack_last.p + EXTRA_STACK; slot++)
    setnilvalue2s(slot);
  if (task) {
    freeset(L, dead, 0);
    luaM_trimtaskpages(L);
  }
  else freeconstruction(L, dead);
  luaM_flushdebt(L);
  return live;
}

static int cansteptask (lua_State *L) {
  global_State *g = G(L);
  return gcrunning(g) && L->native_roots == NULL && L->native_depth == 0 &&
    L->stack_peer == NULL && !L->reclaiming &&
    g->gcparams[LUA_GCPSTEPSIZE] && g->gcparams[LUA_GCPSTEPMUL];
}

void luaC_finishtasknursery (lua_State *L, void *argument) {
  size_t live;
  UNUSED(argument);
  if (!cansteptask(L) || L->task_mark_scan != 0) return;
  /* The completed coroutine has only its return values on the stack.
  ** Visit them before finalizing the unreachable remainder of its cohort. */
  tracenursery(L, NULL, NURSERY_TASK_FULL);
  live = sweepnursery(L, &L->task_owner->heap.objects, NURSERY_TASK_FULL);
  if (luaC_hastaskheap(L)) L->task_owner->heap.nursery_bytes = live;
  luaC_runtaskfinalizers(L);
}

void luaC_taskstep (lua_State *L) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  size_t live, young_bytes;
  NurseryScan scan;
  L->task_nursery_pending = 0;
  if (!cansteptask(L)) {
    heap->nursery_limit = taskcapacity(L) + 1;
    /* A Lua callback can hit the poll while its opaque C caller is live.
    ** Keep the request for an enclosing Lua frame that can trace the heap. */
    L->task_nursery_pending = L->task_mark_scan != 0 || L->native_depth != 0;
    return;
  }
  if (heap->old_bytes < LUA_TASK_NURSERY_START / 2 &&
      heap->root_count >= rootlimit(L) &&
      heap->nursery_bytes < heap->nursery_limit &&
      growroots(L)) return;
  /* If insertions consumed the reserve, extend it without restarting the
  ** current trace or discarding the live bits discovered so far. */
  if (L->task_mark_scan != 0 && heap->root_count >= heap->root_capacity - 1)
    growroots(L);
  if (!luaC_hastaskheap(L)) return;
#if defined(LUAI_ASSERT)
  {
    UpVal *uv;
    /* Open private bindings still live in the scanned part of the stack.
    ** Materializing a binding uses the ordinary heap write barrier. */
    for (uv = L->openupval; uv != NULL; uv = uv->open.next)
      lua_assert(!luaF_localupval(L, uv) || uplevel(uv) < L->top.p);
  }
#endif
  /* Charge each young interval to a budget fixed by the last full scan. */
  lua_assert(heap->nursery_bytes >= heap->old_bytes);
  young_bytes = heap->nursery_bytes - heap->old_bytes;
  if (L->task_mark_scan != 0) scan = cast(NurseryScan, L->task_mark_scan);
  else if (heap->root_count >= rootlimit(L)) scan = NURSERY_TASK_ROOTS;
  else if (heap->old_bytes >= LUA_TASK_NURSERY_START / 2 &&
           heap->nursery_bytes < taskcapacity(L) - TASK_YOUNG_BYTES &&
           young_bytes < heap->minor_budget)
    scan = NURSERY_TASK_YOUNG;
  else scan = NURSERY_TASK_FULL;
  if (L->task_mark_scan != 0 ||
      (scan >= NURSERY_TASK_FULL && heap->old_bytes >= TASK_MATURE_START)) {
    size_t limit = taskcapacity(L) - TASK_YOUNG_BYTES;
    if (heap->nursery_bytes >= limit) {
      /* Keep the same space bound if application allocation outruns a mark. */
      luaC_sealtask(L);
      return;
    }
    if (L->task_mark_scan == 0) {
      L->task_mark_scan = cast_byte(scan);
      heap->nursery_limit = limit;
      seednursery(L, &heap->trace, scan);
    }
    if (drainnursery(L, &heap->trace, scan, TASK_MARK_BUDGET)) {
      /* Values can move from a heap edge to a register during the trace.
      ** The insertion barrier covers table writes and this closes the stack. */
      markstack(L, &heap->trace.gray, scan);
      if (heap->trace.gray == NULL) {
        L->task_mark_scan = 0;
        heap->trace = (LuaNurseryTrace){0};
      }
    }
    if (L->task_mark_scan != 0) {
      L->task_nursery_pending = 1;
      return;
    }
  }
  else tracenursery(L, NULL, scan);
  live = sweepnursery(L, &L->task_owner->heap.objects, scan);
  if (luaC_hastaskheap(L)) {
    /* When the survivors fit in half a young interval, or the full
    ** trace reclaimed at least half the heap and the survivors fit in
    ** one interval, retracing them is cheap. Spend that interval once
    ** instead of promoting short-lived batches at each smaller step.
    ** The strict young_bytes < minor_budget test makes the next byte
    ** threshold a full trace. Root pressure can still interrupt early. */
    int retrace = scan == NURSERY_TASK_FULL && live < TASK_YOUNG_BYTES &&
                  (live <= TASK_YOUNG_BYTES / 2 || live <= heap->nursery_bytes / 2);
    if (scan == NURSERY_TASK_YOUNG)
      heap->minor_budget -= cast_uint(young_bytes);
    else if (retrace) heap->minor_budget = TASK_YOUNG_BYTES;
    else
      heap->minor_budget = cast_uint(live > TASK_NURSERY_BYTES
        ? live : TASK_NURSERY_BYTES);
    lua_assert(heap->live_bytes == live);
    heap->nursery_bytes = live;
    if (live >= TASK_MATURE_START) {
      if (live >= TASK_MATURE_BYTES) luaC_sealtask(L);
      else {
        heap->nursery_limit = live + TASK_YOUNG_BYTES;
        if (heap->nursery_limit > TASK_MATURE_BYTES)
          heap->nursery_limit = TASK_MATURE_BYTES;
      }
    }
    else if (retrace) {
      /* Only promoted survivors justify growing the allocation interval.
      ** The live base still includes all userdata retained for __gc. */
      unsigned interval = L->task_owner->nursery_start;
      if (live > interval) interval = LUA_TASK_NURSERY_START;
      if (heap->old_bytes > LUA_TASK_NURSERY_START / 4)
        interval = TASK_YOUNG_BYTES;
      /* Sparse survivors can pin several size classes after trimming.
      ** Halve the interval only if it still allows new allocations
      ** of at least four times the surviving bytes. */
      else if (L->task_owner->nursery_start == LUA_TASK_NURSERY_START &&
               live <= LUA_TASK_NURSERY_START / 8 &&
               heap->page_bytes > LUA_TASK_NURSERY_START)
        interval = LUA_TASK_NURSERY_START / 2;
      heap->nursery_limit = live + interval;
    }
    else {
      heap->nursery_limit = LUA_TASK_NURSERY_START +
        (live < LUA_TASK_NURSERY_START / 2 ? live * 2 : live);
      if (heap->nursery_limit > TASK_NURSERY_BYTES - LUA_TASK_NURSERY_START)
        heap->nursery_limit = TASK_NURSERY_BYTES - LUA_TASK_NURSERY_START;
    }
    if (luaC_hastaskheap(L) && L->task_owner->heap.root_count >= rootlimit(L)) growroots(L);
  }
  luaC_runtaskfinalizers(L);
}

/* The admitted stack owns these nursery links. Quiescence detaches them
** before the shared collector can reuse a table's allocation prefix. */
void luaC_collectnursery (lua_State *L) {
  enum { NURSERY_SCAN_LIMIT = 16384 };
  global_State *g = G(L);
  GCObject *gray = NULL, *o, *roots = NULL;
  size_t remaining, slots, unpinned = 0;
  unsigned i, root_count;
  /* Only the protected return can discard a mixed construction list. */
  if (L->host_userdata || L->nursery_tables < LUA_NURSERY_MIN_TABLES ||
      L->openupval != NULL || L->native_roots != NULL ||
      L->native_depth != 0 || L->stack_peer != NULL || L->reclaiming ||
      luaC_hasfinalizers(g) || luaW_stopped(&g->world) ||
      g->gcparams[LUA_GCPSTEPSIZE] == 0 || g->gcparams[LUA_GCPSTEPMUL] == 0 ||
      __atomic_load_n(&g->pacer.nursery_scans, __ATOMIC_RELAXED) >=
        LUA_NURSERY_SCANS_PER_CYCLE)
    return;
  /* A host can retain incoming references across calls. Let a due minor
  ** trace the pinned graph and sweep the rest by page instead of repaying
  ** the trigger with repeated table-only scans. */
  if (L->host_cache && L->nursery_pinned && luaC_kind(g) == KGC_GENMINOR)
    return;
  /* Bound both directory walks, the stack cleanup, and every possible edge
  ** visit before changing any local mark state. Large cohorts use shared GC. */
  root_count = luaC_taskrootcount(L);
  slots = cast_sizet(L->stack_last.p - L->stack.p) + EXTRA_STACK + root_count;
  if (slots >= NURSERY_SCAN_LIMIT) return;
  remaining = NURSERY_SCAN_LIMIT - slots;
  for (o = L->new_tables; o != NULL; o = luaC_allocnext(o)) {
    if (--remaining == 0) return;
    if (o->tt == LUA_VTABLE && luaC_nurserytable(L, gco2t(o))) {
      Table *t = gco2t(o);
      LuaRecordShape keys = luaH_recordshape(t->node);
      unsigned nodes;
      /* Compact integer hashes can partition before publication. Their
      ** leaves and blocks are outside the flat scan budget. Leave this
      ** cohort to shared GC before marking any construction roots. */
      if (luaH_hashdir(t->node) != NULL) return;
      nodes = luaH_nodesize(t->node);
      if (keys != 0) nodes += luaH_recordcount(keys) + 1;
      if (t->asize >= remaining || nodes >= remaining - t->asize) return;
      remaining -= t->asize + nodes;
      if (!(luaC_tablestate(t) & NURSERY_ROOT)) unpinned++;
      else if (roots == NULL) roots = o;
    }
  }
  if (unpinned < LUA_NURSERY_MIN_TABLES) return;
  /* Even if private churn repays its own debt, automatic shared tracing
  ** must still discover dead public objects, weak edges and finalizers. */
  if (__atomic_fetch_add(&g->pacer.nursery_scans, 1, __ATOMIC_RELAXED) >=
        LUA_NURSERY_SCANS_PER_CYCLE)
    return;
  /* This stack still owns the directory. Only the suffix starting at
  ** the first pinned table can contain construction roots. */
  for (o = roots; o != NULL; o = luaC_allocnext(o))
    if (o->tt == LUA_VTABLE && luaC_nurserytable(L, gco2t(o)) &&
        (luaC_tablestate(gco2t(o)) & NURSERY_ROOT))
      marknursery(L, o, &gray, NURSERY_CONSTRUCTION);
  /* A task can reopen its private cohort while construction tables from
  ** before the handoff remain unpublished. Its outgoing edges are roots
  ** even when no stack slot points directly into that older cohort. */
  for (i = 0; i < root_count; i++)
    marknursery(L, luaC_taskrootat(L, i), &gray, NURSERY_CONSTRUCTION);
  tracenursery(L, gray, NURSERY_CONSTRUCTION);
  sweepnursery(L, &L->new_tables, NURSERY_CONSTRUCTION);
}
