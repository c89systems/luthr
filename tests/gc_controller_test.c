#include <lapi.h>
#include <lauxlib.h>
#include <lgc.h>
#include <lmem.h>
#include <lmemlocal.h>
#include <lpacer.h>
#include <lstate.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define require(c)                                                             \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                  \
      abort();                                                                 \
    }                                                                          \
  } while (0)

static void controller(lua_State *L) {
  global_State *g = G(L);
  LuaGCPacer saved;
  l_mem cohort, debt, bytes;
  lua_lock(L);
  luaW_stop(L);
  saved = g->pacer;
  cohort = g->GCcyclelive;
  debt = luaE_getdebt(g);
  bytes = gettotalbytes(g) - g->GCretired;
  g->GCcyclelive = bytes;
  g->pacer.goal = bytes + 64 * 65536;
  g->pacer.work = 0;
  luaP_idle(g);
  require(g->GCstep > bytes && g->GCstep < g->pacer.goal);
  require(luaE_getdebt(g) == g->GCstep - bytes);
  luaP_work(g, MAX_LMEM);
  luaP_work(g, MAX_LMEM);
  require(g->pacer.work == (lu_mem)MAX_LMEM);
  luaP_idle(g);
  require(g->GCstep >= bytes + 45 * 65536);
  require(g->GCstep <= bytes + 61 * 65536);
  require(g->pacer.goal == bytes + 64 * 65536);
  g->pacer.parallelism = 8;
  g->pacer.goal = bytes;
  luaP_idle(g);
  require(g->pacer.goal == bytes + 7 * 512 * 1024);
  require(g->pacer.parallelism == 0);
  /* Before every participant has joined, allow one extra batch per
   * additional mutator. Once the snapshot is fixed, restore the margin. */
  require(luaP_debt(g) == 7 * 9 * LUA_GC_ASSIST_BYTES);
  luaP_begin(g);
  require(luaP_debt(g) == 7 * 16 * LUA_GC_ASSIST_BYTES);
  require(g->pacer.start == bytes && g->pacer.goal == bytes + 7 * 512 * 1024);
  /* The prior cohort only limits overshoot when garbage outnumbered
   * survivors. Check both sides of the live-heap floor and the cap. */
  for (int slots = 1; slots <= 3; slots += 2) {
    const l_mem unit = LUA_GC_ASSIST_BYTES;
    for (l_mem live = unit; live <= 32 * unit; live *= 2) {
      for (int extra = 0; extra <= 1; extra++) {
        l_mem margin = 16 * unit;
        g->GCcyclelive = live;
        g->pacer.start = 2 * live + extra;
        g->pacer.goal = live + 16 * unit;
        g->pacer.parallelism = slots;
        luaP_idle(g);
        require(g->pacer.hard == live + (slots > 1 ? 18 : 32) * unit);
        luaP_begin(g);
        if (slots > 1 && extra && live < margin)
          margin = live > 4 * unit ? live : 4 * unit;
        require(g->pacer.hard == live + 16 * unit + margin);
        require(g->pacer.goal == live + 16 * unit && g->pacer.start == bytes);
      }
    }
  }
  g->GCcyclelive = bytes;
  /* Check the turnover boundary and the transition from four to five
   * mutators. A larger host goal still wins over either minimum. */
  for (unsigned slots = 2; slots <= 12; slots++) {
    for (int extra = 0; extra <= 1; extra++) {
      l_mem batches =
          slots > 4 && extra ? 24 + (slots - 4) * 6 : (slots - 1) * 8;
      l_mem window = batches * LUA_GC_ASSIST_BYTES;
      g->pacer.start = 2 * bytes + extra;
      g->pacer.parallelism = slots;
      g->pacer.goal = bytes;
      luaP_idle(g);
      require(g->pacer.goal == bytes + window);
      require(g->pacer.hard == bytes + window + window / 8);
      g->pacer.parallelism = slots;
      g->pacer.goal = bytes + 2 * window;
      luaP_idle(g);
      require(g->pacer.goal == bytes + 2 * window);
    }
  }
  /* A later single-owner cycle need not retain a former parallel window. */
  g->pacer.goal = bytes;
  luaP_idle(g);
  require(g->GCstep == bytes && luaE_getdebt(g) == 0 && luaP_debt(g) == 0);
  g->pacer.goal = 0;
  {
    lu_byte pause = g->gcparams[LUA_GCPPAUSE];
    g->gcparams[LUA_GCPPAUSE] = 0;
    g->pacer.parallelism = 8;
    luaP_idle(g);
    require(g->pacer.goal == 0 && g->pacer.hard == 0);
    g->gcparams[LUA_GCPPAUSE] = pause;
  }
  luaP_idle(g);
  require(g->pacer.goal == 0 && g->GCstep == bytes && luaE_getdebt(g) == 0);
  g->pacer.goal = MAX_LMEM;
  luaP_begin(g);
  require(g->pacer.hard == MAX_LMEM && luaP_debt(g) == MAX_LMEM - bytes);
  require(g->pacer.start == bytes && g->pacer.expected == (lu_mem)MAX_LMEM);
  luaE_setdebt(g, MAX_LMEM);
  require(luaE_getdebt(g) == MAX_LMEM - bytes);
  luaE_setdebt(g, -MAX_LMEM);
  require(luaE_getdebt(g) == -MAX_LMEM);
  g->pacer.goal = bytes + 65536;
  g->pacer.expected = 65536;
  require(luaP_budget(L, 65536) == 0);
  L->allocation_debt.batch.total = -32768;
  L->allocation_debt.batch.shared = -16384;
  require(luaP_budget(L, 65536) == 16384);
  L->allocation_debt.batch.shared = -32768;
  require(luaP_budget(L, 65536) == 32768);
  luaP_work(g, 16384);
  require(luaP_budget(L, 65536) == 16384);
  luaP_work(g, 16384);
  require(luaP_budget(L, 65536) == 0);
  /* Pending local allocation cannot wrap a hard limit into negative space. */
  g->pacer.goal = MAX_LMEM;
  g->pacer.expected = MAX_LMEM;
  g->pacer.work = 0;
  __atomic_store_n(&g->GCused, MAX_LMEM - 16384, __ATOMIC_RELAXED);
  require(luaP_budget(L, MAX_LMEM) == (lu_mem)MAX_LMEM);
  L->allocation_debt.pending = 0;
  __atomic_store_n(&g->GCused, bytes, __ATOMIC_RELAXED);
  g->pacer = saved;
  g->GCcyclelive = cohort;
  luaE_setdebt(g, debt);
  luaW_start(L);
  lua_unlock(L);
}

static void *forward(void *ud, void *ptr, size_t old, size_t size) {
  return luaL_alloc(ud, ptr, old, size);
}

static void minor_assists(lua_State *L, int has_reserve) {
  global_State *g = G(L);
  LuaGCPacer *p = &g->pacer;
  const l_mem quota = LUA_GC_ASSIST_BYTES;
  l_mem used = getgcbytes(g);
  lu_byte setting = g->gcparams[LUA_GCPMINORMUL];
  p->start = used;
  p->goal = used + quota;
  p->hard = used + 4 * quota;
  p->sweep_slack = 0;
  p->expected = quota * 2;
  p->work = quota / 4;
  p->previous = quota;
  p->parallelism = 1;
  __atomic_store_n(&g->GCused, used + quota, __ATOMIC_RELAXED);
  /* Full runway, multiple mutators, shorter intervals and light sweeps
   * must each leave the full payment in force. */
  luaP_minorsweep(g);
  require(luaP_sweepbudget(L, quota) == (lu_mem)quota);
  p->goal--;
  p->parallelism = 2;
  luaP_minorsweep(g);
  require(luaP_sweepbudget(L, quota) == (lu_mem)quota);
  p->parallelism = 1;
  g->gcparams[LUA_GCPMINORMUL] = setting - 1;
  luaP_minorsweep(g);
  require(luaP_sweepbudget(L, quota) == (lu_mem)quota);
  g->gcparams[LUA_GCPMINORMUL] = setting;
  p->previous = 2 * p->work;
  luaP_minorsweep(g);
  require(luaP_sweepbudget(L, quota) == (lu_mem)quota);
  p->previous++;
  luaP_minorsweep(g);
  require(p->goal == used + quota - 1 && p->hard == used + 4 * quota);
  require(luaP_sweepbudget(L, quota) == (has_reserve ? 1 : (lu_mem)quota));
  luaP_work(g, quota / 2);
  require(luaP_sweepbudget(L, quota) == (has_reserve ? 1 : (lu_mem)quota));
  __atomic_store_n(&g->GCused, p->goal + 2 * quota, __ATOMIC_RELAXED);
  require(luaP_sweepbudget(L, quota) == (lu_mem)quota);
  __atomic_store_n(&g->GCused, p->hard, __ATOMIC_RELAXED);
  require(luaC_cyclepressure(L));
  __atomic_store_n(&g->GCused, used, __ATOMIC_RELAXED);

  /* At the default multiplier half a batch pays one work quota.
   * Exercise the host's actual publication boundary under the stop.
   * Early assists require enough allocator reserve. */
  require(!luaC_sweeping(L) && !luaM_hasdebt(L));
  lu_mem trace = L->trace_debt, assist = L->assist_debt;
  uint64_t epoch = L->assist_epoch;
  L->trace_debt = 0;
  luaM_chargehostthread(L, quota / 2);
  require(getgcbytes(g) == used && -luaM_shareddebt(L) == quota / 2);
  L->withdrawn_debt = 0;
  g->sweep_plan.active = 1;
  luaM_chargehostthread(L, quota / 2 - 1);
  require(!luaC_sweepdue(L) && getgcbytes(g) == used);
  luaM_chargehostthread(L, 1);
  require(luaC_sweepdue(L) == has_reserve);
  require(getgcbytes(g) == used + (has_reserve ? quota / 2 : 0));
  luaM_flushdebt(L);
  require(getgcbytes(g) == used + quota / 2 && L->trace_debt == (lu_mem)quota);
  g->sweep_plan.active = 0;
  g->GCused = used;
  L->trace_debt = trace;
  L->assist_debt = assist;
  L->assist_epoch = epoch;
}

/* A native callback can accrue local charges after leaving a batch with
 * the collector. Only their shared portions count toward the next step. */
static void bounded_allocation(lua_State *L) {
  global_State *g = G(L);
  l_mem used = getgcbytes(g);
  LuaAllocationDebt withdrawn = {0};
  require(!luaC_sweeping(L) && !g->gcstep_pending);
  require(!L->allocation_debt.pending && !L->withdrawn_debt);
  withdrawn.batch.total = -4096;
  withdrawn.batch.shared = -1024;
  L->withdrawn_debt = withdrawn.pending;
  luaM_chargebounded(L, 1024);
  luaM_chargelocal(L, 1024);
  luaM_privatebytes(L, 512);
  l_mem projected = used + 1024 + 2048 - 512;
  g->pacer.hard = projected + 1;
  g->GCstep = projected + 1;
  require(luaC_canallocate(L, 0) && !luaC_needstep(L));
  g->GCstep = projected;
  require(luaC_needstep(L) && !luaC_canallocate(L, 1));
  g->gcstep_pending = 1;
  require(!luaC_canallocate(L, 0) && luaC_canallocate(L, 1));
  g->pacer.hard = projected;
  require(luaC_cyclepressure(L) && !luaC_canallocate(L, 1));
  g->GCstep = MAX_LMEM;
  require(!luaC_needstep(L) && !luaC_canallocate(L, 0));
  /* Even a pending step cannot excuse pressure at the counter limit. */
  g->pacer.hard = MAX_LMEM;
  g->GCused = MAX_LMEM - 1;
  require(luaC_cyclepressure(L) && !luaC_canallocate(L, 1));
  g->GCused = used;
  g->gcstep_pending = 0;
  L->withdrawn_debt = 0;
  L->allocation_debt.pending = 0;
}

static void single_owner(lua_State *L, int minor) {
  global_State *g = G(L);
  int param = minor ? LUA_GCPMINORMUL : LUA_GCPPAUSE;
  lua_gc(L, minor ? LUA_GCGEN : LUA_GCINC);
  lua_lock(L);
  luaW_stop(L);
  LuaGCPacer saved = g->pacer;
  l_mem step = g->GCstep;
  l_mem live = g->GCcyclelive;
  size_t page = g->allocation_page_target;
  lu_byte setting = g->gcparams[param];
  require(setting > 1);
  for (size_t batch = LUA_GC_ASSIST_BYTES; batch >= 4096; batch /= 4) {
    g->allocation_page_target = batch;
    l_mem reserve = (l_mem)luaM_sparelimit(g);
    for (int shorter = 0; shorter <= 1; shorter++) {
      g->gcparams[param] = setting - shorter;
      for (int reclaimed = 0; reclaimed <= 5; reclaimed++) {
        l_mem unit = (l_mem)batch;
        g->GCcyclelive = unit;
        g->pacer.start = (1 + reclaimed) * unit;
        g->pacer.goal = unit;
        g->pacer.parallelism = 1;
        luaP_idle(g);
        l_mem growth = shorter ? 0 : 2 * unit;
        if (!shorter && reclaimed > 1 && reserve > 3 * unit) {
          growth = reclaimed >= 4 ? 7 * unit : 2 * reclaimed * unit;
          if (growth > reserve - unit)
            growth = reserve - unit;
        }
        require(g->pacer.goal == unit + growth);
        require(g->pacer.hard == unit + 2 * growth);
        require(g->pacer.parallelism == 0);
      }
    }
  }
  g->gcparams[param] = setting;
  g->allocation_page_target = LUA_GC_ASSIST_BYTES;
  int has_reserve = luaM_sparelimit(g) > 2 * LUA_GC_ASSIST_BYTES;
  g->GCcyclelive = getgcbytes(g);
  g->pacer.start = g->GCcyclelive + 2 * LUA_GC_ASSIST_BYTES;
  g->pacer.goal = g->GCcyclelive;
  g->pacer.parallelism = 1;
  luaP_idle(g);
  luaP_begin(g);
  /* One batch freed more than the mutator allocated. Only a VM with
   * extra reserve should keep paying for outstanding page work. */
  g->pacer.expected = 65536;
  g->GCcyclelive -= 1024;
  require(luaP_sweepbudget(L, 65536) == (has_reserve ? 1 : 0));
  require(luaP_budget(L, 65536) == 0);
  g->GCcyclelive += 1024;
  l_mem used = getgcbytes(g);
  __atomic_store_n(&g->GCused, g->pacer.goal, __ATOMIC_RELAXED);
  require(luaP_sweepbudget(L, 65536) == (has_reserve ? 1 : g->pacer.expected));
  __atomic_store_n(&g->GCused, g->pacer.goal + 2 * LUA_GC_ASSIST_BYTES,
                   __ATOMIC_RELAXED);
  require(luaP_sweepbudget(L, 65536) == 65536);
  __atomic_store_n(&g->GCused, used, __ATOMIC_RELAXED);
  /* Sustained survival restores the original two-batch minimum. */
  g->pacer.goal = g->GCcyclelive;
  g->pacer.parallelism = 1;
  luaP_idle(g);
  require(g->pacer.goal == used + 2 * LUA_GC_ASSIST_BYTES);
  if (minor)
    minor_assists(L, has_reserve);
  bounded_allocation(L);
  g->GCcyclelive = live;
  g->pacer = saved;
  g->GCstep = step;
  g->gcparams[param] = setting;
  g->allocation_page_target = page;
  luaW_start(L);
  lua_unlock(L);
}

/* Start from a serial collection and introduce a second busy slot. */
static void private_turnover(lua_State *L) {
  global_State *g = G(L);
  NativeStackContext native = *luaE_getnativestackcontext(), *previous;
  LuaExecution execution = {0};
  LuaAllocationCache cache = {0};
  LuaSlotAllocPages first = {0}, second = {0};
  const l_mem unit = LUA_GC_ASSIST_BYTES;
  lua_gc(L, LUA_GCGEN);
  native.execution = &execution;
  execution.allocation_cache = &cache;
  cache.global = g;
  for (int shorter = 0; shorter <= 1; shorter++) {
    lua_gc(L, LUA_GCCOLLECT);
    previous = luaE_setnativestackcontext(&native);
    lua_lock(L);
    LuaGCPacer saved = g->pacer;
    l_mem live = g->GCcyclelive, step = g->GCstep;
    g->GCcyclelive = 6 * unit;
    g->pacer.goal = 8 * unit;
    g->gcparams[LUA_GCPMINORMUL] -= shorter;
    luaE_setdebt(g, 2 * unit);
    cache.slot_pages = &first;
    luaP_nursery(L, unit);
    require(luaE_getdebt(g) == unit);
    luaP_spend(g, 1);
    cache.slot_pages = &second;
    luaP_nursery(L, 2 * unit);
    require(luaE_getdebt(g) == (shorter ? -1 : unit - 1));
    /* The allowance is capped at the live base even with two slots.
     * More private work must eventually trigger a shared step. */
    luaP_nursery(L, 4 * unit);
    require(luaE_getdebt(g) == (shorter ? -4 * unit - 1 : -1));
    require(g->pacer.hard == saved.hard && g->pacer.goal == 8 * unit);
    g->gcparams[LUA_GCPMINORMUL] += shorter;
    g->GCstep = step;
    g->pacer = saved;
    g->GCcyclelive = live;
    lua_unlock(L);
    luaE_setnativestackcontext(previous);
  }
}

static l_mem reported_bytes(lua_State *L) {
  l_mem kb = lua_gc(L, LUA_GCCOUNT);
  return kb * 1024 + lua_gc(L, LUA_GCCOUNTB);
}

/* Transferring an allocation between owners changes the shared pacing
 * charge. The public memory count changes only on allocation and free. */
static void transfers(lua_State *L, l_mem bytes) {
  l_mem before = reported_bytes(L);
  l_mem shared = getgcbytes(G(L));
  lua_lock(L);
  void *block = luaM_alloccontrol(L, bytes);
  require(block != NULL);
  luaM_privatebytes(L, bytes);
  lua_unlock(L);
  require(reported_bytes(L) == before + bytes && getgcbytes(G(L)) == shared);

  lua_lock(L);
  luaM_privatebytes(L, -bytes);
  lua_unlock(L);
  require(reported_bytes(L) == before + bytes &&
          getgcbytes(G(L)) == shared + bytes);

  lua_lock(L);
  luaW_stop(L);
  luaM_retire_(L, block, bytes);
  luaW_start(L);
  lua_unlock(L);
  require(reported_bytes(L) == before + bytes && getgcbytes(G(L)) == shared);

  lua_lock(L);
  luaM_free_(L, block, bytes);
  lua_unlock(L);
  require(reported_bytes(L) == before && getgcbytes(G(L)) == shared);
}

/* A batch can release private storage, allocate shared storage and return
 * a retired block together. Only the shared allocation affects pacing. */
static void mixed_charges(lua_State *L) {
  enum { local = 721, retired = 307, shared = 1021 };
  global_State *g = G(L);
  l_mem before = reported_bytes(L);
  l_mem paced = getgcbytes(g), live = getlivebytes(g);
  lua_lock(L);
  void *a = luaM_alloccontrol(L, local);
  void *b = luaM_alloccontrol(L, retired);
  require(a != NULL && b != NULL);
  luaM_privatebytes(L, local);
  luaW_stop(L);
  luaM_retire_(L, b, retired);
  luaW_start(L);
  lua_unlock(L);
  require(reported_bytes(L) == before + local + retired);
  require(getlivebytes(g) == live + local && getgcbytes(g) == paced);

  lua_lock(L);
  void *c = luaM_alloccontrol(L, shared);
  require(c != NULL);
  luaM_freeprivate_(L, a, local);
  luaM_free_(L, b, retired);
  lua_unlock(L);
  require(reported_bytes(L) == before + shared);
  require(getlivebytes(g) == live + shared && getgcbytes(g) == paced + shared);

  lua_lock(L);
  luaM_free_(L, c, shared);
  lua_unlock(L);
  require(reported_bytes(L) == before && getgcbytes(g) == paced);
}

static void publication(lua_State *L, const char *kind) {
  lua_State *peer = lua_newthread(L);
  void *first, *second = NULL;
  l_mem before, allowance;
  lua_lock(L);
  before = gettotalbytes(G(L));
  allowance = luaP_debt(G(L));
  lua_unlock(L);
  if (strcmp(kind, "pair") == 0) {
    luaX_lockpair(L, peer);
    first = luaM_alloccontrol(L, 1024);
    second = luaM_alloccontrol(peer, 2048);
    require(first != NULL && second != NULL);
    require(luaM_shareddebt(L) == -1024 && luaM_shareddebt(peer) == -2048);
    luaX_unlockpair(L, peer);
    require(peer->allocation_debt.pending == 0);
  } else {
    lua_lock(L);
    first = luaM_alloccontrol(L, 1024);
    require(first != NULL && luaM_shareddebt(L) == -1024);
    if (strcmp(kind, "withdrawal") == 0) {
      require(pthread_mutex_lock(&G(L)->world.mutex) == 0);
      luaW_deactivate(L);
      require(L->allocation_debt.pending == 0 &&
              gettotalbytes(G(L)) == before + 1024);
      luaW_resume(L);
      require(pthread_mutex_unlock(&G(L)->world.mutex) == 0);
    } else
      require(strcmp(kind, "gate") == 0);
    lua_unlock(L);
  }
  require(L->allocation_debt.pending == 0);
  require(gettotalbytes(G(L)) == before + (second != NULL ? 3072 : 1024));
  require(luaP_debt(G(L)) == allowance - (second != NULL ? 3072 : 1024));
  lua_lock(L);
  luaM_free_(L, first, 1024);
  if (second != NULL)
    luaM_free_(L, second, 2048);
  lua_unlock(L);
  require(gettotalbytes(G(L)) == before);
  require(luaP_debt(G(L)) == allowance);
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  require(argc == 2 && L != NULL);
  lua_gc(L, LUA_GCSTOP);
  if (strcmp(argv[1], "controller") == 0)
    controller(L);
  else if (strcmp(argv[1], "private_turnover") == 0)
    private_turnover(L);
  else if (strcmp(argv[1], "transfers") == 0) {
    transfers(L, 513);
    transfers(L, LUA_DEBT_BATCH + 1);
    mixed_charges(L);
  } else if (strcmp(argv[1], "single_incremental") == 0 ||
             strcmp(argv[1], "single_generational") == 0) {
    int minor = strcmp(argv[1], "single_generational") == 0;
    single_owner(L, minor);
    lua_State *other = lua_newstate(forward, NULL, 0);
    require(other != NULL);
    lua_gc(other, LUA_GCSTOP);
    single_owner(other, minor);
    lua_close(other);
  } else
    publication(L, argv[1]);
  lua_close(L);
  return 0;
}
