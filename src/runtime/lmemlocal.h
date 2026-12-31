/* Local allocation under an existing cache lease. */
#ifndef lmemlocal_h
#define lmemlocal_h

#include "lgc.h"
#include "lmem.h"
#include "lmempage.h"
#include "lstate.h"

#define LUA_DEBT_BATCH 65536

/* The allocation owner may take one already published return batch
** before falling back to refill. The notice stays in the return queue. */
l_sinline LuaAllocBlock *luaM_reservelocal (LuaAllocPage *page, int take_remote) {
  LuaAllocBlock *head;
  if (page->virgin < page->capacity)
    head = luaMP_slotblock(page, page->virgin++);
  else {
    head = page->local;
    if (head == NULL) {
      if (!take_remote || !luaMP_trycollectpage(page)) return NULL;
      head = page->local;
    }
    page->local = head->block.link.next;
  }
  page->used++;
  return head;
}

l_sinline LuaAllocBlock *luaM_localblock (LuaAllocPage *page, int take_remote) {
  LuaAllocBlock *head = luaM_reservelocal(page, take_remote);
  if (head != NULL)
    __atomic_store_n(&head->block.page, cast(uintptr_t, page), __ATOMIC_RELAXED);
  return head;
}

l_sinline LuaAllocationCache *luaM_localcache (lua_State *L) {
  LuaExecution *execution = luaX_execution(L);
  if (execution != NULL) {
    LuaAllocationCache *cache = execution->allocation_cache;
    if (cache != NULL && cache->global == G(L)) return cache;
  }
  return L->host_cache ? &G(L)->host_allocation : L->allocation;
}

/* The caller must charge a successful reservation before leaving its
** lease. Collectable slots require an already enrolled page, since a
** caller may be holding an intern bucket and cannot wait for enrollment. */
l_sinline void *luaM_cachedslot (lua_State *L, size_t size, int collectable) {
  LuaAllocationCache *cache;
  LuaAllocPage *page;
  LuaAllocBlock *block;
  if (size > LUA_ALLOC_MAX) return NULL;
  cache = luaM_localcache(L);
  if (cache == NULL) return NULL;
  page = cache->pages[luaMP_sizeclass(size)];
  if (page == NULL ||
      (collectable && __atomic_load_n(&page->sweep_epoch, __ATOMIC_RELAXED) == 0))
    return NULL;
  block = luaM_localblock(page, 1);
  if (block == NULL) return NULL;
  return block + 1;
}

/* A bounded allocation has no managed owner to acknowledge a trace.
** Charge the same word that the arm rendezvous collects from opaque C.
** Arming joins the ticket before taking that word, so the stack owner
** need not compete with an exchange here. */
l_sinline void luaM_chargeticket (lua_State *L, size_t size, int limit) {
  LuaAllocationDebt debt;
  lua_assert(size < LUA_DEBT_BATCH && limit > 0 && limit <= LUA_DEBT_BATCH);
  debt.pending = __atomic_load_n(&L->withdrawn_debt, __ATOMIC_RELAXED);
  debt.batch.total -= cast(int32_t, size);
  debt.batch.shared -= cast(int32_t, size);
  __atomic_store_n(&L->withdrawn_debt, debt.pending, __ATOMIC_RELEASE);
  if (debt.batch.total <= -LUA_DEBT_BATCH || debt.batch.shared <= -limit)
    luaM_flushdebt(L);
}

l_sinline void luaM_chargebounded (lua_State *L, size_t size) {
  luaM_chargeticket(L, size, LUA_DEBT_BATCH);
}

/* A host can create many children without another managed entry.
** Publish after one assist quota at the default 200% step multiplier
** when a full batch risks crossing the goal. The normal accounting
** still applies the configured multiplier to the actual charge. */
l_sinline void luaM_chargehostthread (lua_State *L, size_t size) {
  int limit = luaC_sweeping(L) && G(L)->pacer.sweep_mode == LUA_PACE_EARLY
            ? LUA_GC_ASSIST_BYTES / 2 : LUA_DEBT_BATCH;
  luaM_chargeticket(L, size, limit);
}

/* The local counters are strictly within the batch limit on entry.
** A small allocation can only cross their lower bounds. */
l_sinline void luaM_chargelocal (lua_State *L, size_t size) {
  lua_assert(size < LUA_DEBT_BATCH);
  L->allocation_debt.batch.total -= cast(int32_t, size);
  L->allocation_debt.batch.shared -= cast(int32_t, size);
  if (L->allocation_debt.batch.total <= -LUA_DEBT_BATCH ||
      L->allocation_debt.batch.shared <= -LUA_DEBT_BATCH)
    luaM_flushdebt(L);
}

#endif
