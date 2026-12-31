/* Stack and nursery retirement at bounded host returns. See lua.h for license. */
#define LUA_CORE
#include "lprefix.h"
#include "lgc.h"
#include "lmemlocal.h"
#include "lpacer.h"
#include "ltable.h"
#include "lapiindex.h"

/* A short-lived child can finish before it owes a marking assist.
** Give the host the same single-batch poll as a running VM, unless
** the normal allocation check already owes an assist. */
void luaC_pollhostthread (lua_State *L) {
  global_State *g = G(L);
  if (L == mainthread(g) && L->ci == &L->base_ci && !L->native_depth &&
      luaX_execution(L) == NULL && luaC_kind(g) == KGC_INC &&
      !luaC_needtraceassist(L) && luaC_defaultsteps(g))
    luaC_polltrace(L);
}

/* A host pop can withdraw the only pending publication. The constructor
** recorded that there was no predecessor. Its entry must still be the head,
** so no scanner has taken it and no newer publication links to it.
** Never follow the mutable directory links outside world.mutex. The gate
** excludes new owners. Require settled publication and no private storage
** so the sweeper can return a dead dormant stack directly to its page. */
static int trywithdraw (lua_State *L) {
  global_State *g = G(L);
  LuaParticipation *part = &L->participation;
  lua_assert(part->withdrawable && luaE_hostinline(L) && L->top.p == L->stack.p + 1);
  if (__atomic_load_n(&L->stack_gate.word, __ATOMIC_RELAXED) != LUA_GATE_STACK ||
      L->native_depth || L->status != LUA_OK ||
      L->host_cache || L->allocation || L->strcache || L->policy ||
      luaM_hasdebt(L) || L->openupval || L->call_blocks ||
      L->stack_peer || L->native_roots || L->sharing_roots || L->callback_owner ||
      L->reclaim_pages || L->storage_retired ||
      !luaE_inlinestack(L, L->stack.p) || luaC_taskrootbytes(L) ||
      __atomic_load_n(&L->publish_previous, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&L->task_owner, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&L->operation, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&L->operation_roots, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&L->owned_operations, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&g->world.reclaimers, __ATOMIC_ACQUIRE) ||
      luaX_nativecarrier(&L->stack_gate, __ATOMIC_ACQUIRE) ||
      luaC_retired(L) != NULL)
    return 0;
  return __atomic_compare_exchange_n(&g->world.incoming, &part, NULL, 0,
                                      __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

/* Only a full stack reservation can become dormant. Keep the general
** path responsible for stack growth, tracing and closing values. */
LUA_SCALAR_ENTRY void luaA_hostsettop (lua_State *L, int idx) {
  if (idx <= 0 && L->participation.withdrawable &&
      __atomic_load_n(&G(L)->world.incoming, __ATOMIC_RELAXED) == &L->participation) {
    uintptr_t owner = luaX_reservevalues(L);
    if (owner == LUA_VALUE_STACK && L->ci == &L->base_ci &&
        L->tbclist.p == L->stack.p &&
        (idx == 0 || L->top.p + luaA_relativediff(L, idx) == L->stack.p + 1)) {
      L->top.p = L->stack.p + 1;
      luaX_releaseto(L, LUA_GATE_STACK, trywithdraw(L) ? LUA_GATE_DORMANT : 0);
      return;
    }
    luaX_valueleave(L, owner);
  }
  luaA_settop(L, idx);
}

/* A bounded host call can finish with no references into its construction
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
      luaC_taskrootcount(L) || L->stack_peer != NULL ||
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

_Static_assert(LUA_TRACE_BATCH * LUA_ALLOC_MAX <= LUA_DEBT_BATCH,
               "bounded host returns fit in a single debt batch");

/* A first call returns its loan immediately. Amortize its root check over
** at least eight allocations. Reused stacks can accumulate a full batch. */
void luaC_finishhost (lua_State *L) {
  l_mem bytes = 0;
  unsigned minimum = L->host_cache == LUA_HOST_INITIAL
                   ? 8 : LUA_NURSERY_MIN_TABLES;
  lua_assert(L->ci == &L->base_ci);
  if (L->host_cache &&
      L->nursery_tables + L->host_userdata >= minimum &&
      L->task_owner == NULL && L->native_depth == 0 &&
      (L->host_cache == LUA_HOST_REUSED || luaC_kind(G(L)) == KGC_GENMINOR)) {
    bytes = discardhost(L);
    /* On a miss all slots remain enrolled in shared sweep. Do not retry
    ** the same ineligible prefix at every subsequent call. */
    luaC_endconstruction(L);
    lua_assert(bytes >= 0 && bytes <= LUA_DEBT_BATCH);
  }
  luaM_finishbounded(L, bytes);
}
