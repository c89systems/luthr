/* Nursery retirement at bounded host returns. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"
#include "lgc.h"
#include "lmemlocal.h"
#include "lpacer.h"
#include "ltable.h"

/* A repeated host call can finish with no references into its construction
** list. Check the same roots as a local trace, rejecting the entire list
** if even one object requires tracing, a remote return or a backing free.
** Trace arming joins the stack ticket. While sweeping, only the current
** birth epoch is exempt and returns share the nursery scan quota. */
static __attribute__((noinline)) l_mem discardhost (lua_State *L) {
  global_State *g = G(L);
  uintptr_t birth;
  l_mem bytes = 0;
  GCObject *o;
  StkId slot;
  LuaAllocBlock *blocks[LUA_TRACE_BATCH];
  unsigned count = 0;
  if (L->nursery_tables + L->host_userdata > LUA_TRACE_BATCH ||
      L->nursery_pinned ||
      !luaE_inlinestack(L, L->stack.p) || L->openupval != NULL ||
      L->native_roots != NULL || L->sharing_roots != NULL ||
      L->task_root_count || L->stack_peer != NULL ||
      L->reclaiming || L->tbclist.p != L->stack.p ||
      luaC_tracing(L) || !gcrunning(g) ||
      luaC_hasfinalizers(g) || g->gcparams[LUA_GCPSTEPSIZE] == 0 ||
      g->gcparams[LUA_GCPSTEPMUL] == 0)
    return 0;
  birth = luaC_sweeping(L) ? luaMP_birth(g->sweep_plan.epoch) : 0;
  if (birth && __atomic_load_n(&g->pacer.nursery_scans, __ATOMIC_RELAXED) >=
                 LUA_NURSERY_SCANS_PER_CYCLE)
    return 0;
  for (slot = L->stack.p; slot < L->top.p; slot++)
    if (ttistable(s2v(slot)) || ttisfulluserdata(s2v(slot))) return 0;
  for (o = L->new_tables; o != NULL;) {
    LuaAllocBlock *block = cast(LuaAllocBlock *, o) - 1;
    uintptr_t header = luaMP_header(block);
    LuaAllocPage *page = luaMP_pageof(header);
    if (page == NULL || !(header & LUA_BLOCK_COLLECTABLE) ||
        count == LUA_TRACE_BATCH ||
        (birth && (header & LUA_BLOCK_BIRTH) != birth) ||
        page->pool >= LUA_ALLOC_BINS ||
        g->host_allocation.pages[page->pool] != page)
      return 0;
    if (o->tt == LUA_VUSERDATA) {
      Udata *u = gco2u(o);
      if (__atomic_load_n(&u->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L) ||
          u->nuvalue || u->metatable || tofinalize(o)) return 0;
      bytes += sizeudata(0, u->len);
    }
    else {
      Table *t = gco2t(o);
      if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L) ||
          luaC_tablestate(t) != L->nursery_epoch ||
          luaH_pooledsize(t) != sizeof(*t) + luaH_inlinebytes(t))
        return 0;
      bytes += sizeof(*t) + luaH_inlinebytes(t);
    }
    blocks[count++] = block;
    o = block->block.link.object;
  }
  if (birth && __atomic_fetch_add(&g->pacer.nursery_scans, 1, __ATOMIC_RELAXED) >=
                 LUA_NURSERY_SCANS_PER_CYCLE)
    return 0;
  /* A later safepoint can widen top. Clear stale registers before any
  ** slot becomes available to the next allocation. */
  for (slot = L->top.p; slot < L->stack_last.p + EXTRA_STACK; slot++)
    setnilvalue2s(slot);
  for (unsigned i = 0; i < count; ++i) {
    LuaAllocBlock *block = blocks[i];
    LuaAllocPage *page = luaMP_page(block);
    lua_assert(page->owner == &g->host_allocation && page->used != 0);
    __atomic_store_n(&block->block.page, cast(uintptr_t, page), __ATOMIC_RELAXED);
    block->block.link.next = page->local;
    page->local = block;
    if (--page->used == 0) luaMP_notify(g, page);
  }
  /* Charge turnover like the private nursery so weak references and
  ** finalizers still make progress on a constant-size shared heap. */
  if (!birth) luaP_spend(g, bytes / 16 + 1);
  return bytes;
}

/* Returns share one charge with any managed allocations still pending.
** A local batch starts inside the debt limit and flushes before exit. */
_Static_assert(LUA_TRACE_BATCH * LUA_ALLOC_MAX <= LUA_DEBT_BATCH,
               "bounded host returns fit in a single debt batch");

void luaC_finishhost (lua_State *L) {
  lua_assert(L->ci == &L->base_ci);
  if (L->host_cache == LUA_HOST_REUSED &&
      L->nursery_tables + L->host_userdata >= LUA_NURSERY_MIN_TABLES &&
      L->task_owner == NULL && L->native_depth == 0 &&
      luaC_kind(G(L)) == KGC_GENMINOR) {
    l_mem bytes = discardhost(L);
    /* On a miss all slots remain enrolled in shared sweep. Do not retry
    ** the same ineligible prefix at every subsequent call. */
    luaC_endconstruction(L);
    lua_assert(bytes >= 0 && bytes <= LUA_DEBT_BATCH);
    L->allocation_debt.batch.total += cast(int32_t, bytes);
    L->allocation_debt.batch.shared += cast(int32_t, bytes);
  }
  luaM_finishbounded(L);
}
