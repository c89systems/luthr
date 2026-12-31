/* Private allocation-page initialization. */
#define lmempage_c
#define LUA_CORE
#include "lprefix.h"

#include "lmempage.h"
#include "lstate.h"

/* Shared sweeping reads every header. On adoption the task already owns
** the prefix, including any recycled slots on its local list. Leaf pages
** keep the bump cursor for the remaining slots. */
void luaMP_initpage (lua_State *L, LuaAllocPage *page) {
  unsigned slot;
  int leaves = luaMP_leafmarks(page) != NULL;
  lua_assert(!completestate(G(L)) || luaW_iscollector(L) ||
    luaW_active(L->admission) != 0);
  UNUSED(L);
  lua_assert((cast(uintptr_t, page) & LUA_BLOCK_FLAGS) == 0);
  for (slot = page->virgin; slot < page->capacity; slot++) {
    LuaAllocBlock *block = luaMP_slotblock(page, slot);
    block->block.page = cast(uintptr_t, page);
    if (!leaves) {
      block->block.link.next = page->local;
      page->local = block;
    }
  }
  if (!leaves) page->virgin = page->capacity;
}

/* A block is strictly inside its page. Two byte offsets leave room for
** the count and the independent notification bit in one publication. */
_Static_assert(LUA_ALLOC_PAGE_MAX <= UINT16_MAX + 1u, "page offsets fit");

l_sinline LuaAllocBlock *atblock (LuaAllocPage *page, uint16_t offset) {
  return cast(LuaAllocBlock *, cast_charp(page) + offset);
}

l_sinline uint64_t blockoffset (LuaAllocPage *page, LuaAllocBlock *block) {
  uintptr_t offset = cast(uintptr_t, block) - cast(uintptr_t, page);
  lua_assert(offset != 0 && offset < LUA_ALLOC_PAGE_MAX);
  return offset;
}

l_sinline int collectreturns (LuaAllocPage *page, int single_attempt) {
  uint64_t old = __atomic_load_n(&page->remote, __ATOMIC_ACQUIRE);
  LuaAllocBlock *head, *tail;
  unsigned returned;
  for (;;) {
    if (!(old & ~LUA_PAGE_NOTIFIED)) return 0;
    if (__atomic_compare_exchange_n(&page->remote, &old,
          old & LUA_PAGE_NOTIFIED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) break;
    if (single_attempt) return 0;
  }
  head = atblock(page, cast(uint16_t, old));
  tail = atblock(page, cast(uint16_t, old >> 16));
  returned = cast_uint((old & ~LUA_PAGE_NOTIFIED) >> 32);
  lua_assert(page->used >= returned);
  page->used -= returned;
  tail->block.link.next = page->local;
  page->local = head;
  return 1;
}

void luaMP_collectpage (LuaAllocPage *page) {
  collectreturns(page, 0);
}

/* A bounded allocation can claim an already published batch. The page
** notice and its held block remain with the reclamation queue. */
int luaMP_trycollectpage (LuaAllocPage *page) {
  return collectreturns(page, 1);
}

/* A notification owns one return outside the page's remote list. That block
** remains counted as allocated, pinning the page until its notice is claimed.
** Publication is the producer's LAST page access, so a consumer can retire an
** empty page without joining every mutator or observing a half-done publisher.
*/
void luaMP_publish (global_State *g, LuaAllocPage *page) {
  LuaAllocPage *head = __atomic_load_n(&g->allocation_dirty, __ATOMIC_RELAXED);
  do { page->dirty_next = head; }
  while (!__atomic_compare_exchange_n(&g->allocation_dirty, &head, page, 0,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

void luaMP_notify (global_State *g, LuaAllocPage *page) {
  uint64_t old = __atomic_load_n(&page->remote, __ATOMIC_RELAXED);
  do {
    if (old & LUA_PAGE_NOTIFIED) return;
  } while (!__atomic_compare_exchange_n(&page->remote, &old,
              old | LUA_PAGE_NOTIFIED, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
  page->notified = NULL; /* an allocation/cache handoff, not a returned block */
  luaMP_publish(g, page);
}

l_sinline void returnblocks (global_State *g, LuaAllocPage *page,
                              LuaAllocBlock *first, LuaAllocBlock *last,
                              unsigned count) {
  LuaAllocBlock *rest = first == last ? NULL : first->block.link.next;
  uint64_t old = __atomic_load_n(&page->remote, __ATOMIC_RELAXED);
  for (;;) {
    int notify = !(old & LUA_PAGE_NOTIFIED);
    LuaAllocBlock *head = notify ? rest : first;
    uint64_t next = old | LUA_PAGE_NOTIFIED;
    if (head != NULL) {
      /* Prepend our list. Only an empty destination needs a new tail.
      ** The notification's held block stays outside the returned count. */
      uint16_t previous = cast(uint16_t, old);
      last->block.link.next = previous ? atblock(page, previous) : NULL;
      if (!previous) next |= blockoffset(page, last) << 16;
      next = (next & ~UINT64_C(0xffff)) | blockoffset(page, head);
      next += cast(uint64_t, count - notify) << 32;
    }
    if (__atomic_compare_exchange_n(&page->remote, &old, next, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      if (notify) {
        page->notified = first;
        luaMP_publish(g, page);
      }
      return;  /* publication is the last page access */
    }
  }
}

void luaMP_return (global_State *g, LuaAllocBlock *block) {
  returnblocks(g, luaMP_page(block), block, block, 1);
}

void luaMP_returnbatch (global_State *g, LuaAllocPage *page,
                        LuaAllocBlock *first, LuaAllocBlock *last,
                        unsigned count) {
  returnblocks(g, page, first, last, count);
}

void luaMP_resetnotice (LuaAllocPage *page) {
  /* Claim the held return before this reset. Later producers must publish a
  ** new notice BEFORE we collect returns, or their final return could be lost.
  ** The old held block, plus the pool/cache lease, pins this consumer's work. */
  __atomic_fetch_and(&page->remote, ~LUA_PAGE_NOTIFIED, __ATOMIC_ACQ_REL);
}
