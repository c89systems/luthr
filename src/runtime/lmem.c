/*
** $Id: lmem.c $
** Interface to Memory Manager
** See Copyright Notice in lua.h
*/

#define lmem_c
#define LUA_CORE
#define _GNU_SOURCE

#include "lprefix.h"


#include <stddef.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "lua.h"

#include "lapi.h"
#include "ldebug.h"
#include "ldo.h"
#include "lgc.h"
#include "lmem.h"
#include "lmemlocal.h"
#include "lobject.h"
#include "lstate.h"
#include "ltable.h"
#include "ltask.h"



/*
** About the realloc function:
** void *frealloc (void *ud, void *ptr, size_t osize, size_t nsize);
** ('osize' is the old size, 'nsize' is the new size)
**
** - frealloc(ud, p, x, 0) frees the block 'p' and returns NULL.
** Particularly, frealloc(ud, NULL, 0, 0) does nothing,
** which is equivalent to free(NULL) in ISO C.
**
** - frealloc(ud, NULL, x, s) creates a new block of size 's'
** (no matter 'x'). Returns NULL if it cannot create the new block.
**
** - otherwise, frealloc(ud, b, x, y) reallocates the block 'b' from
** size 'x' to size 'y'. Returns NULL if it cannot reallocate the
** block to the new size.
*/


static __attribute__((noinline)) void recordassist (lua_State *L, l_mem change) {
  LuaWorld *world = &G(L)->world;
  uint64_t epoch;
  lu_mem bytes;
  epoch = __atomic_load_n(&world->work_epoch, __ATOMIC_ACQUIRE);
  if (L->assist_epoch != epoch) {
    L->assist_epoch = epoch;
    L->assist_debt = 0;
    L->trace_debt = 0;
  }
  bytes = cast(lu_mem, 0) - cast(lu_mem, change);
  L->assist_debt = bytes > cast(lu_mem, MAX_LMEM) - L->assist_debt
    ? cast(lu_mem, MAX_LMEM) : L->assist_debt + bytes;
  if (luaC_tracing(L) || luaC_sweeping(L)) {
    lu_mem work = cast(lu_mem, applygcparam(G(L), STEPMUL, cast(l_mem, bytes)));
    L->trace_debt = work > cast(lu_mem, MAX_LMEM) - L->trace_debt
      ? cast(lu_mem, MAX_LMEM) : L->trace_debt + work;
  }
}

l_sinline void accountassist (lua_State *L, l_mem change) {
  if (change >= 0 || L->reclaiming || !completestate(G(L)) ||
      (!luaC_hasreclaimers(L) && !luaC_tracing(L) && !luaC_sweeping(L)))
    return;
  recordassist(L, change);
}

static LuaAllocationDebt takewithdrawn (lua_State *L) {
  LuaAllocationDebt withdrawn;
  withdrawn.pending = __atomic_load_n(&L->withdrawn_debt, __ATOMIC_ACQUIRE);
  if (withdrawn.pending != 0)
    withdrawn.pending = __atomic_exchange_n(&L->withdrawn_debt, 0, __ATOMIC_ACQ_REL);
  return withdrawn;
}

/* Local batches bound both total allocation and pacing debt. Publish the
** disjoint charges so a purely shared batch changes one global counter.
** Promotion has zero total and transfers the charge out of private storage. */
l_sinline void publishcharges (global_State *g, l_mem total, l_mem shared) {
  if (l_likely(shared != 0))
    __atomic_fetch_sub(&g->GCused, shared, __ATOMIC_RELAXED);
  if (l_unlikely(total != shared))
    __atomic_fetch_sub(&g->GCprivate, total - shared, __ATOMIC_RELAXED);
}

void luaM_publishwithdrawn (lua_State *L) {
  LuaAllocationDebt withdrawn = takewithdrawn(L);
  publishcharges(G(L), withdrawn.batch.total, withdrawn.batch.shared);
}

void luaM_flushdebt (lua_State *L) {
  LuaAllocationDebt withdrawn = takewithdrawn(L);
  l_mem debt = cast(l_mem, L->allocation_debt.batch.total) + withdrawn.batch.total;
  l_mem shared = cast(l_mem, L->allocation_debt.batch.shared) + withdrawn.batch.shared;
  l_mem reclaimed = L->reclaim_credit;
  accountassist(L, shared);
  L->allocation_debt.pending = 0;
  L->reclaim_credit = 0;
  publishcharges(G(L), debt, shared);
  if (reclaimed != 0)
    __atomic_fetch_sub(&G(L)->GCretired, reclaimed, __ATOMIC_RELAXED);
}

/* Arming joins the unmarked ticket before collecting outstanding debt.
** This host still owns it and can publish the batch without an exchange.
** Charge assists on allocations before crediting private returns. Only
** the net change needs to reach the shared byte counter. */
void luaM_finishbounded (lua_State *L, l_mem returned) {
  LuaAllocationDebt debt;
  debt.pending = __atomic_load_n(&L->withdrawn_debt, __ATOMIC_RELAXED);
  if (debt.pending != 0) {
    __atomic_store_n(&L->withdrawn_debt, 0, __ATOMIC_RELAXED);
    accountassist(L, debt.batch.shared);
  }
  publishcharges(G(L), debt.batch.total + returned, debt.batch.shared + returned);
  if (L->allocation_debt.pending || L->reclaim_credit || L->stack_peer)
    luaM_publishdebt(L);
}

void luaM_privatebytes (lua_State *L, l_mem change) {
  l_mem debt = L->allocation_debt.batch.shared + change;
  if (change == 0) return;
  /* Each transfer is bounded by the size of one task nursery. */
  lua_assert(debt >= INT32_MIN && debt <= INT32_MAX);
  L->allocation_debt.batch.shared = cast(int32_t, debt);
  if (debt >= LUA_DEBT_BATCH || debt <= -LUA_DEBT_BATCH)
    luaM_flushdebt(L);
}

void luaM_publishdebt (lua_State *L) {
  lua_State *peer = L->stack_peer;
  if (luaM_hasdebt(L)) luaM_flushdebt(L);
  if (peer != NULL && luaM_hasdebt(peer)) luaM_flushdebt(peer);
}

void luaM_withdrawdebt (lua_State *L) {
  LuaAllocationDebt previous, next, local = L->allocation_debt;
  if (L->reclaim_credit != 0 || L->stack_peer != NULL || L->task_owner == NULL) {
    luaM_publishdebt(L);
    return;
  }
  if (local.pending == 0) return;
  previous.pending = __atomic_load_n(&L->withdrawn_debt, __ATOMIC_RELAXED);
  do {
    next.batch.total = previous.batch.total + local.batch.total;
    next.batch.shared = previous.batch.shared + local.batch.shared;
    if (next.batch.total >= LUA_DEBT_BATCH || next.batch.total <= -LUA_DEBT_BATCH ||
        next.batch.shared >= LUA_DEBT_BATCH || next.batch.shared <= -LUA_DEBT_BATCH) {
      luaM_flushdebt(L);
      return;
    }
  } while (!__atomic_compare_exchange_n(&L->withdrawn_debt, &previous.pending,
             next.pending, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  luaW_trackpublisher(L);
  L->allocation_debt.pending = 0;
}

static void accountowned (lua_State *L, l_mem change, int exclusive, int shared) {
  if (exclusive || change >= LUA_DEBT_BATCH || change <= -LUA_DEBT_BATCH) {
    luaM_flushdebt(L);
    if (shared && !exclusive) accountassist(L, change);
    publishcharges(G(L), change, shared ? change : 0);
  }
  else {
    int32_t total = L->allocation_debt.batch.total + cast(int32_t, change);
    int32_t debt = L->allocation_debt.batch.shared;
    if (shared) debt += cast(int32_t, change);
    L->allocation_debt.batch.total = total;
    L->allocation_debt.batch.shared = debt;
    if (total >= LUA_DEBT_BATCH || total <= -LUA_DEBT_BATCH ||
        debt >= LUA_DEBT_BATCH || debt <= -LUA_DEBT_BATCH)
      luaM_flushdebt(L);
  }
}

static void account (lua_State *L, l_mem change) {
  accountowned(L, change, !completestate(G(L)) || luaW_iscollector(L), 1);
}

static void accountprivate (lua_State *L, l_mem change) {
  accountowned(L, change, luaW_iscollector(L), 0);
}

#define ALLOC_PAGE_MIN 1024
#define ALLOC_SPARE_CEILING (64u * 1024 * 1024)
#if !defined(LUA_ALLOC_SPARE_LIMIT)
#define LUA_ALLOC_SPARE_LIMIT ALLOC_SPARE_CEILING
#endif
#define ALLOC_SPARE_DISCARD (16u * 1024 * 1024)
#define ALLOC_SPARE_RESIDENT \
  (LUA_ALLOC_SPARE_LIMIT < ALLOC_SPARE_DISCARD \
   ? LUA_ALLOC_SPARE_LIMIT : ALLOC_SPARE_DISCARD)
_Static_assert(LUA_ALLOC_SPARE_LIMIT >= 0 &&
               LUA_ALLOC_SPARE_LIMIT <= ALLOC_SPARE_CEILING,
               "shared allocator reserve exceeds its memory budget");

l_sinline LuaUserdataPools *udatapools (global_State *g) {
  return __atomic_load_n(&g->userdata_pools, __ATOMIC_ACQUIRE);
}

l_sinline LuaUserdataCache *udatacache (LuaAllocationCache *cache) {
  return cache->slot_pages != NULL ? &cache->slot_pages->userdata
                                   : cache->userdata;
}

l_sinline pthread_mutex_t *poolmutex (global_State *g, unsigned pool) {
  if (pool >= LUA_ALLOC_USERDATA_POOL)
    return &udatapools(g)->mutex[pool - LUA_ALLOC_USERDATA_POOL];
  return &g->allocation_mutex[pool];
}

l_sinline LuaAllocPage **poolpages (global_State *g, unsigned pool) {
  if (pool >= LUA_ALLOC_USERDATA_POOL)
    return &udatapools(g)->pages[pool - LUA_ALLOC_USERDATA_POOL];
  return &g->allocation_pages[pool];
}

l_sinline LuaAllocPage **poolavailable (global_State *g, unsigned pool) {
  if (pool >= LUA_ALLOC_USERDATA_POOL)
    return &udatapools(g)->available[pool - LUA_ALLOC_USERDATA_POOL];
  return &g->allocation_available[pool];
}

l_sinline LuaAllocPage **cachepage (LuaAllocationCache *cache, unsigned pool) {
  if (pool >= LUA_ALLOC_USERDATA_POOL)
    return &udatacache(cache)->pages[pool - LUA_ALLOC_USERDATA_POOL];
  return &cache->pages[pool];
}

unsigned luaMP_sweepcount (global_State *g) {
  return LUA_SWEEP_POOLS + (udatapools(g) != NULL ? LUA_ALLOC_USERDATA_BINS : 0);
}

l_sinline unsigned sweepindex (unsigned pool) {
  lua_assert(pool < LUA_ALLOC_BINS || luaMP_threadpool(pool));
  return pool < LUA_ALLOC_BINS ? pool : LUA_ALLOC_BINS + pool - LUA_ALLOC_HOST_THREAD_POOL;
}

l_sinline LuaAllocPage **sweephead (global_State *g, unsigned pool) {
  return pool >= LUA_ALLOC_USERDATA_POOL ? &udatapools(g)->sweep[pool - LUA_ALLOC_USERDATA_POOL]
    : &g->sweep_pages[sweepindex(pool)];
}

LuaAllocPage *luaMP_poolhead (global_State *g, unsigned pool) {
  return *poolpages(g, pool);
}

LuaAllocPage *luaMP_sweepstart (global_State *g, unsigned pool, int young) {
  return young ? *sweephead(g, pool) : *poolpages(g, pool);
}

LuaAllocPage **luaMP_sweepcursor (global_State *g, unsigned pool) {
  return pool >= LUA_ALLOC_USERDATA_POOL ? &udatapools(g)->cursor[pool - LUA_ALLOC_USERDATA_POOL]
    : &g->sweep_plan.pages[sweepindex(pool)];
}

l_sinline int sparepool (unsigned pool) {
  return pool < LUA_ALLOC_BINS || luaMP_threadpool(pool) ||
         pool >= LUA_ALLOC_USERDATA_POOL;
}

pthread_mutex_t *luaMP_sweepmutex (global_State *g, unsigned pool) {
  return poolmutex(g, pool);
}

int luaM_initpools (lua_State *L, size_t budget) {
  global_State *g = G(L);
  int i, status;
  /* A VM can retain several partially occupied pages in each size class.
  ** Keep any one page from claiming a large share of a bounded heap. */
  g->allocation_page_target = budget == 0 ? LUA_ALLOC_PAGE_MAX : budget / 128;
  if (g->allocation_page_target > LUA_ALLOC_PAGE_MAX)
    g->allocation_page_target = LUA_ALLOC_PAGE_MAX;
  g->allocation_page_target -= g->allocation_page_target % sizeof(LuaAllocBlock);
  g->userdata_pools = NULL;
  memset(g->sweep_pages, 0, sizeof(g->sweep_pages));
  g->allocation_dirty = g->allocation_pending = NULL;
  g->allocation_retired = g->allocation_returning = NULL;
  g->allocation_spare = NULL;
  g->allocation_spare_tail = &g->allocation_spare;
  g->allocation_spare_bytes = 0;
  g->allocation_return_epoch = 0;
  g->allocation_epoch = 0;
  g->allocation_busy = 0;
  status = pthread_mutex_init(&g->allocation_spare_mutex, NULL);
  if (status != 0) return status;
  for (i = 0; i < LUA_ALLOC_POOLS; i++) {
    *poolavailable(g, i) = NULL;
    *poolpages(g, i) = NULL;
    status = pthread_mutex_init(poolmutex(g, i), NULL);
    if (status != 0) {
      while (i-- > 0)
        luaX_checksync(pthread_mutex_destroy(poolmutex(g, i)));
      luaX_checksync(pthread_mutex_destroy(&g->allocation_spare_mutex));
      return status;
    }
  }
  return 0;
}

void luaM_destroypools (lua_State *L) {
  int i;
  LuaUserdataPools *userdata = udatapools(G(L));
  lua_assert(G(L)->allocation_dirty == NULL &&
             G(L)->allocation_pending == NULL &&
             G(L)->allocation_retired == NULL &&
             G(L)->allocation_returning == NULL &&
             G(L)->allocation_busy == 0 && G(L)->allocation_spare_bytes == 0 &&
             G(L)->allocation_spare == NULL);
  luaX_checksync(pthread_mutex_destroy(&G(L)->allocation_spare_mutex));
  for (i = 0; i < LUA_ALLOC_POOLS; i++) {
    lua_assert(*poolavailable(G(L), i) == NULL);
    lua_assert(*poolpages(G(L), i) == NULL);
    lua_assert(i >= LUA_SWEEP_POOLS || G(L)->sweep_pages[i] == NULL);
    luaX_checksync(pthread_mutex_destroy(poolmutex(G(L), i)));
  }
  if (userdata != NULL) {
    for (i = 0; i < LUA_ALLOC_USERDATA_BINS; i++) {
      lua_assert(userdata->pages[i] == NULL && userdata->available[i] == NULL
                 && userdata->sweep[i] == NULL && userdata->cursor[i] == NULL);
      luaX_checksync(pthread_mutex_destroy(&userdata->mutex[i]));
    }
    luaM_free(L, userdata);
    G(L)->userdata_pools = NULL;
  }
}

/* Only the cache owner attaches pages. Keep the bit through abandonment and
** collector borrows: release must still synchronize with the pool before
** retiring a cache that could have been visible to a reclaimer. */
static void attachpage (LuaAllocationCache *cache, unsigned pool,
                        LuaAllocPage *page) {
  _Static_assert(LUA_ALLOC_POOLS + LUA_ALLOC_USERDATA_BINS <= 64,
                 "allocation pool mask too small");
  lua_assert(page->owner == NULL && *cachepage(cache, pool) == NULL);
  cache->used_pools |= UINT64_C(1) << pool;
  page->owner = cache;
  *cachepage(cache, pool) = page;
}

static void releasecachepage (global_State *g, LuaAllocationCache *cache,
                              unsigned pool) {
  LuaAllocPage **link = cachepage(cache, pool);
  LuaAllocPage *page;
  luaX_checksync(pthread_mutex_lock(poolmutex(g, pool)));
  page = *link;
  if (page != NULL) {
    lua_assert(page->owner == cache);
    *link = NULL;
    page->owner = NULL;
    luaMP_notify(g, page);
  }
  luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
}

static LuaSlotAllocPages *privatecache (lua_State *L) {
  LuaAllocationCache *cache;
  if (G(L)->allocator.function != luaAL_builtin || luaW_iscollector(L))
    return NULL;
  cache = luaM_localcache(L);
  return cache != NULL ? cache->slot_pages : NULL;
}

/* Keep at most one private block in the first size range above a
** pooled page. Larger allocations go straight back to the host. */
static LuaSlotAllocPages *backingslot (lua_State *L, size_t bytes) {
  return bytes >= LUA_ALLOC_PAGE_MAX && bytes <= 2 * LUA_ALLOC_PAGE_MAX
         ? privatecache(L) : NULL;
}

/* Empty direct blocks share the built-in allocator's resident budget.
** A slot has one entry and only a matching request can take it. */
static LuaAllocBlock *takebacking (global_State *g, LuaSlotAllocPages *slot) {
  LuaAllocBlock *block = slot->backing;
  __atomic_fetch_sub(&g->allocation_spare_bytes, slot->backing_bytes,
                     __ATOMIC_RELAXED);
  slot->backing_bytes = 0;
  slot->backing = NULL;
  return block;
}

static void drainbacking (lua_State *L, LuaSlotAllocPages *slot) {
  if (slot->backing != NULL) {
    size_t bytes = slot->backing_bytes;
    LuaAllocBlock *block = takebacking(G(L), slot);
    luaAL_realloc(L, block, bytes, 0);
  }
}

static void freepagebacking (lua_State *L, LuaAllocPage *page) {
  luaAL_realloc(L, luaMP_backing(page),
                page->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA, 0);
}

l_sinline void unchargesparepage (global_State *g, const LuaAllocPage *page) {
  __atomic_fetch_sub(&g->allocation_spare_bytes,
                     page->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA, __ATOMIC_RELAXED);
}

static void drainprivate (lua_State *L, LuaSlotAllocPages *slot) {
  while (slot->spare != NULL) {
    LuaAllocPage *page = slot->spare;
    slot->spare = page->next;
    unchargesparepage(G(L), page);
    freepagebacking(L, page);
  }
  slot->spare_count = 0;
  drainbacking(L, slot);
}

void luaM_releasecache (lua_State *L, LuaAllocationCache *cache) {
  global_State *g = G(L);
  uint64_t pools;
  if (cache == NULL) return;
  if (cache->slot_pages != NULL) drainprivate(L, cache->slot_pages);
  pools = cache->used_pools;
  while (pools != 0) {
    releasecachepage(g, cache, cast_uint(__builtin_ctzll(pools)));
    pools &= pools - 1;
  }
  cache->used_pools = 0;
}

static LuaAllocBlock *takeblock (LuaAllocPage *page) {
  if (!luaMP_haslocal(page)) luaMP_collectpage(page);
  return luaM_localblock(page, 0);
}

static int hasslotpages (lua_State *L) {
  LuaAllocationCache *cache = luaM_localcache(L);
  return cache != NULL && cache->slot_pages != NULL;
}

static void offerpage (global_State *g, LuaAllocPage *page);

/* Caller owns the allocation pool mutex. Newly enrolled pages are ahead
** of the frozen sweep cursor and enter the next cohort. */
static void tracksweep (global_State *g, LuaAllocPage *page) {
  unsigned pool = page->pool;
  LuaAllocPage **head = sweephead(g, pool);
  lua_assert(page->sweep_previous == NULL);
  page->sweep_next = *head;
  page->sweep_previous = head;
  if (page->sweep_next != NULL)
    page->sweep_next->sweep_previous = &page->sweep_next;
  *head = page;
}

/* Full sweeps borrow the allocation directory. Young sweeps borrow
** its young subset through the page's independent sweep link. */
void luaMP_untracksweep (global_State *g, LuaAllocPage *page) {
  LuaAllocPage **cursor = luaMP_sweepcursor(g, page->pool);
  LuaAllocPage **previous = page->sweep_previous;
  if (*cursor == page)
    *cursor = g->sweep_plan.kind == SWEEP_YOUNG ? page->sweep_next : page->next;
  if (previous != NULL) {
    *previous = page->sweep_next;
    if (page->sweep_next != NULL) page->sweep_next->sweep_previous = previous;
    page->sweep_previous = NULL;
  }
}

void luaM_enrollsweep (lua_State *L, LuaAllocPage *page, uint64_t epoch) {
  global_State *g = G(L);
  pthread_mutex_t *mutex = poolmutex(g, page->pool);
  luaX_checksync(pthread_mutex_lock(mutex));
  /* Slot publishers sample the epoch before taking this lock. The links
  ** are authoritative when two publishers observed an earlier zero. */
  if (page->sweep_previous == NULL) tracksweep(g, page);
  luaMP_young(page, epoch);
  luaX_checksync(pthread_mutex_unlock(mutex));
}

static void queuereturn (global_State *g, LuaAllocPage *page) {
  LuaAllocPage *head = __atomic_load_n(&g->allocation_retired, __ATOMIC_RELAXED);
  do { page->dirty_next = head; }
  while (!__atomic_compare_exchange_n(&g->allocation_retired, &head, page,
              0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

void luaM_releasepage (lua_State *L, LuaAllocPage *page, l_mem bytes) {
  global_State *g = G(L);
  unsigned pool = page->pool;
  luaX_checksync(pthread_mutex_lock(poolmutex(g, pool)));
  lua_assert(page->state == LUA_PAGE_SWEEPING && page->owner == NULL &&
             page->available_previous == NULL &&
             __atomic_load_n(&page->remote, __ATOMIC_RELAXED) == 0);
  page->used = 0;
  /* Drop sweep membership until the backing-return queue unlinks the page. */
  __atomic_store_n(&page->sweep_epoch, 0, __ATOMIC_RELAXED);
  page->state = LUA_PAGE_SWEPT;
  luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
  account(L, bytes);
  queuereturn(g, page);  /* last page access */
}

/* The notification pins each claimed page. Cache borrowing is nonblocking;
** busy owners keep their notices for a later finite snapshot. No private page
** or cache reference survives a safepoint or backing-allocator admission. */
static unsigned reclaimpagebatch (lua_State *L, uint64_t *epoch, int exclusive,
                                  int complete) {
  global_State *g = G(L);
  LuaAllocPage *pages[64], *pending;
  unsigned count = 0, i;
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  if (*epoch == 0 && g->allocation_pending == NULL && g->allocation_busy == 0) {
    pending = __atomic_exchange_n(&g->allocation_dirty, NULL, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g->allocation_pending, pending, __ATOMIC_RELEASE);
    if (pending != NULL) g->allocation_epoch++;
  }
  if (*epoch == 0) *epoch = g->allocation_epoch;
  pending = __atomic_load_n(&g->allocation_pending, __ATOMIC_RELAXED);
  if (*epoch == g->allocation_epoch) {
    while (pending != NULL && count < 64) {
      pages[count++] = pending;
      pending = pending->dirty_next;
    }
    __atomic_store_n(&g->allocation_pending, pending, __ATOMIC_RELEASE);
  }
  if (count != 0) g->allocation_busy++;
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  for (i = 0; i < count; i++) {
    LuaAllocPage *page = pages[i];
    LuaCacheBorrow borrow;
    LuaAllocBlock *held;
    unsigned pool = page->pool;
    int empty;
    memset(&borrow, 0, sizeof(borrow));
    luaX_checksync(pthread_mutex_lock(poolmutex(g, pool)));
    if (page->state == LUA_PAGE_SWEEPING) {
      luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
      luaMP_publish(g, page);
      continue;
    }
    if (!complete && page->owner != NULL) {
      luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
      luaMP_publish(g, page);
      continue;
    }
    if (page->owner != NULL && !luaMC_borrow(L, page->owner, &borrow, exclusive)) {
      luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
      luaMP_publish(g, page);
      continue;
    }
    held = page->notified;
    luaMP_resetnotice(page);
    luaMP_collectpage(page);
    if (held != NULL) {
      lua_assert(page->used != 0);
      page->used--;
      held->block.link.next = page->local;
      page->local = held;
    }
    empty = page->used == 0;
    if ((empty || g->gcemergency) && page->owner != NULL) {
      lua_assert(*cachepage(page->owner, pool) == page);
      *cachepage(page->owner, pool) = NULL;
      page->owner = NULL;
    }
    if (empty) {
      if (page->available_previous != NULL) {
        *page->available_previous = page->available_next;
        if (page->available_next != NULL)
          page->available_next->available_previous = page->available_previous;
        page->available_previous = NULL;
      }
      page->state = LUA_PAGE_RETURNING;
    }
    else if (page->owner == NULL && luaMP_haslocal(page) &&
             page->available_previous == NULL)
      offerpage(g, page);
    luaMC_return(&borrow);
    luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
    if (empty) queuereturn(g, page);
    luaMC_notify(&borrow);
  }
  if (count != 0) {
    luaX_checksync(pthread_mutex_lock(&g->world.mutex));
    g->allocation_busy--;
    luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  }
  return count;
}

/* Only complete OS pages inside the allocation payload can be discarded.
** The page header and the host allocator's boundary metadata stay resident. */
static int adviseunused (LuaAllocPage *page) {
#if defined(__linux__) && defined(MADV_FREE)
  long physical = sysconf(_SC_PAGESIZE);
  uintptr_t first, end;
  int saved, result;
  if (physical <= 0) return 0;
  first = cast(uintptr_t, page) + LUA_ALLOC_PAGE_HEADER;
  first += (physical - first % physical) % physical;
  end = cast(uintptr_t, page) + page->bytes;
  end -= end % physical;
  if (end <= first || end - first < page->bytes / 2) return 0;
  saved = errno;
  result = madvise(cast(void *, first), end - first, MADV_FREE);
  errno = saved;
  return result == 0;
#else
  UNUSED(page);
  return 0;
#endif
}

size_t luaM_sparelimit (const global_State *g) {
  size_t limit = 2 * g->allocation_page_target;
  return g->allocator.function == luaAL_builtin || limit > LUA_ALLOC_SPARE_LIMIT
    ? LUA_ALLOC_SPARE_LIMIT : limit;
}

static int reservespare (global_State *g, size_t size, size_t limit,
                         size_t *bytes) {
  if (size > limit) return 0;
  *bytes = __atomic_load_n(&g->allocation_spare_bytes, __ATOMIC_RELAXED);
  do {
    if (*bytes > limit - size) return 0;
  } while (!__atomic_compare_exchange_n(&g->allocation_spare_bytes, bytes,
              *bytes + size, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
  return 1;
}

/* Empty backing belongs to the reserve after it leaves every allocation
** and sweep cursor. A refill can lay it out for any eligible size class. */
static __attribute__((noinline)) int keepsparepage (lua_State *L,
                                                    LuaAllocPage *page) {
  global_State *g = G(L);
  size_t bytes, limit = luaM_sparelimit(g);
  int discard;
  if (!sparepool(page->pool) || page->bytes != LUA_ALLOC_PAGE_MAX ||
      g->gcemergency || (g->gcstp & GCSTPCLS)) return 0;
  /* Custom allocators can return physical pages to the OS on every free.
  ** Reuse at most two pages across automatic cycles. Never advise foreign
  ** storage or rebuild the reserve during an explicit full collection. */
  if (g->allocator.function != luaAL_builtin) {
    /* Leave mid-trace trims to the allocator. Cycling the small reserve
    ** on each local sweep displaces pages needed by the next task. */
    if (luaMP_taskprivate(page) && L->task_nursery != LUA_NURSERY_SEALED)
      return 0;
    /* Retired pages may arrive after the full cycle has ended. A private
    ** return belongs to the running task and can refill the reserve once
    ** the collector has finished, even before the next trace starts. */
    if (__atomic_load_n(&g->full_trace_epoch, __ATOMIC_ACQUIRE) ==
        luaC_traceepoch(g) &&
        (!luaMP_taskprivate(page) || luaC_tracing(L) || luaC_sweeping(L)))
      return 0;
  }
  size_t backing = page->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA;
  if (!reservespare(g, backing, limit, &bytes)) return 0;
  discard = g->allocator.function == luaAL_builtin &&
            bytes >= ALLOC_SPARE_DISCARD;
  if (discard && !adviseunused(page)) {
    __atomic_fetch_sub(&g->allocation_spare_bytes, backing, __ATOMIC_RELAXED);
    return 0;
  }
  luaX_checksync(pthread_mutex_lock(&g->allocation_spare_mutex));
  /* Supply recent pages first to keep the kernel out of allocation churn. */
  if (discard) {
    page->next = NULL;
    *g->allocation_spare_tail = page;
    g->allocation_spare_tail = &page->next;
  }
  else {
    page->next = g->allocation_spare;
    if (page->next == NULL) g->allocation_spare_tail = &page->next;
    g->allocation_spare = page;
  }
  luaX_checksync(pthread_mutex_unlock(&g->allocation_spare_mutex));
  return 1;
}

/* A tagged pointer may need stronger alignment than ordinary allocations.
** Preserve the original address and size for the user's allocator. */
l_sinline void *alignbacking (void *memory, size_t alignment) {
  size_t extra = luaMP_backingextra(alignment);
  if (extra != 0 && memory != NULL) {
    uintptr_t mask = cast(uintptr_t, alignment - 1);
    void **aligned = cast(void **, (cast(uintptr_t, memory) + extra) & ~mask);
    aligned[-1] = memory;
    return aligned;
  }
  return memory;
}

l_sinline void *originalbacking (void *memory, size_t alignment) {
  return luaMP_backingextra(alignment) != 0 ? cast(void **, memory)[-1] : memory;
}

l_sinline LuaAllocPage *alignpage (void *memory) {
  return alignbacking(memory, LUA_ALLOC_PAGE_ALIGNMENT);
}

void luaM_drainsparepages (lua_State *L) {
  global_State *g = G(L);
  LuaAllocPage *page;
  lua_assert(!completestate(g) || luaW_iscollector(L));
  for (LuaAllocationCache *cache = g->slot_caches; cache != NULL; cache = cache->next)
    if (cache->slot_pages != NULL) drainprivate(L, cache->slot_pages);
  luaX_checksync(pthread_mutex_lock(&g->allocation_spare_mutex));
  page = g->allocation_spare;
  g->allocation_spare = NULL;
  g->allocation_spare_tail = &g->allocation_spare;
  luaX_checksync(pthread_mutex_unlock(&g->allocation_spare_mutex));
  while (page != NULL) {
    LuaAllocPage *next = page->next;
    __atomic_fetch_sub(&g->allocation_spare_bytes,
                      page->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA, __ATOMIC_RELAXED);
    freepagebacking(L, page);
    page = next;
  }
}

static unsigned returnpagebatch (lua_State *L, uint64_t *epoch) {
  global_State *g = G(L);
  LuaAllocPage *pages[64];
  unsigned count = 0, i;
  int admitted, reuse_partial;
  if (__atomic_load_n(&g->allocation_retired, __ATOMIC_ACQUIRE) == NULL &&
      __atomic_load_n(&g->allocation_returning, __ATOMIC_ACQUIRE) == NULL)
    return 0;
  /* Claim work only after backing admission. No empty-page batch is stranded
  ** on an inactive stack while emergency collection needs those bytes. */
  admitted = luaAL_enter(L);
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  if (*epoch == 0 && g->allocation_returning == NULL) {
    LuaAllocPage *pending = __atomic_exchange_n(&g->allocation_retired, NULL,
                                                 __ATOMIC_ACQUIRE);
    __atomic_store_n(&g->allocation_returning, pending, __ATOMIC_RELEASE);
    if (g->allocation_returning != NULL) g->allocation_return_epoch++;
  }
  if (*epoch == 0) *epoch = g->allocation_return_epoch;
  if (*epoch == g->allocation_return_epoch) {
    while (g->allocation_returning != NULL && count < 64) {
      LuaAllocPage *page = g->allocation_returning;
      __atomic_store_n(&g->allocation_returning, page->dirty_next, __ATOMIC_RELEASE);
      pages[count++] = page;
    }
  }
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  /* Workers can empty a page over several sweeps. Reuse its backing
  ** across slots instead of cycling it through different host arenas. */
  reuse_partial = g->allocator.function == luaAL_builtin &&
                  __atomic_load_n(&g->scheduler_slots, __ATOMIC_RELAXED) > 1;
  for (i = 0; i < count; i++) {
    LuaAllocPage *page = pages[i];
    unsigned pool = page->pool;
    int reusable;
    luaX_checksync(pthread_mutex_lock(poolmutex(g, pool)));
    reusable = page->state == LUA_PAGE_SWEPT || luaMP_threadpool(pool);
    if (pool < LUA_ALLOC_BINS || luaMP_threadpool(pool) || pool >= LUA_ALLOC_USERDATA_POOL) {
      reusable |= reuse_partial &&
        __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) != 0;
      luaMP_untracksweep(g, page);
    }
    *page->previous = page->next;
    if (page->next != NULL) page->next->previous = page->previous;
    luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
    /* No allocation or sweep cursor can still reach this page. */
    if (!reusable || !keepsparepage(L, page))
      freepagebacking(L, page);
  }
  luaAL_leave(L, admitted);
  return count;
}

static void reclaimpages (lua_State *L, int complete) {
  global_State *g = G(L);
  LuaGCFrame frame;
  uint64_t epoch = 0, returning = 0;
  int exclusive = !completestate(g) || luaW_iscollector(L);
  luaC_entergc(L, &frame);
  if (exclusive && ((g->gcstp & GCSTPCLS) || g->gcemergency)) {
    LuaAllocPage *page;
    if (g->gcstp & GCSTPCLS) {
      LuaParticipation *participant;
      LuaAllocationCache *cache;
      luaM_drainsparepages(L);
      luaM_releasecache(L, &g->host_allocation);
      for (participant = g->world.participants; participant != NULL;
           participant = participant->next)
        luaM_releasecache(L, participant->thread->allocation);
      for (cache = g->slot_caches; cache != NULL; cache = cache->next)
        luaM_releasecache(L, cache);
    }
    {
      unsigned pool;
      unsigned end = LUA_ALLOC_POOLS +
                     (udatapools(g) != NULL ? LUA_ALLOC_USERDATA_BINS : 0);
      for (pool = 0; pool < end; pool++)
        for (page = *poolpages(g, pool); page != NULL; page = page->next)
          if (page->state == LUA_PAGE_OPEN) luaMP_notify(g, page);
    }
  }
  for (;;) {
    unsigned count = reclaimpagebatch(L, &epoch, exclusive, complete);
    while (returnpagebatch(L, &returning) == 64 && complete) {
      if (!exclusive) { luaX_pollrequests(L); luaQ_poll(L); }
    }
    if (!complete || count == 0) {
      if (exclusive && complete &&
          __atomic_load_n(&g->allocation_dirty, __ATOMIC_ACQUIRE) != NULL) {
        epoch = returning = 0;
        continue;
      }
      break;
    }
    if (!exclusive) { luaX_pollrequests(L); luaQ_poll(L); }
    /* A separate finite backing-return snapshot can start after each completed
    ** page batch; producers of page notices never extend this invocation. */
    returning = 0;
  }
  luaC_leavegc(L, &frame);
}

void luaM_reclaimpages (lua_State *L) {
  reclaimpages(L, 1);
}

static void assistpages (lua_State *L) {
  global_State *g = G(L);
  if (L->reclaiming || luaC_ingc(L) || L->world_depth != 0 ||
      L->object_scopes != NULL || luaW_scope(L).heap != 0) return;
  if (__atomic_load_n(&g->allocation_dirty, __ATOMIC_ACQUIRE) != NULL ||
      __atomic_load_n(&g->allocation_pending, __ATOMIC_ACQUIRE) != NULL ||
      __atomic_load_n(&g->allocation_retired, __ATOMIC_ACQUIRE) != NULL ||
      __atomic_load_n(&g->allocation_returning, __ATOMIC_ACQUIRE) != NULL)
    reclaimpages(L, 0);
}

/* Rejoin before selecting/calling the backing allocator, but preserve the
** auxiliary library's unaccounted buffer storage
** and failure handling; it is not a collectable Lua allocation. */
void *luaM_reallocbuffer (lua_State *L, void *block, size_t osize, size_t nsize) {
  void *replacement;
  lua_lock(L);
  replacement = luaAL_realloc(L, block, osize, nsize);
  lua_unlock(L);
  return replacement;
}





/*
** {==================================================================
** Functions to allocate/deallocate arrays for the Parser
** ===================================================================
*/

/*
** Minimum size for arrays during parsing, to avoid overhead of
** reallocating to size 1, then 2, and then 4. All these arrays
** will be reallocated to exact sizes or erased when parsing ends.
*/
#define MINSIZEARRAY	4


void *luaM_growaux_ (lua_State *L, void *block, int nelems, int *psize,
                     unsigned size_elems, int limit, const char *what) {
  void *newblock;
  int size = *psize;
  if (nelems + 1 <= size)  /* does one extra element still fit? */
    return block;  /* nothing to be done */
  if (size >= limit / 2) {  /* cannot double it? */
    if (l_unlikely(size >= limit))  /* cannot grow even a little? */
      luaG_runerror(L, "too many %s (limit is %d)", what, limit);
    size = limit;  /* still have at least one free place */
  }
  else {
    size *= 2;
    if (size < MINSIZEARRAY)
      size = MINSIZEARRAY;  /* minimum size */
  }
  lua_assert(nelems + 1 <= size && size <= limit);
  /* 'limit' ensures that multiplication will not overflow */
  newblock = luaM_saferealloc_(L, block, cast_sizet(*psize) * size_elems,
                                         cast_sizet(size) * size_elems);
  *psize = size;  /* update only when everything else is OK */
  return newblock;
}


/*
** In prototypes, the size of the array is also its number of
** elements (to save memory). So, if it cannot shrink an array
** to its number of elements, the only option is to raise an
** error.
*/
void *luaM_shrinkvector_ (lua_State *L, void *block, int *size,
                          int final_n, unsigned size_elem) {
  void *newblock;
  size_t oldsize = cast_sizet(*size) * size_elem;
  size_t newsize = cast_sizet(final_n) * size_elem;
  lua_assert(newsize <= oldsize);
  newblock = luaM_saferealloc_(L, block, oldsize, newsize);
  *size = final_n;
  return newblock;
}

/* }================================================================== */


l_noret luaM_toobig (lua_State *L) {
  luaG_runerror(L, "memory allocation error: block too big");
}

l_sinline void returnpooled (lua_State *L, LuaAllocPage *page,
                             LuaAllocBlock *first, LuaAllocBlock *last,
                             unsigned count) {
  LuaAllocationCache *cache = luaM_localcache(L);
  /* The allocation consumer's lease protects its local list. Empty pages
  ** still notify reclamation so idle caches release their backing storage. */
  if (cache != NULL &&
      (page->pool < LUA_ALLOC_POOLS || cache->slot_pages != NULL) &&
      *cachepage(cache, page->pool) == page) {
    lua_assert(page->owner == cache && page->used >= count);
    page->used -= count;
    last->block.link.next = page->local;
    page->local = first;
    if (page->used == 0) luaMP_notify(G(L), page);
  }
  else if (count == 1) luaMP_return(G(L), first);
  else luaMP_returnbatch(G(L), page, first, last, count);
}

void luaM_freeobjectbatch (lua_State *L, LuaAllocPage *page,
                          LuaAllocBlock *first, LuaAllocBlock *last,
                          unsigned count, l_mem bytes, int private) {
  lua_assert(count != 0 && bytes > 0);
  if (luaMP_taskprivate(page)) {
    lua_assert(page->used >= count && page->task_bytes >= cast_sizet(bytes));
    page->used -= count;
    page->task_bytes -= cast_sizet(bytes);
    last->block.link.next = page->local;
    page->local = first;
  }
  else returnpooled(L, page, first, last, count);
  if (private) accountprivate(L, bytes);
  else account(L, bytes);
}


/*
** Free memory
*/
l_sinline void freememory (lua_State *L, void *block, size_t osize, int shared) {
  LuaAllocBlock *allocation;
  LuaAllocPage *page;
  uintptr_t header;
  int exclusive, retired;
  lua_assert((osize == 0) == (block == NULL));
  if (block == NULL) return;
  exclusive = !completestate(G(L)) || luaW_iscollector(L);
  allocation = cast(LuaAllocBlock *, block) - 1;
  header = luaMP_header(allocation);
  retired = (header & LUA_BLOCK_RETIRED) != 0;
  lua_assert(!retired || shared);
  page = luaMP_pageof(header);
  if (page != NULL) {
    if (header & LUA_BLOCK_COLLECTABLE)
      __atomic_store_n(&allocation->block.page, cast(uintptr_t, page),
                       __ATOMIC_RELAXED);
    returnpooled(L, page, allocation, allocation, 1);
  }
  else {
    size_t bytes = osize + sizeof(LuaAllocBlock);
    LuaSlotAllocPages *slot = !shared && !exclusive ? backingslot(L, bytes) : NULL;
    size_t reserved;
    /* Keep the last size in use if a workload changes its working set. */
    if (slot != NULL && slot->backing_bytes != bytes) drainbacking(L, slot);
    if (slot != NULL && slot->backing == NULL &&
        reservespare(G(L), bytes, ALLOC_SPARE_RESIDENT, &reserved)) {
      slot->backing = allocation;
      slot->backing_bytes = bytes;
    }
    else luaAL_realloc(L, allocation, bytes, 0);
  }
  if (retired) {
    /* Logical retirement already paid this storage's pacing credit. Physical
    ** return changes charged/pending bytes only, without a collector phase. */
    if (osize >= LUA_DEBT_BATCH) {
      luaM_flushdebt(L);
      __atomic_fetch_sub(&G(L)->GCretired, cast(l_mem, osize), __ATOMIC_RELAXED);
    }
    else {
      L->reclaim_credit += cast(l_mem, osize);
      if (L->reclaim_credit >= LUA_DEBT_BATCH) luaM_flushdebt(L);
    }
  }
  else accountowned(L, cast(l_mem, osize), exclusive, shared);
}

void luaM_free_ (lua_State *L, void *block, size_t osize) {
  freememory(L, block, osize, 1);
}

void luaM_freeprivate_ (lua_State *L, void *block, size_t osize) {
  freememory(L, block, osize, 0);
}

void luaM_creditretired (lua_State *L, l_mem bytes) {
  global_State *g = G(L);
  __atomic_fetch_add(&g->GCretired, bytes, __ATOMIC_RELAXED);
  __atomic_fetch_sub(&g->GCused, bytes, __ATOMIC_RELAXED);
  if (issweepphase(g) && !(g->gcstp & GCSTPCLS))
    __atomic_fetch_sub(&g->GCcyclelive, bytes, __ATOMIC_RELAXED);
}

void luaM_retire_ (lua_State *L, void *memory, size_t size) {
  global_State *g = G(L);
  LuaAllocBlock *block;
  LuaGCFrame *frame;
  uintptr_t header;
  if (memory == NULL) { lua_assert(size == 0); return; }
  lua_assert(!completestate(g) || luaW_iscollector(L) || luaC_sweeping(L));
  block = cast(LuaAllocBlock *, memory) - 1;
  header = luaMP_header(block);
  lua_assert(!(header & LUA_BLOCK_RETIRED));
  __atomic_store_n(&block->block.page,
    (header & ~cast(uintptr_t, LUA_BLOCK_FLAGS)) | LUA_BLOCK_RETIRED,
    __ATOMIC_RELAXED);
  frame = luaC_gcframe();
  if (frame != NULL && frame->global == g && frame->batch) {
    lua_assert(frame->retired_bytes <= MAX_LMEM - cast(l_mem, size));
    frame->retired_bytes += cast(l_mem, size);
  }
  else luaM_creditretired(L, cast(l_mem, size));
}


/* Release allocator admission before entering the collector. A failed
** allocation gets one retry after collection, never during startup or
** while a collection step has disabled emergency collection. */
static int emergencycollect (lua_State *L) {
  global_State *g = G(L);
  int retry;
  luaW_heapenter(L);
  retry = completestate(g) && !g->gcstopem;
  if (retry) luaC_fullgc(L, 1);
  luaW_heapleave(L);
  return retry;
}

static void *requestbacking (lua_State *L, void *block, size_t osize,
                             size_t nsize, int emergency) {
  void *memory = luaAL_realloc(L, block, osize, nsize);
  if (memory == NULL && emergency && emergencycollect(L))
    memory = luaAL_realloc(L, block, osize, nsize);
  return memory;
}

static LuaAllocPage *availablepage (lua_State *L, unsigned pool) {
  global_State *g = G(L);
  LuaAllocationCache *cache = luaM_localcache(L);
  LuaAllocPage *page;
  /* The slow handoff uses a size-class mutex. Reoffering a page can then never
  ** create an ABA pop, and unlinking an empty offered page is constant work.
  ** No allocation, safepoint or public allocator call occurs under this lock. */
  luaX_checksync(pthread_mutex_lock(poolmutex(g, pool)));
  page = *poolavailable(g, pool);
  if (page != NULL) {
    *poolavailable(g, pool) = page->available_next;
    if (page->available_next != NULL)
      page->available_next->available_previous = poolavailable(g, pool);
    page->available_previous = NULL;
    /* A young sweep can drop a mature page while it has no owner. Restore
    ** its membership before cached allocations publish slots without a lock. */
    if (page->sweep_previous == NULL &&
        __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) != 0)
      tracksweep(g, page);
    attachpage(cache, pool, page);
  }
  luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
  return page;
}

static LuaAllocPage *takesparepage (global_State *g, unsigned pool, size_t bytes) {
  LuaAllocPage *page;
  if (!sparepool(pool) ||
      __atomic_load_n(&g->allocation_spare_bytes, __ATOMIC_RELAXED) == 0)
    return NULL;
  luaX_checksync(pthread_mutex_lock(&g->allocation_spare_mutex));
  page = g->allocation_spare;
  /* A cold class only borrows a full page if it previously used that layout. */
  if (page != NULL && (bytes >= page->bytes || page->pool == pool)) {
    g->allocation_spare = page->next;
    if (page->next == NULL) g->allocation_spare_tail = &g->allocation_spare;
    __atomic_fetch_sub(&g->allocation_spare_bytes,
                      page->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA, __ATOMIC_RELAXED);
  }
  else page = NULL;
  luaX_checksync(pthread_mutex_unlock(&g->allocation_spare_mutex));
  return page;
}

l_sinline size_t finalizerbytes (unsigned blockbytes, unsigned pool) {
  return pool < LUA_ALLOC_BINS && blockbytes >= sizeof(Table) ? sizeof(uint64_t) : 0;
}

l_sinline size_t slotmetadata (unsigned blockbytes, unsigned pool) {
  if (pool == LUA_ALLOC_THREAD_POOL)
    return luaE_stackbytes(luaE_managedcapacity());
  return finalizerbytes(blockbytes, pool) +
         (pool == LUA_ALLOC_TABLE_POOL ? LUA_TABLE_PAGE_INLINE : 0);
}

static void preparepage (LuaAllocPage *page,
                         unsigned blockbytes, unsigned pool, size_t bytes,
                         lua_State *task) {
  unsigned stride = blockbytes + sizeof(LuaAllocBlock);
  size_t extent = bytes - LUA_ALLOC_PAGE_HEADER -
    (task ? sizeof(LuaTaskPageBits) : 0);
  size_t metadata = slotmetadata(blockbytes, pool);
  int leaves = pool == LUA_ALLOC_TABLE_POOL;
  unsigned slots = cast_uint(leaves ? (extent - 7) / (stride + metadata + 1)
                                    : extent / (stride + metadata));
  _Static_assert(LUA_TABLE_FIRST_BYTES <= LUA_TABLE_PAGE_INLINE &&
                 LUA_TABLE_PAGE_INLINE % _Alignof(Value) == 0,
                 "first array slot fits the page layout");
  _Static_assert(sizeof(Table) % _Alignof(LuaAllocBlock) == 0,
                 "bare table slots preserve allocation alignment");
  _Static_assert(_Alignof(LuaAllocBlock) >= _Alignof(StackValue),
                 "slab payload aligns coroutine registers");
  lua_assert(blockbytes % _Alignof(LuaAllocBlock) == 0);
  page->local = NULL;
  page->remote = 0;
  page->notified = NULL;
  page->blockbytes = blockbytes;
  page->pool = pool;
  page->available_next = NULL;
  page->available_previous = NULL;
  page->dirty_next = NULL;
  page->state = LUA_PAGE_OPEN;
  page->owner = NULL;
  page->used = 0;
  page->bytes = bytes;
  page->sweep_epoch = 0;
  page->sweep_next = NULL;
  page->sweep_previous = NULL;
  page->trace_next = NULL;
  memset(page->trace_slots, 0, sizeof(page->trace_slots));
  page->trace_pending = 0;
  page->task_owner = task == NULL ? 0 : cast(uintptr_t, task) | LUA_PAGE_TASK_PRIVATE;
  page->task_backing = page->task_listed = page->task_dirty = 0;
  page->virgin = 0;
  page->thread_slots = 0;
  page->capacity = slots;
  page->slot_end = cast_uint(LUA_ALLOC_PAGE_HEADER) + slots * stride;
  page->task_stamps = 0;
  if (leaves) {
    page->task_stamps = LUA_PAGE_MARK_BIAS + page->slot_end +
                       cast_uint(slots * metadata);
    if (task != NULL)
      memset(luaMP_leafmarks(page), 0, ((slots + 63) / 64) * sizeof(uint64_t));
    else
      memset(luaMP_leafmarks(page), LUA_PAGE_MARK_DETACHED,
             ((slots + 7) / 8) * sizeof(uint64_t));
  }
  page->task_bytes = 0;
  page->trace_scale = (LUA_ALLOC_PAGE_MAX + stride - 1) / stride;
}

static size_t limitpage (const global_State *g, size_t bytes, size_t minimum) {
  size_t limit = g->allocation_page_target;
  if (bytes > limit) bytes = limit;
  return bytes < minimum ? minimum : bytes;
}

/* Caller holds the pool mutex until the page also has a cache owner,
** sweep membership or a pending return. */
static void linkpage (global_State *g, LuaAllocPage *page) {
  LuaAllocPage **head = poolpages(g, page->pool);
  page->next = *head;
  page->previous = head;
  if (page->next != NULL) page->next->previous = &page->next;
  *head = page;
}

static LuaAllocPage *installpage (lua_State *L, LuaAllocPage *page,
                                 unsigned blockbytes, unsigned pool,
                                 size_t bytes) {
  global_State *g = G(L);
  LuaAllocationCache *cache = luaM_localcache(L);
  /* Participation keeps the cache lease stable during initialization. */
  preparepage(page, blockbytes, pool, bytes, NULL);
  if (!luaMP_threadpool(pool) || pool == LUA_ALLOC_THREAD_RECORD_POOL)
    luaMP_initpage(L, page);
  /* A standalone record can wait for its separate value stack while
  ** another coroutine publishes a later record. Initialize every header
  ** before enrollment so sweeping can find published records past gaps. */
  if (pool == LUA_ALLOC_THREAD_RECORD_POOL) page->thread_slots = page->capacity;
  luaX_checksync(pthread_mutex_lock(poolmutex(g, pool)));
  linkpage(g, page);
  /* Enroll thread slabs here so a constructor just publishes its slot. */
  if (luaMP_threadpool(pool)) {
    tracksweep(g, page);
    luaMP_young(page, g->sweep_plan.epoch + 1);
  }
  attachpage(cache, pool, page);
  luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
  return page;
}

/* Caller owns the pool mutex. */
static void offerpage (global_State *g, LuaAllocPage *page) {
  LuaAllocPage **head = poolavailable(g, page->pool);
  lua_assert(page->owner == NULL && page->available_previous == NULL);
  page->available_next = *head;
  page->available_previous = head;
  if (*head != NULL) (*head)->available_previous = &page->available_next;
  *head = page;
}

/* Publish the inherited stamps and install the page ahead of any
** frozen sweep cursor. Its slots join the next sweep cohort. */
void luaM_adopttaskpage (lua_State *L, LuaAllocPage *page, uint64_t epoch,
                         lu_byte mark) {
  global_State *g = G(L);
  unsigned pool = page->pool;
  uint64_t *marks = luaMP_leafmarks(page);
  lua_assert(luaMP_taskprivate(page) && page->owner == NULL);
  luaMP_initpage(L, page);
  page->sweep_epoch = page->used != 0 ? epoch + 1 : 0;
  if (marks == NULL) page->task_stamps = mark;
  else {
    uint64_t inherited = LUA_PAGE_MARK_LANES * mark;
    unsigned i = (page->capacity + 7) / 8;
    /* Expand the bitmap in place, starting with its last group of slots. */
    while (i-- != 0) {
      unsigned leaves = cast_uint(marks[i / 8] >> ((i % 8) * 8)) & 0xffu;
      marks[i] = inherited | ((LUA_PAGE_MARK_LANES ^ luaMP_marklanes(leaves)) *
                              LUA_PAGE_MARK_DETACHED);
    }
  }
  memset(page->trace_slots, 0, sizeof(page->trace_slots));
  __atomic_store_n(&page->task_owner, cast(uintptr_t, luaMP_rowowner(page)),
                    __ATOMIC_RELEASE);
  luaX_checksync(pthread_mutex_lock(poolmutex(g, pool)));
  linkpage(g, page);
  if (page->used == 0) luaMP_notify(g, page);
  else {
    tracksweep(g, page);
    if (luaMP_haslocal(page)) offerpage(g, page);
  }
  luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
}

/* A dead cohort can give its initial page backing to the next task on
** this managed slot. A matching size class can reuse the page layout. */
#define INITIAL_TASK_PAGE (LUA_ALLOC_PAGE_MAX / 8)

/* A native provider can lose its scheduler slot between two allocations.
** Transfer empty backing once under managed admission. Bounded claims
** thereafter touch only the stack's own reserve. */
void luaM_borrowprivate (lua_State *L) {
  LuaSlotAllocPages *slot = privatecache(L);
  if (slot != NULL && slot->spare != NULL) {
    L->task_owner->heap.spare = slot->spare;
    slot->spare = NULL;
    slot->spare_count = 0;
  }
}

/* Keep callback reserve accounting out of ordinary nursery retirement. */
static __attribute__((noinline)) void returnprivate (lua_State *L,
                                                      LuaAllocPage *page,
                                                      int charged) {
  global_State *g = G(L);
  LuaSlotAllocPages *slot = privatecache(L);
  size_t reserved;
  if (slot != NULL && slot->spare_count < LUA_SLOT_SPARES &&
      !g->gcemergency && !(g->gcstp & GCSTPCLS) &&
      (charged || reservespare(g, page->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA,
                              LUA_ALLOC_SPARE_LIMIT, &reserved))) {
    page->next = slot->spare;
    slot->spare = page;
    slot->spare_count++;
  }
  else {
    if (charged) unchargesparepage(g, page);
    freepagebacking(L, page);
  }
}

void luaM_returnprivate (lua_State *L) {
  LuaTaskHeap *heap = &L->task_owner->heap;
  while (heap->spare != NULL) {
    LuaAllocPage *page = heap->spare;
    heap->spare = page->next;
    returnprivate(L, page, 1);
  }
}

/* The page has no external readers and has been unlinked from the task. */
void luaM_discardtaskpage (lua_State *L, LuaAllocPage *page) {
  size_t bytes = page->task_bytes;
  lua_assert(luaMP_taskprivate(page));
  if (page->bytes == INITIAL_TASK_PAGE && L->callback_active)
    returnprivate(L, page, 0);
  /* Full task pages can refill from the same reserve as swept pages.
  ** Return their backing there too, so successive tasks do not repeatedly
  ** fault in pages released by the system allocator. */
  else if (!keepsparepage(L, page))
    freepagebacking(L, page);
  if (bytes != 0) accountprivate(L, cast(l_mem, bytes));
}

/* The private trace already removed every slot. No observer can see the
** old headers, and adoption initializes any slots still beyond the cursor. */
size_t luaM_resetemptypage (lua_State *L, LuaAllocPage *page) {
  size_t bytes = page->task_bytes;
  lua_assert(luaMP_taskprivate(page) && !page->task_backing);
  page->used = page->virgin = 0;
  page->local = NULL;
  page->task_bytes = 0;
  accountprivate(L, cast(l_mem, bytes));
  return bytes;
}

l_sinline int taskpageavailable (const LuaAllocPage *page) {
  return page != NULL && luaMP_haslocal(page);
}

l_sinline unsigned taskpageindex (unsigned pool) {
  return pool < LUA_ALLOC_BINS ? pool
    : LUA_ALLOC_BINS + pool - LUA_ALLOC_USERDATA_POOL;
}

void luaM_trimtaskpages (lua_State *L) {
  LuaAllocPage **link = &L->task_owner->heap.page_list, *discard = NULL, *page;
  while ((page = *link) != NULL) {
    unsigned pool = taskpageindex(page->pool);
    lua_assert(!page->task_dirty);
    if (page->used == 0 && page != L->task_owner->pages[pool]) {
      *link = page->next;
      L->task_owner->heap.page_bytes -= page->bytes;
      page->next = discard;
      discard = page;
    }
    else {
      LuaAllocPage *current = L->task_owner->pages[pool];
      if (taskpageavailable(page) && !taskpageavailable(current))
        L->task_owner->pages[pool] = page;
      link = &page->next;
    }
  }
  while (discard != NULL) {
    page = discard;
    discard = page->next;
    luaM_discardtaskpage(L, page);
  }
}

/* The allocating execution owns the page until its next safepoint. */
l_sinline void chargetaskslots (lua_State *L, LuaAllocPage *page, size_t bytes,
                                 unsigned count, int bitmap) {
  if (bitmap && !page->task_dirty) {
    page->task_dirty = 1;
    page->dirty_next = L->task_owner->heap.young_pages;
    L->task_owner->heap.young_pages = page;
  }
  page->used += count;
  page->task_bytes += bytes;
  accountprivate(L, -cast(l_mem, bytes));
}

/* Only the nonparking activation can see these tables until it closes
** the batch. Publish exactly its initialized prefix before charging it.
** Recycled slots have already been marked individually. */
void luaM_committasktables (lua_State *L, const LuaTableBatch *batch,
                            size_t bytes) {
  LuaAllocPage *page = batch->page;
  if (batch->cursor) {
    unsigned first = page->virgin;
    lua_assert(first + batch->count <= page->capacity);
    lua_assert(batch->cursor == luaMP_slotblock(page, first + batch->count));
    luaMP_setrange(page->trace_slots, luaMP_taskbits(page)->young,
                   first, batch->count);
    page->virgin += batch->count;
  }
  chargetaskslots(L, page, bytes, batch->count, 1);
}

static __attribute__((noinline)) LuaAllocPage *refilltaskpage (
    lua_State *L, size_t size, unsigned blockbytes, unsigned pool,
    int refill, int bitmap, LuaAllocPage *page) {
  size_t slotbytes = sizeof(LuaAllocBlock) + blockbytes +
    slotmetadata(blockbytes, pool);
  size_t header = LUA_ALLOC_PAGE_HEADER + sizeof(LuaTaskPageBits);
  size_t bytes, minimum = header + 2 * slotbytes;
  if (pool == LUA_ALLOC_TABLE_POOL) minimum += sizeof(uint64_t);
  if (!refill && (page != NULL || L->task_owner->heap.spare == NULL))
    return NULL;
  bytes = page == NULL ? INITIAL_TASK_PAGE : page->bytes * 2;
  bytes = limitpage(G(L), bytes, minimum);
  if (bitmap && bytes > header + slotbytes * 64 * LUA_PAGE_TRACE_WORDS)
    bytes = header + slotbytes * 64 * LUA_PAGE_TRACE_WORDS;
  if (!luaC_taskpagefits(L, bytes)) {
    if (refill) luaC_sealtask(L);
    return NULL;
  }
  /* Swept pages have left every shared cursor. The same backing can
  ** hold a fresh private page without entering the allocator. */
  if (bytes == INITIAL_TASK_PAGE && L->task_owner->heap.spare != NULL) {
    page = L->task_owner->heap.spare;
    L->task_owner->heap.spare = page->next;
    unchargesparepage(G(L), page);
  }
  else {
    if (!refill) return NULL;
    page = bytes == LUA_ALLOC_PAGE_MAX ? takesparepage(G(L), pool, bytes) : NULL;
  }
  if (page == NULL) {
    page = alignpage(luaAL_realloc(L, NULL, 0, bytes + LUA_ALLOC_PAGE_BACKING_EXTRA));
    if (page == NULL) return NULL;
    /* Backing admission may have transferred the previous cohort. */
    if (!luaC_tasktableeligible(L, size) || !luaC_taskpagefits(L, bytes)) {
      luaAL_realloc(L, luaMP_backing(page), bytes + LUA_ALLOC_PAGE_BACKING_EXTRA, 0);
      return NULL;
    }
  }
  preparepage(page, blockbytes, pool, bytes, L);
  memset(luaMP_taskbits(page), 0, sizeof(LuaTaskPageBits));
  return page;
}

/* A detached page of the requested class already has the right layout.
** Only the prefix allocated by its previous owner can carry slot marks. */
l_sinline void resetprivate (lua_State *L, LuaAllocPage *page) {
  LuaTaskPageBits *bits = luaMP_taskbits(page);
  uint64_t *marks = luaMP_leafmarks(page);
  unsigned i, words = (page->virgin + 63) / 64;
  lua_assert(luaMP_taskprivate(page) && page->owner == NULL &&
             page->remote == 0 && page->trace_pending == 0);
  lua_assert(words <= LUA_PAGE_TRACE_WORDS);
  for (i = 0; i < words; i++) {
    page->trace_slots[i] = 0;
    bits->live[i] = bits->young[i] = bits->remembered[i] = 0;
    if (marks != NULL) marks[i] = 0;
  }
  page->task_owner = cast(uintptr_t, L) | LUA_PAGE_TASK_PRIVATE;
  page->task_backing = page->task_listed = page->task_dirty = 0;
  page->local = NULL;
  page->dirty_next = NULL;
  page->used = page->virgin = 0;
  page->task_bytes = 0;
}

/* Keep the refill and page installation off the common bitmap allocation
** path shared by tables and strings. */
static __attribute__((noinline)) LuaAllocPage *installtaskpage (
    lua_State *L, size_t size, unsigned blockbytes, unsigned pool,
    int refill, int bitmap, LuaAllocPage *page) {
  unsigned index = taskpageindex(pool);
  LuaTaskHeap *heap = &L->task_owner->heap;
  LuaAllocPage *spare = heap->spare;
  if (page == NULL && spare != NULL && spare->pool == pool &&
      luaC_taskpagefits(L, INITIAL_TASK_PAGE)) {
    lua_assert(spare->blockbytes == blockbytes && spare->bytes == INITIAL_TASK_PAGE);
    page = spare;
    heap->spare = page->next;
    unchargesparepage(G(L), page);
    resetprivate(L, page);
  }
  else {
    page = refilltaskpage(L, size, blockbytes, pool, refill, bitmap, page);
    if (page == NULL) return NULL;
  }
  page->next = heap->page_list;
  page->previous = NULL;
  heap->page_list = L->task_owner->pages[index] = page;
  heap->page_bytes += page->bytes;
  return page;
}

l_sinline void *trytaskpage (lua_State *L, size_t size, unsigned blockbytes,
                             unsigned pool, int refill, int bitmap) {
  unsigned index = taskpageindex(pool);
  LuaAllocPage *page = L->task_owner->pages[index];
  if (l_unlikely(!taskpageavailable(page))) {
    page = installtaskpage(L, size, blockbytes, pool, refill, bitmap, page);
    if (page == NULL) return NULL;
  }
  void *slot = luaMP_taketaskslot(page, bitmap);
  chargetaskslots(L, page, size, 1, bitmap);
  return slot;
}

void *luaM_trytasktable (lua_State *L, size_t size, int refill) {
  unsigned pool = size == LUA_TABLE_BARE_BYTES ? LUA_ALLOC_TABLE_POOL
                                               : luaMP_sizeclass(size);
  return trytaskpage(L, size, cast_uint(luaMP_binbytes(pool)), pool, refill, 1);
}

/* Consume a contiguous prefix of recycled slots, or bump the virgin
** cursor. The caller initializes every reserved header before polling. */
static unsigned taketablerun (LuaAllocPage *page, unsigned count,
                              LuaTableRun *run) {
  unsigned first;
  lua_assert(count != 0);
  if (page->virgin < page->capacity) {
    first = page->virgin;
    if (count > page->capacity - first) count = page->capacity - first;
    page->virgin = first + count;
  }
  else {
    LuaAllocBlock *block = page->local;
    LuaAllocBlock *next = block->block.link.next;
    size_t stride = sizeof(*block) + page->blockbytes;
    unsigned taken = 1;
    int reverse = cast(uintptr_t, next) == cast(uintptr_t, block) - stride;
    if (reverse) stride = -stride;
    first = luaMP_slotindex(page, block);
    while (taken < count &&
           cast(uintptr_t, next) == cast(uintptr_t, block) + stride) {
      block = next;
      next = block->block.link.next;
      taken++;
    }
    if (reverse) first -= taken - 1;
    page->local = next;
    count = taken;
  }
  lua_assert(first + count <= page->virgin);
  *run = (LuaTableRun){page, first, count};
  return count;
}

unsigned luaM_trytasktablerun (lua_State *L, size_t size, unsigned count,
                               LuaTableRun *run) {
  unsigned pool = size == LUA_TABLE_BARE_BYTES ? LUA_ALLOC_TABLE_POOL
                                               : luaMP_sizeclass(size);
  LuaAllocPage *page = L->task_owner->pages[taskpageindex(pool)];
  if (!taskpageavailable(page)) return 0;
  count = taketablerun(page, count, run);
  luaMP_setrange(page->trace_slots, luaMP_taskbits(page)->young,
                 run->first, count);
  if (pool == LUA_ALLOC_TABLE_POOL)
    luaMP_setrange(luaMP_leafmarks(page), NULL, run->first, count);
  chargetaskslots(L, page, size * count, count, 1);
  return count;
}

void *luaM_trytaskstring (lua_State *L, size_t size, int refill) {
  unsigned pool = luaMP_sizeclass(size);
  return trytaskpage(L, size, cast_uint(luaMP_binbytes(pool)), pool, refill, 1);
}

static void abandonpage (lua_State *L, unsigned pool) {
  global_State *g = G(L);
  LuaAllocationCache *cache = luaM_localcache(L);
  LuaAllocPage *page;
  luaX_checksync(pthread_mutex_lock(poolmutex(g, pool)));
  page = *cachepage(cache, pool);
  if (page != NULL) {
    lua_assert(page->owner == cache);
    *cachepage(cache, pool) = NULL;
    page->owner = NULL;
    /* A full page has no transferable capacity. Its first actual return
    ** supplies the notification; refills must not queue fruitless sweep work. */
    lua_assert(!luaMP_haslocal(page));
  }
  luaX_checksync(pthread_mutex_unlock(poolmutex(g, pool)));
}

/* Metadata admission can lend this slot to another task. Keep the requested
** capacity in the cache record, rather than only on a parked caller's stack:
** otherwise each new borrower restarts a hot size class with a cold chunk. */
static size_t growcache (lua_State *L, LuaAllocationCache *cache, unsigned pool,
                         size_t minimum, size_t requested) {
  LuaExecution *execution = luaX_execution(L);
  unsigned char *growth;
  size_t bytes;
  requested = limitpage(cache->global, requested, minimum);
  /* Only a provided cache can be lent to another task during admission.
  ** State/task-owned caches keep this request's demand on its retained stack;
  ** carrying old parser demand into their later allocations strands storage. */
  if (execution == NULL || execution->allocation_cache != cache)
    return requested;
  if (cache->growth_epoch != luaC_traceepoch(cache->global)) {
    memset(cache->growth, 0, sizeof(cache->growth));
    if (udatacache(cache) != NULL)
      memset(udatacache(cache)->growth, 0, sizeof(udatacache(cache)->growth));
    cache->growth_epoch = luaC_traceepoch(cache->global);
  }
  if (pool >= LUA_ALLOC_USERDATA_POOL)
    growth = &udatacache(cache)->growth[pool - LUA_ALLOC_USERDATA_POOL];
  else
    growth = &cache->growth[pool];
  bytes = minimum << *growth;
  if (bytes > LUA_ALLOC_PAGE_MAX) bytes = LUA_ALLOC_PAGE_MAX;
  while (bytes < requested && bytes < LUA_ALLOC_PAGE_MAX) {
    bytes *= 2;
    if (bytes > LUA_ALLOC_PAGE_MAX) bytes = LUA_ALLOC_PAGE_MAX;
    (*growth)++;
  }
  return limitpage(cache->global, bytes, minimum);
}

/* Either an assist or backing admission can resume on a different slot.
** Keep its usable cache; abandon a full one before claiming another page. */
static LuaAllocPage *reusecache (lua_State *L, unsigned pool, size_t minimum,
                                size_t *bytes, uint64_t epoch) {
  LuaAllocPage *page = *cachepage(luaM_localcache(L), pool);
  if (luaC_traceepoch(G(L)) != epoch) *bytes = minimum;
  if (page != NULL) {
    size_t grown;
    if (luaMP_haslocal(page) || luaMP_hasremote(page)) return page;
    grown = limitpage(G(L), page->bytes * 2, minimum);
    if (grown > *bytes) *bytes = grown;
    abandonpage(L, pool);
  }
  return NULL;
}

/* A short-lived host stack can exhaust a partially filled page from
** another owner and restart a busy bin at its minimum on every sweep.
** Advance the floor only on backing requests, up to the page target.
** A full collection ends the demand history for all host bins. */
static size_t hostrefill (global_State *g, unsigned pool, size_t requested) {
  LuaAllocationCache *cache = &g->host_allocation;
  uint64_t epoch = __atomic_load_n(&g->full_trace_epoch, __ATOMIC_ACQUIRE);
  if (cache->growth_epoch != epoch) {
    memset(cache->growth, 0, sizeof(cache->growth));
    cache->growth_epoch = epoch;
  }
  size_t floor = cast_sizet(ALLOC_PAGE_MIN) << cache->growth[pool];
  lua_assert(floor <= LUA_ALLOC_PAGE_MAX);
  size_t bytes = limitpage(g, floor, requested);
  if (bytes >= g->allocation_page_target) cache->growth[pool] = 0;
  else ++cache->growth[pool];
  return bytes;
}

/* When the first payload offset and the stride are whole cache lines,
** align the backing so writes to adjacent records stay on separate lines.
** This is only a locality hint. Keep ordinary allocation as a fallback. */
l_sinline LuaAllocPage *freshpage (lua_State *L, size_t bytes, unsigned blockbytes) {
  void *memory;
  bytes += LUA_ALLOC_PAGE_BACKING_EXTRA;
  if (LUA_ALLOC_PAGE_BACKING_EXTRA == 0 &&
      (LUA_ALLOC_PAGE_HEADER + sizeof(LuaAllocBlock)) % 64 == 0 &&
      (blockbytes + sizeof(LuaAllocBlock)) % 64 == 0 &&
      G(L)->allocator.function == luaAL_builtin &&
      posix_memalign(&memory, 64, bytes) == 0)
    return cast(LuaAllocPage *, memory);
  return alignpage(luaAL_realloc(L, NULL, 0, bytes));
}

static __attribute__((noinline)) LuaAllocPage *refill (
    lua_State *L, unsigned blockbytes, unsigned pool, int emergency) {
  global_State *g = G(L);
  LuaAllocPage *page = *cachepage(luaM_localcache(L), pool);
  uint64_t epoch = luaC_traceepoch(g);
  int admitted, fresh = 0;
  /* Cold size classes need only a small block supply. These are allocator
  ** chunks, not OS mappings: reserving 4 KiB per cold coroutine/class strands
  ** most of a small public heap. Always fit at least two complete blocks. */
  size_t minimum = LUA_ALLOC_PAGE_HEADER +
    2 * (sizeof(LuaAllocBlock) + blockbytes + slotmetadata(blockbytes, pool));
  if (pool == LUA_ALLOC_TABLE_POOL) minimum += sizeof(uint64_t);
  size_t bytes;
  if (minimum < ALLOC_PAGE_MIN) minimum = ALLOC_PAGE_MIN;
  bytes = growcache(L, luaM_localcache(L), pool, minimum,
                    page == NULL ? 0 : page->bytes * 2);
  if (page != NULL) abandonpage(L, pool);
  assistpages(L);  /* reuse abandoned capacity before growing backing storage */
  page = reusecache(L, pool, minimum, &bytes, epoch);
  if (page != NULL) return page;
  /* Copy the growth hint before metadata admission can collect the old page.
  ** Cold bins remain small; hot bins amortize serialized backing allocation. */
  page = availablepage(L, pool);
  if (page != NULL) {
    return page;
  }
  page = takesparepage(g, pool, bytes);
  if (page != NULL) return installpage(L, page, blockbytes, pool, page->bytes);
  admitted = luaAL_enter(L);
  /* Admission can park and borrow a different slot. Its cache may already
  ** have been refilled, so retain usable pages instead of overwriting them. */
  page = reusecache(L, pool, minimum, &bytes, epoch);
  if (page != NULL) goto ready;
  bytes = growcache(L, luaM_localcache(L), pool, minimum, bytes);
  page = availablepage(L, pool);
  if (page == NULL) {
    int host = pool < LUA_ALLOC_BINS && luaM_localcache(L) == &g->host_allocation;
    if (host) bytes = hostrefill(g, pool, bytes);
    page = freshpage(L, bytes, blockbytes);
    if (page == NULL && bytes > minimum) {
      /* Growth is optional: a tight allocator can still supply a small page. */
      if (host) g->host_allocation.growth[pool] = 0;
      bytes = minimum;
      page = freshpage(L, bytes, blockbytes);
    }
    if (page == NULL && emergency) {
      int retry;
      luaAL_leave(L, admitted);
      retry = emergencycollect(L);
      admitted = luaAL_enter(L);
      page = reusecache(L, pool, minimum, &bytes, epoch);
      if (page != NULL) goto ready;
      page = availablepage(L, pool);
      if (page != NULL) goto ready;
      if (retry) page = freshpage(L, bytes, blockbytes);
    }
    fresh = page != NULL;
  }
 ready:
  luaAL_leave(L, admitted);
  return fresh ? installpage(L, page, blockbytes, pool, bytes) : page;
}

static void *allocatebacking (lua_State *L, size_t size, int tag,
                               int emergency) {
  LuaAllocBlock *block;
  LuaSlotAllocPages *slot;
  size_t bytes;
  if (size > MAX_SIZE - sizeof(LuaAllocBlock)) return NULL;
  bytes = size + sizeof(LuaAllocBlock);
  slot = tag == 0 ? backingslot(L, bytes) : NULL;
  if (slot != NULL && slot->backing_bytes == bytes)
    block = takebacking(G(L), slot);
  else
    block = cast(LuaAllocBlock *,
                 requestbacking(L, NULL, cast_sizet(tag), bytes, emergency));
  if (block != NULL) {
    block->block.page = 0;
    account(L, -cast(l_mem, size));
  }
  return block != NULL ? block + 1 : NULL;
}

static void *resizebacking (lua_State *L, LuaAllocBlock *block, size_t osize,
                            size_t nsize) {
  size_t oldbytes = osize + sizeof(LuaAllocBlock);
  size_t bytes;
  LuaAllocBlock *replacement;
  if (nsize > MAX_SIZE - sizeof(LuaAllocBlock)) return NULL;
  bytes = nsize + sizeof(LuaAllocBlock);
  replacement = cast(LuaAllocBlock *, requestbacking(L, block, oldbytes, bytes, 1));
  if (replacement != NULL) {
    replacement->block.page = 0;
    account(L, cast(l_mem, osize) - cast(l_mem, nsize));
  }
  return replacement != NULL ? replacement + 1 : NULL;
}

/* Persistent SDK records must not pin transient object pages. Retain normal
** accounting and retry behavior, while allocating their exact backing size. */
void *luaM_alloccontrol (lua_State *L, size_t size) {
  return allocatebacking(L, size, 0, 1);
}

void *luaM_allocscheduler (lua_State *L, size_t size) {
  size_t alignment = _Alignof(NativeStackContext);
  size_t extra = luaMP_backingextra(alignment);
  if (size > MAX_SIZE - extra) return NULL;
  return alignbacking(luaM_alloccontrol(L, size + extra), alignment);
}

void luaM_freescheduler (lua_State *L, void *block, size_t size) {
  size_t alignment = _Alignof(NativeStackContext);
  if (block != NULL)
    luaM_free_(L, originalbacking(block, alignment), size + luaMP_backingextra(alignment));
}

void *luaM_resizecontrol (lua_State *L, void *block, size_t osize,
                          size_t nsize) {
  void *replacement;
  lua_assert(nsize != 0 && ((osize == 0) == (block == NULL)));
  if (nsize > osize) L->gc_check_pending = 1;
  if (block != NULL) {
    LuaAllocBlock *allocation = cast(LuaAllocBlock *, block) - 1;
    lua_assert(luaMP_header(allocation) == 0);
    replacement = resizebacking(L, allocation, osize, nsize);
  }
  else replacement = luaM_alloccontrol(L, nsize);
  if (l_unlikely(replacement == NULL)) luaM_error(L);
  return replacement;
}

void *luaM_tryalloc (lua_State *L, size_t size) {
  return allocatebacking(L, size, 0, 0);
}

/* The built-in allocator accepts page-aligned blocks directly on free.
** A host allocator supplies the complete padded request as usual. */
__attribute__((cold)) void *luaM_trycode (lua_State *L, size_t size,
                                          size_t alignment) {
  void *memory;
  if (G(L)->allocator.function == luaAL_builtin) {
    if (posix_memalign(&memory, alignment, size) != 0) return NULL;
  }
  else memory = luaAL_realloc(L, NULL, 0, size);
  if (memory != NULL) account(L, -cast(l_mem, size));
  return memory;
}

/* An unpublished attempt has no owner. Published code remains charged
** until the site array retires, then only its physical return is due. */
__attribute__((cold)) void luaM_freecode (lua_State *L, void *memory,
                                          size_t size, void *owner) {
  int retired = owner != NULL && luaMP_retired(cast(LuaAllocBlock *, owner) - 1);
  luaAL_realloc(L, memory, size, 0);
  if (retired)
    __atomic_fetch_sub(&G(L)->GCretired, cast(l_mem, size), __ATOMIC_RELAXED);
  else account(L, cast(l_mem, size));
}

/* Most coroutines always allocate through a scheduler slot or the VM's
** host lease. Only an unserved allocation needs a private page directory.
** Backing admission can park, so recheck the owner before installing it.
** Freeing, probing a cached block and final teardown never create a cache. */
static LuaAllocationCache *newcache (lua_State *L, int emergency) {
  LuaAllocationCache *cache = cast(LuaAllocationCache *,
    allocatebacking(L, sizeof(LuaAllocationCache), 0, emergency));
  if (cache == NULL) return NULL;
  if (luaM_localcache(L) != NULL) {
    luaM_free(L, cache);
    return luaM_localcache(L);
  }
  memset(cache, 0, sizeof(*cache));
  cache->global = G(L);
  cache->thread = L;
  L->allocation = cache;
  return cache;
}

static void *allocatepooled (lua_State *L, size_t size, unsigned blockbytes,
                             unsigned pool, int emergency) {
  LuaAllocationCache *cache = luaM_localcache(L);
  LuaAllocPage *page;
  LuaAllocBlock *block;
  if (l_unlikely(cache == NULL)) {
    cache = newcache(L, emergency);
    if (cache == NULL) return NULL;
  }
  page = *cachepage(cache, pool);
  block = page != NULL ? takeblock(page) : NULL;
  lua_assert(size <= blockbytes + slotmetadata(blockbytes, pool));
  if (block == NULL) {
    page = refill(L, blockbytes, pool, emergency);
    if (page == NULL) return NULL;
    block = takeblock(page);
    lua_assert(block != NULL);
  }
  account(L, -cast(l_mem, size));
  return block + 1;
}

l_sinline void *trycachedblock (lua_State *L, size_t size, int collectable) {
  void *memory = luaM_cachedslot(L, size, collectable);
  if (memory != NULL) account(L, -cast(l_mem, size));
  return memory;
}

/* Host threads retain their ordinary GC list links. A bounded allocation
** can take a returned slot from its current page before refilling. */
#if defined(__GNUC__) && !defined(__clang__) && defined(__OPTIMIZE__)
__attribute__((optimize("Os")))
#endif
LX *luaM_tryhostthread (lua_State *L, int refill) {
  size_t size = luaE_inlinebytes(HOST_STACK_SIZE);
  unsigned pool = LUA_ALLOC_HOST_THREAD_POOL;
  LuaAllocPage *page;
  LuaAllocBlock *block;
  lua_assert(L == mainthread(G(L)) && !L->host_cache);
  if (refill) {
    size_t width = sizeof(LuaAllocBlock);
    unsigned bytes = cast_uint(((size + width - 1) / width) * width);
    return cast(LX *, allocatepooled(L, size, bytes, pool, 0));
  }
  page = L->allocation->pages[pool];
  if (page == NULL || !luaW_ensurepublisher(L)) return NULL;
  block = luaM_localblock(page, 1);
  if (block == NULL) return NULL;
  luaM_chargehostthread(L, size);
  return cast(LX *, block + 1);
}

void *luaM_trycachedobject (lua_State *L, size_t size) {
  return trycachedblock(L, size, 1);
}

/* Only the bounded host borrower may draw from this page. A different
** carrier can own the gate while waiting to join the stack ticket. */
void *luaM_tryhostbytes (lua_State *L, size_t size) {
  LuaAllocPage *page;
  LuaAllocBlock *block;
  lua_assert(L->host_cache);
  if (size > LUA_ALLOC_MAX || !luaC_canallocate(L, 0)) return NULL;
  page = G(L)->host_allocation.pages[luaMP_sizeclass(size)];
  if (page == NULL) return NULL;
  block = luaM_localblock(page, 1);
  if (block == NULL) return NULL;
  luaM_chargebounded(L, size);
  L->gc_check_pending = 1;
  return block + 1;
}

void *luaM_trycachedbytes (lua_State *L, size_t size) {
  void *block = trycachedblock(L, size, 0);
  if (block != NULL) L->gc_check_pending = 1;
  return block;
}

/* Reserve a range without publishing headers or polling. */
unsigned luaM_trycachedtablerun (lua_State *L, size_t size, unsigned count,
                                 LuaTableRun *run) {
  unsigned pool = size == LUA_TABLE_BARE_BYTES ? LUA_ALLOC_TABLE_POOL
                                               : luaMP_sizeclass(size);
  LuaAllocationCache *cache = luaM_localcache(L);
  LuaAllocPage *page;
  if (cache == NULL) return 0;
  page = *cachepage(cache, pool);
  if (page == NULL || !luaMP_haslocal(page) ||
      __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) == 0)
    return 0;
  count = taketablerun(page, count, run);
  page->used += count;
  account(L, -cast(l_mem, count * size));
  return count;
}

static void *allocateblock (lua_State *L, size_t size, int tag,
                            unsigned poolbase, int emergency) {
  if (tag == LUA_TTABLE && size == LUA_TABLE_BARE_BYTES)
    return allocatepooled(L, size, sizeof(Table), LUA_ALLOC_TABLE_POOL, emergency);
  if (size <= LUA_ALLOC_MAX) {
    unsigned bin = luaMP_sizeclass(size);
    return allocatepooled(L, size, cast_uint(luaMP_binbytes(bin)),
                          bin + poolbase, emergency);
  }
#if defined(LUA_PRIVATE_SPAWN)
  if (tag == LUA_TTHREAD &&
      (size == sizeof(LX) || size == luaE_inlinebytes(luaE_managedcapacity()))) {
    /* A record without embedded registers needs only the record slab. */
    size_t width = sizeof(LuaAllocBlock);
    unsigned blockbytes = cast_uint(((sizeof(LX) + width - 1) / width) * width);
    unsigned pool = size == sizeof(LX) ? LUA_ALLOC_THREAD_RECORD_POOL
                                       : LUA_ALLOC_THREAD_POOL;
    void *block = allocatepooled(L, size, blockbytes, pool, 0);
    if (block != NULL) return block;
  }
#endif
  /* Full array blocks have one width and are often allocated in batches by
  ** shared table growth. Reuse the slot's raw pool for this backing size. */
  if (tag == 0 && poolbase == 0 &&
      size == luaH_partblockbytes(LUA_PART_BLOCK_SIZE) &&
      hasslotpages(L)) {
    size_t alignment = _Alignof(LuaAllocBlock);
    unsigned width = cast_uint((size + alignment - 1) & ~(alignment - 1));
    void *block = allocatepooled(L, size, width, LUA_ALLOC_ARRAY_POOL, 0);
    if (block != NULL) return block;
  }
  return allocatebacking(L, size, tag, emergency);
}


/*
** Generic allocation routine.
*/
void *luaM_realloc_ (lua_State *L, void *block, size_t osize, size_t nsize) {
  void *newblock;
  LuaAllocBlock *allocation;
  lua_assert((osize == 0) == (block == NULL));
  if (nsize == 0) {
    luaM_free_(L, block, osize);
    return NULL;
  }
  /* A growing table or buffer may bypass object creation entirely. The
  ** allocator cannot run the collector before the caller publishes it. */
  if (nsize > osize) L->gc_check_pending = 1;
  allocation = block != NULL ? cast(LuaAllocBlock *, block) - 1 : NULL;
  lua_assert(allocation == NULL || !luaMP_retired(allocation));
  if (allocation != NULL && luaMP_page(allocation) != NULL &&
      nsize <= luaMP_page(allocation)->blockbytes) {
    account(L, cast(l_mem, osize) - cast(l_mem, nsize));
    return block;
  }
  if (allocation != NULL && luaMP_page(allocation) == NULL &&
      nsize > LUA_ALLOC_MAX)
    return resizebacking(L, allocation, osize, nsize);
  newblock = allocateblock(L, nsize, 0, 0, 1);
  if (newblock == NULL) return NULL;
  if (block != NULL) {
    memcpy(newblock, block, osize < nsize ? osize : nsize);
    luaM_free_(L, block, osize);
  }
  return newblock;
}


void *luaM_saferealloc_ (lua_State *L, void *block, size_t osize,
                                                    size_t nsize) {
  void *newblock = luaM_realloc_(L, block, osize, nsize);
  if (l_unlikely(newblock == NULL && nsize > 0))  /* allocation failed? */
    luaM_error(L);
  return newblock;
}


/* Only VMs that allocate medium userdata have these directories. The
** backing allocator can park, so publish a fully initialized directory
** and reacquire the current cache after each allocation. */
static int prepareudatapools (lua_State *L) {
  global_State *g = G(L);
  LuaAllocationCache *cache;
  if (udatapools(g) == NULL) {
    LuaUserdataPools *pools = cast(LuaUserdataPools *,
                                   luaM_tryalloc(L, sizeof(LuaUserdataPools)));
    LuaUserdataPools *expected = NULL;
    unsigned ready = 0;
    if (pools == NULL) return 0;
    memset(pools, 0, sizeof(*pools));
    while (ready < LUA_ALLOC_USERDATA_BINS &&
           pthread_mutex_init(&pools->mutex[ready], NULL) == 0)
      ready++;
    /* A losing publisher checks only whether a directory exists.
    ** Consumers acquire its contents through udatapools. */
    if (ready != LUA_ALLOC_USERDATA_BINS ||
        !__atomic_compare_exchange_n(&g->userdata_pools, &expected, pools, 0,
                                      __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
      while (ready != 0)
        luaX_checksync(pthread_mutex_destroy(&pools->mutex[--ready]));
      luaM_free(L, pools);
      if (expected == NULL) return 0;
    }
  }
  cache = luaM_localcache(L);
  if (cache == NULL && (cache = newcache(L, 0)) == NULL) return 0;
  if (udatacache(cache) == NULL) {
    LuaUserdataCache *pages = cast(LuaUserdataCache *,
                                    luaM_tryalloc(L, sizeof(LuaUserdataCache)));
    if (pages == NULL) return 0;
    cache = luaM_localcache(L);
    if (udatacache(cache) != NULL) luaM_free(L, pages);
    else {
      memset(pages, 0, sizeof(*pages));
      cache->userdata = pages;
    }
  }
  return 1;
}

static const unsigned short userdata_sizes[LUA_ALLOC_USERDATA_BINS] =
  {640, 768, 896, 1024, 1280, 1536, 1792, LUA_ALLOC_USERDATA_MAX};

static unsigned udatasizeclass (size_t size) {
  unsigned bin = 0;
  while (size > userdata_sizes[bin]) bin++;
  return bin;
}

void *luaM_trytaskuserdata (lua_State *L, size_t size, int refill) {
  unsigned bin;
  if (size <= LUA_ALLOC_MAX) {
    unsigned pool;
    /* Only callback admissions can reuse initial pages between calls.
    ** A small isolated object in a scheduled task otherwise pins an
    ** entire page when published. Keep using the slot's shared pool. */
    if (!L->task_owner->callback) return NULL;
    pool = luaMP_sizeclass(size);
    void *slot = trytaskpage(L, size, cast_uint(luaMP_binbytes(pool)), pool,
                            refill, 0);
    if (slot != NULL)
      luaMP_page(cast(LuaAllocBlock *, slot) - 1)->task_listed = 1;
    return slot;
  }
  /* luaC_trytaskuserdata checked nursery admission before entering the
  ** allocator. Preparing a missing pool may collect and invalidate it. */
  if (udatapools(G(L)) == NULL) {
    if (!refill || !prepareudatapools(L) || !luaC_tasktableeligible(L, size))
      return NULL;
  }
  bin = udatasizeclass(size);
  return trytaskpage(L, size, userdata_sizes[bin], LUA_ALLOC_USERDATA_POOL + bin,
                     refill, 0);
}

static void *allocudata (lua_State *L, size_t size) {
  unsigned bin = udatasizeclass(size);
  LuaAllocationCache *cache = luaM_localcache(L);
  if ((udatapools(G(L)) == NULL || cache == NULL || udatacache(cache) == NULL) &&
      !prepareudatapools(L)) return NULL;
  /* An embedding allocator may accept the object but reject a page. */
  return allocatepooled(L, size, userdata_sizes[bin], LUA_ALLOC_USERDATA_POOL + bin, 0);
}

void *luaM_malloc_ (lua_State *L, size_t size, int tag) {
  if (size == 0)
    return NULL;  /* that's all */
  else {
    void *block = NULL;
    if (tag == LUA_TUSERDATA && size > LUA_ALLOC_MAX &&
        size <= LUA_ALLOC_USERDATA_MAX)
      block = allocudata(L, size);
    if (block == NULL) block = allocateblock(L, size, tag, 0, 1);
    if (block == NULL) luaM_error(L);
    return block;
  }
}

/* Retained call frames must not pin large pages of short-lived table nodes
** or objects. Unlike luaM_malloc_, this reports failure for optional frames. */
void *luaM_allocframes (lua_State *L, size_t size) {
  return allocateblock(L, size, 0, LUA_ALLOC_BINS, 1);
}

void *luaM_allocstack (lua_State *L, size_t size, int emergency) {
  static const unsigned short sizes[LUA_ALLOC_STACK_CLASSES] =
    {768, 1152, 1664, 2560, 3840, 6144};
  if (size > LUA_ALLOC_MAX && size <= sizes[LUA_ALLOC_STACK_CLASSES - 1] &&
      hasslotpages(L)) {
    unsigned i = 0;
    void *block;
    while (sizes[i] < size) i++;
    block = allocatepooled(L, size, sizes[i], LUA_ALLOC_STACK_POOL + i, 0);
    if (block != NULL) return block;
  }
  return allocateblock(L, size, 0, 0, emergency);
}
