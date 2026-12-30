/* Heap targets, trigger runway and shared mutator-assist credit. */
#define lpacer_c
#define LUA_CORE
#include "lprefix.h"

#include "lpacer.h"
#include "lgc.h"
#include "lmem.h"
#include "lstate.h"

static l_mem add (l_mem a, l_mem b) {
  return b > MAX_LMEM - a ? MAX_LMEM : a + b;
}

static void deadline (global_State *g, int startup) {
  LuaGCPacer *p = &g->pacer;
  l_mem growth = p->goal > g->GCcyclelive ? p->goal - g->GCcyclelive : 0;
  /* Until the last mutator acknowledges the trace, new black allocations
  ** count towards the next live base. Reserve one eighth of the parallel
  ** window for startup overshoot. */
  if (startup && p->parallelism > 1) growth /= 8;
  else if (!startup && p->start - g->GCcyclelive > g->GCcyclelive &&
           __atomic_load_n(&p->hard, __ATOMIC_RELAXED) < add(p->goal, growth)) {
    /* A shortened startup deadline identifies a parallel window. If the
    ** last sweep reclaimed more than it kept, avoid accumulating a second
    ** window of garbage behind a late marker. Allow a quarter window or
    ** one live heap, without exceeding the ordinary margin. */
    l_mem margin = growth / 4;
    if (margin < g->GCcyclelive) margin = g->GCcyclelive;
    if (margin < growth) growth = margin;
  }
  __atomic_store_n(&p->hard, add(p->goal, growth), __ATOMIC_RELAXED);
}

/* Invert the work/allocated-byte parameter without a floating-point fast path. */
static l_mem runway (global_State *g, lu_mem work) {
  unsigned p = g->gcparams[LUA_GCPSTEPMUL];
  l_mem m = p & 15u;
  unsigned e = p >> 4;
  l_mem bytes = work > cast(lu_mem, MAX_LMEM) ? MAX_LMEM : cast(l_mem, work);
  if (e != 0) { m += 16; e--; }
  if (m == 0) return MAX_LMEM;
  if (e >= 7) return (bytes >> (e - 7)) / m;
  e = 7 - e;
  if (bytes / m > MAX_LMEM >> e) return MAX_LMEM;
  return add((bytes / m) << e, ((bytes % m) << e) / m);
}

/* Amortize repeated root scans when a small heap recycles most of its
** allocation interval. Allow two cohorts at the last observed turnover,
** capped by one worker's window and the allocator's empty-page reserve.
** Count the live base against the cap. A growing graph loses the extra
** allowance without carrying a high-water mark to later cycles. */
static l_mem recyclewindow (global_State *g, l_mem batch) {
  l_mem live = g->GCcyclelive;
  l_mem freed = g->pacer.start > live ? g->pacer.start - live : 0;
  l_mem limit = cast(l_mem, luaM_sparelimit(g));
  l_mem room;
  if (limit > 8 * batch) limit = 8 * batch;
  room = limit - live;
  if (freed <= batch || room <= 2 * batch) return 2 * batch;
  return freed > room / 2 ? room : 2 * freed;
}

static int intervalparam (global_State *g) {
  /* The selected Lua policy controls the allowance. Automatic nursery
  ** selection narrows the traced cohort while keeping the pause budget. */
  return luaC_kind(g) == KGC_GENMINOR && luaC_policy(g) == LUA_GCGEN
       ? LUA_GCPMINORMUL : LUA_GCPPAUSE;
}

static int atleastdefaultinterval (global_State *g, int param) {
  return g->gcparams[param] >= luaO_codeparam(param == LUA_GCPMINORMUL
                                            ? LUAI_GENMINORMUL : LUAI_GCPAUSE);
}

static l_mem parallelwindow (unsigned slots) {
  lu_mem workers = slots - 1;
  return workers > cast(lu_mem, MAX_LMEM) / (8 * LUA_GC_ASSIST_BYTES)
    ? MAX_LMEM : cast(l_mem, workers * (8 * LUA_GC_ASSIST_BYTES));
}

void luaP_idle (global_State *g) {
  LuaGCPacer *p = &g->pacer;
  int param = intervalparam(g);
  l_mem bytes = getgcbytes(g);
  l_mem window = 0, slack = 0;
  if (p->parallelism > 1) {
    window = parallelwindow(p->parallelism);
    /* Keep the first four mutators' allowance to amortize root scans.
    ** After a high-turnover cycle discount only the excess by a quarter.
    ** Start from the saturated window, even on a narrow l_mem. */
    if (p->parallelism > 4 && p->start - g->GCcyclelive > g->GCcyclelive)
      window -= window / 4 - parallelwindow(4) / 4;
  }
  /* A single mutator pays the same fixed cycle costs with or without a
  ** scheduler. Scale the minimum with the VM's page budget and respect
  ** shorter explicit intervals. */
  else if (p->parallelism == 1) {
    if (atleastdefaultinterval(g, param)) {
      size_t batch = g->allocation_page_target;
      if (batch > LUA_GC_ASSIST_BYTES) batch = LUA_GC_ASSIST_BYTES;
      window = recyclewindow(g, cast(l_mem, batch));
      if (window > 2 * cast(l_mem, batch)) slack = 2 * cast(l_mem, batch);
    }
  }
  if (window != 0 && g->gcparams[param] != 0) {
    l_mem minimum = add(g->GCcyclelive, window);
    if (p->goal < minimum)
      __atomic_store_n(&p->goal, minimum, __ATOMIC_RELAXED);
    else slack = 0;
  }
  __atomic_store_n(&p->sweep_slack, slack, __ATOMIC_RELAXED);
  l_mem headroom = runway(g, p->work);
  l_mem floor = g->GCcyclelive;
  l_mem available = p->goal > floor ? p->goal - floor : 0;
  /* Bound the trigger to 45/64 .. 61/64 of the growth allowance. Starting
  ** almost immediately after the last cycle keeps allocation black forever;
  ** starting at the goal leaves no ordinary concurrent runway. Compute the
  ** bounds from the adjusted allowance without overflowing. */
  l_mem minimum = (available / 64) * 3 + ((available % 64) * 3) / 64;
  l_mem maximum = (available / 64) * 19 + ((available % 64) * 19) / 64;
  if (p->work != 0) p->previous = p->work;
  if (headroom < minimum) headroom = minimum;
  if (headroom > maximum) headroom = maximum;
  l_mem trigger = p->goal - headroom;
  deadline(g, 1);
  __atomic_store_n(&g->GCstep, trigger > bytes ? trigger : bytes,
                   __ATOMIC_RELAXED);
  p->parallelism = 0;  /* the next completed cycle observes its own demand */
}

void luaP_finish (global_State *g) {
  int param = intervalparam(g);
  l_mem live = g->GCcyclelive;
  l_mem goal = param == LUA_GCPMINORMUL
             ? add(live, applygcparam(g, MINORMUL, g->GCmajorlive))
             : applygcparam(g, PAUSE, live);
  /* Only the swept cohort determines the next allowance. Allocations
  ** made after marking already consume it. */
  lua_assert(live >= 0);
  __atomic_store_n(&g->pacer.goal, goal, __ATOMIC_RELAXED);
  luaP_idle(g);
}

void luaP_init (global_State *g) {
  LuaGCPacer *p = &g->pacer;
  p->hard = p->start = 0;
  p->expected = p->work = p->previous = 0;
  p->nursery_slots = 0;
  p->nursery_scans = 0;
  p->nursery_spent = 0;
  p->parallelism = 0;
  p->sweep_mode = LUA_PACE_NET;
  p->goal = cast(l_mem, sizeof(global_State));
  luaP_idle(g);
}

void luaP_begin (global_State *g) {
  LuaGCPacer *p = &g->pacer;
  /* Set the completion deadline while the last cohort is still available. */
  deadline(g, 0);
  p->start = getgcbytes(g);
  p->sweep_mode = p->sweep_slack ? LUA_PACE_GROSS : LUA_PACE_NET;
  p->expected = cast(lu_mem, add(p->start, p->start));
  if (p->previous > p->expected) p->expected = p->previous;
  p->work = 0;
  __atomic_store_n(&p->nursery_spent, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&p->nursery_slots, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&p->nursery_scans, 0, __ATOMIC_RELAXED);
}

/* A full allocation quota can cross the soft goal before the first
** sweep assist. Estimate the remaining work from the previous cycle
** minus this trace. When it exceeds the trace itself, spread it across
** assists while there is reserve. Decide once, before workers can add
** sweep credit. Neither the goal nor the hard deadline moves. */
void luaP_minorsweep (global_State *g) {
  LuaGCPacer *p = &g->pacer;
  if (p->parallelism != 1 || p->sweep_slack != 0 ||
      !atleastdefaultinterval(g, intervalparam(g)) ||
      luaM_sparelimit(g) <= 2 * LUA_GC_ASSIST_BYTES)
    return;
  p->sweep_mode = LUA_PACE_GROSS;
  if (p->goal > p->start && p->goal - p->start < LUA_GC_ASSIST_BYTES &&
      p->work < p->previous && p->previous - p->work > p->work) {
    p->sweep_mode = LUA_PACE_EARLY;
    __atomic_store_n(&p->sweep_slack, 2 * LUA_GC_ASSIST_BYTES, __ATOMIC_RELAXED);
  }
}

void luaP_work (global_State *g, lu_mem work) {
  lu_mem current = __atomic_load_n(&g->pacer.work, __ATOMIC_RELAXED);
  lu_mem next;
  do {
    next = work > cast(lu_mem, MAX_LMEM) - current
      ? cast(lu_mem, MAX_LMEM) : current + work;
  } while (!__atomic_compare_exchange_n(&g->pacer.work, &current, next, 0,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

/* Spend shared allowance explicitly or from completed local churn. */
void luaP_spend (global_State *g, l_mem bytes) {
  l_mem step = __atomic_load_n(&g->GCstep, __ATOMIC_RELAXED);
  l_mem minimum, next;
  do {
    minimum = getgcbytes(g) - MAX_LMEM;
    next = step < minimum + bytes ? minimum : step - bytes;
  } while (!__atomic_compare_exchange_n(&g->GCstep, &step, next, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

/* The last stop may have seen only a serial initializer. Apply the same
** parallel window to private work as slots start contributing, capped
** at one live heap. Discount only the part above the current allowance.
** Never refund published work or extend the shared heap trigger. */
static l_mem nurserycredit (global_State *g, unsigned slots) {
  l_mem live, goal, window;
  if (slots < 2 || !atleastdefaultinterval(g, intervalparam(g))) return 0;
  live = __atomic_load_n(&g->GCcyclelive, __ATOMIC_RELAXED);
  goal = __atomic_load_n(&g->pacer.goal, __ATOMIC_RELAXED);
  window = parallelwindow(slots);
  if (window > live) window = live;
  return goal > live && goal - live < window ? window - (goal - live) : 0;
}

/* Private turnover is a progress signal for shared weak edges and
** finalizers. Pace it by the busiest slot since the last collection.
** Concurrent nurseries reclaim their own garbage, so adding their work
** would shorten the shared interval each time another slot joined.
** Shared growth and explicit GC requests retain their full charge. */
void luaP_nursery (lua_State *L, l_mem bytes) {
  global_State *g = G(L);
  LuaExecution *execution = luaX_execution(L);
  LuaAllocationCache *cache = execution != NULL ? execution->allocation_cache : NULL;
  if (cache != NULL && cache->global == g && cache->slot_pages != NULL) {
    LuaSlotAllocPages *slot = cache->slot_pages;
    uint64_t epoch = __atomic_load_n(&g->world.work_epoch, __ATOMIC_ACQUIRE);
    l_mem before, after, spent;
    if (slot->nursery_epoch != epoch) {
      slot->nursery_epoch = epoch;
      slot->nursery_spend = 0;
    }
    before = slot->nursery_spend;
    after = slot->nursery_spend = add(before, bytes);
    /* Publish on crossing a work quantum, under the current slot lease. */
    if (before / LUA_GC_ASSIST_BYTES == after / LUA_GC_ASSIST_BYTES) return;
    unsigned slots = before < LUA_GC_ASSIST_BYTES
      ? __atomic_add_fetch(&g->pacer.nursery_slots, 1, __ATOMIC_RELAXED)
      : __atomic_load_n(&g->pacer.nursery_slots, __ATOMIC_RELAXED);
    after -= nurserycredit(g, slots);
    spent = __atomic_load_n(&g->pacer.nursery_spent, __ATOMIC_RELAXED);
    do {
      if (spent >= after) return;
    } while (!__atomic_compare_exchange_n(&g->pacer.nursery_spent, &spent, after,
                                           0, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    bytes = after - spent;
  }
  luaP_spend(g, bytes);
}

static __attribute__((noinline)) lu_mem budget (lua_State *L, lu_mem requested, int sweeping) {
  global_State *g = G(L);
  LuaGCPacer *p = &g->pacer;
  l_mem bytes = getgcbytes(g);
  l_mem goal = __atomic_load_n(&p->goal, __ATOMIC_RELAXED);
  l_mem distance = goal > p->start ? goal - p->start : 0;
  l_mem debt = luaM_shareddebt(L);
  lu_mem done = __atomic_load_n(&p->work, __ATOMIC_RELAXED);
  lu_mem target;
  if (debt < 0) {
    lu_mem pending = cast(lu_mem, 0) - cast(lu_mem, debt);
    bytes = pending > cast(lu_mem, MAX_LMEM - bytes)
      ? MAX_LMEM : bytes + cast(l_mem, pending);
  }
  else bytes = debt < bytes ? bytes - debt : 0;
  /* A young page can return more bytes than the mutator allocated since
  ** the snapshot. Incremental hosts recycling private batches can also
  ** spend the entire next allocation interval in sweep if those returns
  ** cancel assists. Count snapshot returns toward allocation progress
  ** once local retirement starts. Pressure still uses net occupancy. */
  l_mem base = p->start;
  if (sweeping && (p->sweep_mode != LUA_PACE_NET ||
                   (luaC_kind(g) != KGC_GENMINOR &&
                    __atomic_load_n(&p->nursery_scans, __ATOMIC_RELAXED)))) {
    l_mem live = __atomic_load_n(&g->GCcyclelive, __ATOMIC_RELAXED);
    if (live < base) base = live;
  }
  if (distance != 0 && bytes <= base) return 0;
  if (distance == 0 || bytes - base >= distance) target = p->expected;
  else {
    /* Only the slow assist path computes the work/remaining-runway ratio.
    ** A wide intermediate prevents overflow and needs no hot-path atomics. */
    long double fraction = cast(long double, bytes - base) / distance;
    target = cast(lu_mem, fraction * p->expected);
  }
  if (target <= done) return 0;  /* other helpers already paid this allocation */
  /* A single sweep record can own a coroutine or a page of objects.
  ** Keep assists to one batch through the soft goal plus any recycling
  ** allowance. The caller still forces completion at the hard limit. */
  if (sweeping) {
    l_mem slack = __atomic_load_n(&p->sweep_slack, __ATOMIC_RELAXED);
    if (requested == 1 || bytes < add(goal, slack)) return 1;
  }
  target -= done;
  if (requested < LUA_GC_ASSIST_BYTES) requested = LUA_GC_ASSIST_BYTES;
  return target < requested ? target : requested;
}

lu_mem luaP_budget (lua_State *L, lu_mem requested) {
  return budget(L, requested, 0);
}

lu_mem luaP_sweepbudget (lua_State *L, lu_mem requested) {
  return budget(L, requested, 1);
}
