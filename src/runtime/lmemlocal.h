/* Local allocation under an existing cache lease. */
#ifndef lmemlocal_h
#define lmemlocal_h

#include "lmem.h"
#include "lmempage.h"
#include "lstate.h"

#define LUA_DEBT_BATCH 65536

/* Only the allocation owner may consume virgin slots or local returns.
** Bounded admissions must leave remote returns for the refill path. */
l_sinline LuaAllocBlock *luaM_reservelocal (LuaAllocPage *page) {
  LuaAllocBlock *head;
  if (page->virgin < page->capacity)
    head = luaMP_slotblock(page, page->virgin++);
  else {
    head = page->local;
    if (head == NULL) return NULL;
    page->local = head->block.link.next;
  }
  page->used++;
  return head;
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
