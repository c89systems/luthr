#include "private/bytecode.h"
#include "private/minor_step.h"

#include <laccess.h>
#include <lapi.h>
#include <lauxlib.h>
#include <ldo.h>
#include <lgc.h>
#include <lmem.h>
#include <lstate.h>
#include <ltable.h>
#include <lualib.h>
#include <luthr/tasks.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum step_mode {
  AUTOMATIC,
  EXPLICIT,
  STOPPED,
  FULL,
  SWEEP_PRESSURE,
  SWEEP_CREDIT,
  SWEEP_SLICE,
  SWEEP_POLL_PRESSURE
};
static unsigned unavailable_batches, scan_batches, sweep_batches;
static unsigned stops;
static __thread unsigned interrupt_assist;
static lua_State *host_driver;
static void *nursery_backing;
static LuaAllocBlock *nursery_slot;
static lua_State *nursery_peer;

void __real_luaM_free_(lua_State *, void *, size_t);
void __wrap_luaM_free_(lua_State *L, void *block, size_t size) {
  if (nursery_backing != NULL && block == nursery_backing) {
    LuaWorldScope scope;
    nursery_backing = NULL;
    require(!(luaMP_header(nursery_slot) & LUA_BLOCK_COLLECTABLE));
    /* Run a collector with the nursery owner withdrawn, as an allocator
     * wait can do while its dead tables still have backing to return. */
    scope = luaW_detach(L);
    require(lua_gc(nursery_peer, LUA_GCCOLLECT) == 0);
    luaW_attach(L, scope);
  }
  __real_luaM_free_(L, block, size);
}

lu_mem __real_luaC_sweepbatch(lua_State *, unsigned, int);
lu_mem __wrap_luaC_sweepbatch(lua_State *L, unsigned limit, int complete) {
  sweep_batches++;
  return __real_luaC_sweepbatch(L, limit, complete);
}
void __real_luaW_stop(lua_State *);
void __wrap_luaW_stop(lua_State *L) {
  stops += L->world_depth == 0;
  __real_luaW_stop(L);
}
void __real_luaQ_poll(lua_State *);
void __wrap_luaQ_poll(lua_State *L) {
  if (interrupt_assist && luaC_ingc(L)) {
    interrupt_assist = 0;
    luaD_throw(L, LUA_ERRRUN);
  }
  __real_luaQ_poll(L);
}
lu_mem __real_luaC_tracebatch(lua_State *, unsigned);
lu_mem __wrap_luaC_tracebatch(lua_State *L, unsigned limit) {
  /* Observe the host's own slice even if an idle worker is already awake. */
  if (host_driver != NULL && L != host_driver)
    return 0;
  if (unavailable_batches != 0) {
    unavailable_batches--;
    return 0; /* The shared work may already be claimed by another scanner. */
  }
  scan_batches++;
  return __real_luaC_tracebatch(L, limit);
}
static void *release_string(void *context, void *pointer, size_t old,
                            size_t size) {
  unsigned *freed = context;
  require(size == 0 && old == 65);
  (*freed)++;
  free(pointer);
  return NULL;
}

static l_mem progress(l_mem debt, enum step_mode mode) {
  lua_State *L = luaL_newstate();
  l_mem reclaimed;
  unsigned i, length = 0, freed = 0;
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  require(luaL_loadstring(L, "local head; for i=1,10000 do "
                             "head={next=head} end; return head") == LUA_OK);
  require(lua_pcall(L, 0, 1, 0) == LUA_OK);
  for (i = 0; i < 5000; i++) {
    char *text = malloc(65);
    require(text != NULL);
    memset(text, 'x', 64);
    text[64] = '\0';
    lua_pushexternalstring(L, text, 64, release_string, &freed);
    lua_pop(L, 1);
  }
  /* A newest live object lets sweeping reach the garbage through a stable
   * interior cursor, rather than retiring the whole dead head while entering
   * the sweep phase. The long chain remains a separate graph safety check. */
  lua_newtable(L);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 64);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPMUL, 100);
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCSTEP, (size_t)0);
  require(freed == 0);
  if (mode == FULL)
    lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 0);
  lua_lock(L);
  /* This fixture measures sweep pacing independently of marking slices. */
  luaC_waittrace(L);
  require(G(L)->gcstate == GCSswpallgc);
  luaE_setdebt(G(L), debt);
  if (mode == SWEEP_SLICE) {
    unsigned before = sweep_batches;
    LuaGCPacer *p = &G(L)->pacer;
    p->start = 0;
    p->goal = getgcbytes(G(L)) + LUA_GC_ASSIST_BYTES;
    p->hard = MAX_LMEM;
    p->expected = MAX_LMEM;
    p->work = 0;
    L->trace_debt = 2 * LUA_GC_ASSIST_BYTES;
    luaC_checkGC(L);
    require(luaC_sweeping(L) && sweep_batches == before + 1);
    require(L->trace_debt >= LUA_GC_ASSIST_BYTES);
    before = sweep_batches;
    /* A fresh allocator has no individual work quota. With less than an
     * allocation batch left it should still spread the sweep over calls,
     * but only after hitting the soft target and exhausting shared credit. */
    luaM_flushdebt(L);
    L->trace_debt = 0;
    p->hard = getgcbytes(G(L)) + LUA_GC_ASSIST_BYTES / 2;
    p->goal = p->hard;
    luaC_checkGC(L);
    require(sweep_batches == before);
    p->goal = getgcbytes(G(L));
    p->expected = p->work;
    luaC_checkGC(L);
    require(sweep_batches == before);
    p->expected = MAX_LMEM;
    luaC_checkGC(L);
    require(luaC_sweeping(L) && sweep_batches == before + 1);
    before = sweep_batches;
    p->hard = MAX_LMEM;
    p->goal = getgcbytes(G(L));
    L->trace_debt = 2 * LUA_GC_ASSIST_BYTES;
    luaC_checkGC(L);
    require(sweep_batches > before + 1);
  } else if (mode == SWEEP_CREDIT) {
    unsigned before = sweep_batches;
    /* Other helpers paid the proportional work at this allocation point.
     * Work-quota debt must not bypass the shared credit on the next check. */
    G(L)->pacer.goal = G(L)->pacer.start;
    G(L)->pacer.expected = G(L)->pacer.work;
    __atomic_store_n(&G(L)->pacer.hard, MAX_LMEM, __ATOMIC_RELAXED);
    L->trace_debt = LUA_GC_ASSIST_BYTES;
    luaC_checkGC(L);
    require(L->trace_debt == 0 && sweep_batches == before);
    luaC_checkGC(L);
    require(luaC_sweeping(L) && sweep_batches == before);
  } else if (mode == SWEEP_PRESSURE || mode == SWEEP_POLL_PRESSURE) {
    __atomic_store_n(&G(L)->pacer.hard, 0, __ATOMIC_RELAXED);
    L->trace_debt = 0;
    if (mode == SWEEP_POLL_PRESSURE) {
      luaC_pollsweep(L);
      require(luaC_sweeping(L)); /* nonallocating workers owe a bounded slice */
    } else {
      luaC_checkGC(L);
      require(!luaC_sweeping(L));
    }
  } else if (mode == EXPLICIT) {
    lua_unlock(L);
    lua_gc(L, LUA_GCSTEP, (size_t)8192);
    lua_lock(L);
  } else
    luaC_step(L);
  if (mode == FULL)
    require(G(L)->gcstate == GCSpause);
  reclaimed = (l_mem)freed;
  lua_unlock(L);
  lua_gc(L, LUA_GCCOLLECT);
  lua_pop(L, 1); /* newest live anchor */
  while (lua_istable(L, -1)) {
    lua_getfield(L, -1, "next");
    lua_remove(L, -2);
    length++;
  }
  require(length == 10000 && lua_isnil(L, -1));
  lua_close(L);
  return reclaimed;
}

enum { FINALIZERS = 512 };
static unsigned remaining;
static lua_State *peer;

static void *collect_peer(void *argument) {
  require(lua_gc(argument, LUA_GCCOLLECT) == 0);
  return NULL;
}

static int finalize_slice(lua_State *L) {
  unsigned *id = lua_touserdata(L, 1);
  require(id != NULL && *id == remaining && remaining != 0);
  remaining--;
  if (peer != NULL && remaining == FINALIZERS - 1) {
    pthread_t thread;
    /* A callback cannot request its own collection. Another execution
     * can finish the interrupted cycle before the original slice returns. */
    require(lua_gc(L, LUA_GCCOLLECT) == -1);
    require(pthread_create(&thread, NULL, collect_peer, peer) == 0);
    require(pthread_join(thread, NULL) == 0);
    require(remaining == 0);
  }
  return 0;
}

static void finalizer_slices(int nested) {
  lua_State *L = luaL_newstate();
  unsigned i, before, calls = 0;
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 64);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPMUL, 100);
  lua_newtable(L);
  lua_pushcfunction(L, finalize_slice);
  lua_setfield(L, 1, "__gc");
  remaining = FINALIZERS;
  peer = nested ? lua_newthread(L) : NULL;
  for (i = 1; i <= FINALIZERS; i++) {
    unsigned *id = lua_newuserdatauv(L, sizeof(*id), 0);
    *id = i;
    lua_pushvalue(L, 1);
    lua_setmetatable(L, -2);
    lua_pop(L, 1);
  }
  lua_gc(L, LUA_GCRESTART);
  lua_lock(L);
  luaE_setdebt(G(L), 0);
  luaC_step(L);
  luaC_waittrace(L);
  luaC_waitsweep(L);
  require(luaC_state(G(L)) == GCScallfin && remaining == FINALIZERS);
  before = stops;
  while (remaining != 0) {
    unsigned prior = remaining;
    luaE_setdebt(G(L), 0);
    luaC_step(L);
    calls++;
    require(remaining < prior && !luaW_ownsheap(L) && !luaC_ingc(L));
    require(L->world_depth == 0 && !G(L)->gcstep_pending);
  }
  require(luaC_state(G(L)) == GCSpause && !luaC_hasfinalizers(G(L)));
  if (!nested)
    require(calls > 1 && stops == before);
  lua_unlock(L);
  lua_close(L);
}

static void interrupted_assist(lua_State *L, void *unused) {
  (void)unused;
  L->assist_epoch = G(L)->world.work_epoch;
  L->trace_debt = MAX_LMEM;
  interrupt_assist = 1;
  luaC_assisttrace(L);
  require(0);
}

/* These fixtures need an unfinished young cycle with no automatic helpers.
 * A public basic young step now completes the minor collection. */
static void start_stopped_trace(lua_State *L) {
  require(G(L)->gcstp == GCSTPUSR && !luaC_tracing(L) && !luaC_sweeping(L));
  G(L)->gcstp = 0; /* The fixture owns the only carrier. */
  luaE_setdebt(G(L), 0);
  luaC_step(L);
  G(L)->gcstp = GCSTPUSR;
}

/* A long live chain leaves more work than a single slice can cover.
 * Observe the credit earned before any subsequent allocation assist. */
static lu_mem initial_mark(enum step_mode mode, int parameter, int value,
                           unsigned host_batches) {
  lua_State *L = luaL_newstate();
  lu_mem work;
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  require(luaL_dostring(L, "local head; for i=1,3000 do "
                           "head={head} end; return head") == LUA_OK);
  if (value)
    lua_gc(L, LUA_GCPARAM, parameter, value);
  if (mode != STOPPED)
    lua_gc(L, LUA_GCRESTART);
  if (mode == EXPLICIT || mode == STOPPED)
    require(lua_gc(L, LUA_GCSTEP, (size_t)0) == 0);
  lua_lock(L);
  if (mode == AUTOMATIC) {
    luaE_setdebt(G(L), 0);
    luaC_step(L);
  }
  require(luaC_tracing(L) && !luaW_stopped(&G(L)->world));
  work = G(L)->pacer.work;
  require(work > 0);
  /* The chain was built with GC stopped. Isolate the next poll from
   * forced completion at the hard limit. */
  G(L)->pacer.hard = MAX_LMEM;
  lua_unlock(L);
  /* The first child can leave before it owes a full allocation assist.
   * Check progress on the existing graph before the child does any work. */
  unsigned before = scan_batches;
  lua_State *child = lua_newthread(L);
  require(lua_tothread(L, -1) == child);
  require(scan_batches == before + host_batches);
  if (host_batches)
    require(G(L)->pacer.work > work);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_istable(L, -1));
  lua_close(L);
  return work;
}

static void automatic_step(lua_State *L, void *unused) {
  (void)unused;
  luaE_setdebt(G(L), 0);
  luaC_step(L);
}

enum host_slice { COMPACT, SMALL_STEP, INTERRUPTED, BATCH_LIMIT, LARGE_HEAP };

static void host_mark(enum host_slice kind, unsigned slots) {
  unsigned length = kind == LARGE_HEAP    ? 16000
                    : kind == BATCH_LIMIT ? 3200
                                          : 1200;
  lua_State *L = luaL_newstate();
  luthr_lua_scheduler_config config = {0};
  luthr_lua_scheduler *scheduler = NULL;
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  host_driver = L;
  if (slots) {
    config.parallelism = slots;
    require(luthr_lua_scheduler_new(L, &config, &scheduler) ==
            LUTHR_LUA_RUNTIME_OK);
  }
  lua_createtable(L, (int)length, 0);
  for (unsigned i = 1; i <= length; ++i) {
    lua_createtable(L, 1, 0);
    lua_pushinteger(L, i);
    lua_rawseti(L, -2, 1);
    lua_rawseti(L, -2, i);
  }
  lua_gc(L, LUA_GCCOLLECT);
  if (kind == SMALL_STEP)
    lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 4096);
  lua_gc(L, LUA_GCRESTART);
  lua_lock(L);
  scan_batches = 0;
  if (kind == INTERRUPTED) {
    interrupt_assist = 1;
    require(luaD_rawrunprotected(L, automatic_step, NULL) == LUA_ERRRUN);
    require(!luaC_ingc(L) && L->native_depth == 0 && luaC_tracing(L));
  } else {
    automatic_step(L, NULL);
    if (kind == SMALL_STEP)
      require(luaC_tracing(L) && G(L)->pacer.work < LUA_GC_ASSIST_BYTES);
    else if (kind == BATCH_LIMIT)
      require(luaC_tracing(L) && scan_batches == 32 && luaC_workerready(G(L)));
    else if (kind == LARGE_HEAP)
      require(luaC_tracing(L) && scan_batches < 32 && luaC_workerready(G(L)));
    else
      require(!luaC_tracing(L) && scan_batches > 1);
  }
  require(!luaW_stopped(&G(L)->world));
  lua_unlock(L);
  lua_gc(L, LUA_GCCOLLECT);
  for (unsigned i = 1; i <= length; ++i) {
    require(lua_rawgeti(L, 1, i) == LUA_TTABLE);
    require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == (lua_Integer)i);
    lua_pop(L, 2);
  }
  if (scheduler)
    require(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
  host_driver = NULL;
  lua_close(L);
}

static void bounded_marking(const char *kind) {
  lua_State *L = luaL_newstate();
  unsigned length = 0, steps = 0;
  int generational = strstr(kind, "generational") != NULL;
  int idle = strncmp(kind, "idle_", 5) == 0;
  int pressure = strncmp(kind, "pressure_", 9) == 0;
  int unavailable = strncmp(kind, "unavailable_", 12) == 0;
  int stopped = strncmp(kind, "stopped_", 8) == 0;
  int unwind = strncmp(kind, "unwind_", 7) == 0;
  require(L != NULL);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  require(luaL_loadstring(L, "local head; for i=1,50000 do "
                             "head={next=head} end; return head") == LUA_OK);
  require(lua_pcall(L, 0, 1, 0) == LUA_OK);
  require(luaL_loadstring(L, "local sum=0; for i=1,2000000 do "
                             "sum=sum+i end; return sum") == LUA_OK);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 64);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPMUL, 100);
  if (!stopped)
    lua_gc(L, LUA_GCRESTART);
  lua_lock(L);
  G(L)->pacer.goal = MAX_LMEM; /* Isolate slice budgeting from heap pressure. */
  if (stopped && generational)
    start_stopped_trace(L);
  else if (stopped) {
    lua_unlock(L);
    require(lua_gc(L, LUA_GCSTEP, (size_t)0) >= 0);
    lua_lock(L);
  } else {
    unsigned before = stops;
    luaE_setdebt(G(L), 0);
    luaC_step(L); /* A normal request returns with its job unfinished. */
    require(stops == before);
  }
  require(luaC_tracing(L));
  require(!luaW_stopped(&G(L)->world) && L->world_depth == 0);
  require(G(L)->trace_busy == 0);
  /* The synthetic debt below represents allocation through the soft target.
   * Keep the independent hard guard at MAX_LMEM to test bounded slices. */
  G(L)->pacer.goal = G(L)->pacer.start;
  if (unwind) {
    unsigned before;
    require(luaD_rawrunprotected(L, interrupted_assist, NULL) == LUA_ERRRUN);
    require(!luaC_ingc(L) && L->native_depth == 0 && luaC_tracing(L));
    before = scan_batches;
    L->trace_debt = LUA_GC_ASSIST_BYTES;
    luaC_assisttrace(L);
    require(scan_batches > before);
  }
  lua_unlock(L);
  if (pressure) {
    lua_lock(L);
    /* Even a worker which has not allocated a full debt batch must help when
     * the shared allocation runway is spent. No stale epoch may bypass it. */
    __atomic_store_n(&G(L)->pacer.hard, 0, __ATOMIC_RELAXED);
    L->assist_epoch = G(L)->world.work_epoch - 1;
    L->trace_debt = 0;
    luaC_assisttrace(L);
    require(!luaC_tracing(L));
    lua_unlock(L);
  } else if (!idle && !stopped) {
    /* Subsequent allocation assistance also relinquishes application capacity.
     * No coroutine owns the continuation of the original request. */
    while (luaC_tracing(L)) {
      lua_lock(L);
      L->assist_epoch = G(L)->world.work_epoch;
      L->assist_debt = LUA_GC_ASSIST_BYTES;
      L->trace_debt = LUA_GC_ASSIST_BYTES;
      if (unavailable && steps == 0)
        unavailable_batches = 1;
      luaC_assisttrace(L);
      if (unavailable && steps == 0)
        require(L->trace_debt == LUA_GC_ASSIST_BYTES);
      require(!luaW_stopped(&G(L)->world) && G(L)->trace_busy == 0);
      lua_unlock(L);
      require(++steps < 10000);
    }
    require(steps > 1);
  }
  /* This loop neither allocates nor calls C. Existing VM safepoints must
   * finish marking instead of leaving a dormant collection behind. */
  scan_batches = 0;
  require(lua_pcall(L, 0, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == (lua_Integer)2000001000000LL);
  if (stopped) {
    /* A step requested with automatic GC stopped must not silently restart
     * collection through either VM polling or an allocation assist. */
    require(luaC_tracing(L) && scan_batches == 0 && !gcrunning(G(L)));
    lua_gc(L, LUA_GCCOLLECT);
  }
  require(!luaC_tracing(L));
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  while (lua_istable(L, -1)) {
    lua_getfield(L, -1, "next");
    lua_remove(L, -2);
    length++;
  }
  require(length == 50000 && lua_isnil(L, -1));
  lua_close(L);
}

/* A stop must find an unfinished host batch even when its only objects
 * occupy existing page slots. The stack can continue building its result. */
static void stop_host_batch(lua_State *collector, lua_State *child) {
  if (!luaE_hostinline(child))
    return;
  lua_lock(collector);
  luaW_stop(collector);
  luaW_start(collector);
  lua_unlock(collector);
  lua_createtable(child, 1, 0);
  unsigned char *data = lua_newuserdatauv(child, 32, 0);
  *data = 42;
  require(child->new_tables && luaM_shareddebt(child) < 0);
  lua_lock(collector);
  luaW_stop(collector);
  require(!child->new_tables && luaM_shareddebt(child) == 0);
  luaW_start(collector);
  lua_unlock(collector);
  lua_rawseti(child, -2, 1);
}

static void sweep_growth(void) {
  enum { CONTROL_BYTES = 65536 };
  lua_State *L = luaL_newstate();
  LuaGCFrame frame;
  void *during_mark, *after_mark;
  lua_State *parent = L, *child;
  char text[96] = {0};
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  require(luaL_loadstring(L, "local head; for i=1,10000 do "
                             "head={next=head} end; "
                             "for i=1,1000 do local t={i} end; "
                             "return head,{}") == LUA_OK);
  require(lua_pcall(L, 0, 2, 0) == LUA_OK);
  /* A second coroutine starts a trace while both the main stack and
   * the host cache borrower are outside Lua. Prime the size classes
   * before the restart, which also settles earlier allocation batches. */
  child = lua_newthread(parent);
  L = lua_newthread(parent);
  lua_createtable(child, 1, 0);
  lua_newuserdatauv(child, 32, 0);
  lua_pushlstring(child, text, sizeof(text));
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 64);
  lua_gc(L, LUA_GCRESTART);
  lua_lock(L);
  G(L)->pacer.goal = MAX_LMEM;
  G(L)->pacer.hard = MAX_LMEM;
  luaE_setdebt(G(L), CONTROL_BYTES);
  lua_unlock(L);
  stop_host_batch(L, child);
  int record = lua_gettop(child);
  for (int i = 0; i < 4; i++) {
    lua_newthread(parent);
    lua_createtable(child, 1, 0);
    lua_newuserdatauv(child, 32, 0);
    text[0] = (char)(i + 1);
    lua_pushlstring(child, text, sizeof(text));
  }
  if (luaE_hostinline(child)) {
    require(luaM_shareddebt(parent) < 0);
    require(luaM_shareddebt(child) < 0);
  }
  lua_lock(L);
  luaE_setdebt(G(L), 0);
  luaC_step(L);
  require(luaC_tracing(L));
  require(luaM_shareddebt(parent) == 0 && luaM_shareddebt(child) == 0);
  require(G(L)->pacer.start == getgcbytes(G(L)));
  during_mark = luaM_alloccontrol(L, CONTROL_BYTES);
  require(during_mark != NULL);
  luaC_waittrace(L);
  require(G(L)->gcstate == GCSswpallgc);
  after_mark = luaM_alloccontrol(L, CONTROL_BYTES);
  require(after_mark != NULL);
  luaW_stop(L);
  luaC_entergc(L, &frame);
  luaC_waitsweep(L);
  require(G(L)->gcstate == GCSpause);
  /* Both allocations happened after this cohort began. They remain charged,
   * but neither grants the next pause an unverified survival allowance. */
  require(gettotalbytes(G(L)) - G(L)->GCretired ==
          G(L)->GCcyclelive + 2 * CONTROL_BYTES);
  require(G(L)->pacer.goal == applygcparam(G(L), PAUSE, G(L)->GCcyclelive));
  luaC_leavegc(L, &frame);
  luaW_start(L);
  luaC_reclaim(L);
  luaM_free_(L, during_mark, CONTROL_BYTES);
  luaM_free_(L, after_mark, CONTROL_BYTES);
  lua_unlock(L);
  if (luaE_hostinline(child)) {
    require(lua_rawgeti(child, record, 1) == LUA_TUSERDATA);
    require(*(unsigned char *)lua_touserdata(child, -1) == 42);
  }
  lua_close(parent);
}

static unsigned page_releases, watched_bin;
static size_t released_bytes;

void __real_luaM_releasepage(lua_State *, LuaAllocPage *, l_mem);
void __wrap_luaM_releasepage(lua_State *L, LuaAllocPage *page, l_mem bytes) {
  if (page->pool == watched_bin) {
    __atomic_fetch_add(&page_releases, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&released_bytes, page->bytes, __ATOMIC_RELAXED);
  }
  __real_luaM_releasepage(L, page, bytes);
}

/* A full page can mix userdata layouts and tables in one size class.
 * The prefix must be charged exactly once, including when a live slot
 * prevents releasing the page as a unit. */
static void young_payload_pages(int mixed) {
  lua_State *L = luaL_newstate();
  require(L != NULL);
  lua_gc(L, LUA_GCGEN);
  lua_gc(L, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
  lua_createtable(L, 1, 7);
  LuaAllocPage *page =
      luaMP_page((const LuaAllocBlock *)lua_topointer(L, 1) - 1);
  require(page && page->blockbytes > udatamemoffset(1) + 8);
  watched_bin = page->pool;
  size_t width = page->blockbytes;
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  lua_lock(L);
  luaM_flushdebt(L);
  l_mem before = gettotalbytes(G(L));
  lua_unlock(L);
  for (int i = 0; i < 2048; ++i) {
    if (mixed && i % 17 == 16)
      lua_createtable(L, 1, 7);
    else {
      int values = i % 2;
      size_t size = width - udatamemoffset(values) - values;
      int *data = lua_newuserdatauv(L, size, values);
      *data = i;
      if (i == 513) {
        lua_pushinteger(L, 47);
        require(lua_setiuservalue(L, -2, 1));
        continue;
      }
    }
    lua_pop(L, 1);
  }
  __atomic_store_n(&page_releases, 0, __ATOMIC_RELAXED);
  lua_lock(L);
  start_stopped_trace(L);
  luaC_waittrace(L);
  luaC_waitsweep(L);
  luaM_flushdebt(L);
  require(__atomic_load_n(&page_releases, __ATOMIC_RELAXED) != 0);
  require(gettotalbytes(G(L)) == before + (l_mem)width - 1);
  lua_unlock(L);
  require(*(int *)lua_touserdata(L, 2) == 513);
  require(lua_getiuservalue(L, 2, 1) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 47);
  lua_close(L);
}

/* Keep a root and a dead slot at each end of the page. A new allocation
 * between claims must survive even if pressure changes the range size. */
static void young_page_ranges(int extra, int pressure, int early) {
  lua_State *L = luaL_newstate();
  LuaAllocBlock *dead[2] = {NULL, NULL};
  LuaAllocPage *page = NULL;
  require(L != NULL);
  lua_gc(L, LUA_GCGEN);
  lua_gc(L, LUA_GCSTOP);
  lua_gc(L, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
  int rooted[2] = {0, 0};
  lua_pushnil(L);
  lua_pushnil(L);
  for (unsigned i = 0; i < 4096 && !(dead[0] && dead[1]); i++) {
    int *value = lua_newuserdatauv(L, 32, 0);
    LuaAllocBlock *block =
        (LuaAllocBlock *)((char *)value - udatamemoffset(0)) - 1;
    LuaAllocPage *current = luaMP_page(block);
    require(current != NULL);
    if (current->capacity > (extra ? 6u : 3u) * LUA_TRACE_BATCH) {
      require(!page || page == current);
      page = current;
      unsigned slot = luaMP_slotindex(page, block);
      int side = slot >= page->capacity / 2;
      if (slot < page->capacity / 4 || slot >= 3 * page->capacity / 4) {
        if (!rooted[side]) {
          *value = 41 + side;
          lua_copy(L, -1, 1 + side);
          rooted[side] = 1;
        } else
          dead[side] = block;
      }
    }
    lua_pop(L, 1);
  }
  require(dead[0] && dead[1]);
  lua_lock(L);
  start_stopped_trace(L);
  luaC_waittrace(L);
  LuaSweepPlan *plan = &G(L)->sweep_plan;
  if (extra) {
    G(L)->pacer.sweep_slack = 2 * LUA_GC_ASSIST_BYTES;
    G(L)->pacer.hard = MAX_LMEM;
  }
  if (early) {
    /* With little runway, local nursery scans need not prevent
     * splitting a large page. Keep them charged for all claims. */
    G(L)->pacer.sweep_mode = LUA_PACE_EARLY;
    G(L)->pacer.nursery_scans = 1;
  }
  unsigned batches = 0;
  lu_mem start = 0;
  while (plan->pending.objects.partial != page) {
    require(luaC_sweeping(L) && plan->phase == SWEEP_OBJECTS &&
            ++batches < 128);
    start = plan->scanned;
    luaC_sweepbatch(L, LUA_TRACE_BATCH, 0);
  }
  lu_mem before = plan->scanned;
  require(before > start && page->state == LUA_PAGE_SWEEPING);
  require(!(luaMP_header(dead[0]) & LUA_BLOCK_COLLECTABLE));
  require(luaMP_header(dead[1]) & LUA_BLOCK_COLLECTABLE);
  lua_unlock(L);
  int *born = lua_newuserdatauv(L, 32, 0);
  *born = 43;
  GCObject *object = (GCObject *)((char *)born - udatamemoffset(0));
  require(luaMP_page((LuaAllocBlock *)object - 1) == page);
  lua_lock(L);
  if (extra && !pressure) {
    /* A third range is still outstanding. The new slot must survive
     * both this middle range and the final handoff without slack. */
    luaC_sweepbatch(L, LUA_TRACE_BATCH, 0);
    require(plan->scanned > before && plan->scanned - start < page->bytes);
    require(plan->pending.objects.partial == page &&
            page->state == LUA_PAGE_SWEEPING);
    require(luaMP_header(dead[1]) & LUA_BLOCK_COLLECTABLE);
    before = plan->scanned;
  }
  /* The first range returned more than the allocation between claims.
   * Without any extra sweep allowance, an allocator that owes work must
   * still advance the final range. Net occupancy limits it to one batch. */
  luaM_flushdebt(L);
  LuaGCPacer *p = &G(L)->pacer;
  require(getgcbytes(G(L)) < p->start && getgcbytes(G(L)) > G(L)->GCcyclelive);
  p->sweep_slack = 0;
  p->goal = p->start + 1;
  p->hard = MAX_LMEM;
  p->expected = p->work + 2 * LUA_GC_ASSIST_BYTES;
  L->trace_debt = 2 * LUA_GC_ASSIST_BYTES;
  if (pressure) {
    /* A hard deadline should finish the suffix in one claim. */
    p->hard = 0;
    luaC_sweepbatch(L, LUA_TRACE_BATCH, 0);
    p->hard = MAX_LMEM;
  } else {
    G(L)->gcstp = 0;
    luaC_checkGC(L);
    G(L)->gcstp = GCSTPUSR;
  }
  require(plan->scanned > before && plan->scanned - start == page->bytes);
  require(!(luaMP_header(dead[1]) & LUA_BLOCK_COLLECTABLE));
  require(page->state == LUA_PAGE_OPEN && getage(object) == G_NEW);
  luaC_waitsweep(L);
  lua_unlock(L);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= 3; i++)
    require(*(int *)lua_touserdata(L, i) == 40 + i);
  lua_close(L);
}

/* A step may finish the page it claimed, even when that page is
 * larger than the requested work. It must not drain the entire pool. */
static void sweep_page_steps(void) {
  enum { BUDGET = 16384, TABLES = 8192 };
  lua_State *L = luaL_newstate();
  unsigned steps = 0;
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, BUDGET);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPMUL, 100);
  lua_pushinteger(L, 71);
  for (int i = 0; i < TABLES; i++) {
    lua_createtable(L, 2, 0);
    if (i == 0) {
      const void *t = lua_topointer(L, -1);
      watched_bin = luaMP_page((const LuaAllocBlock *)t - 1)->pool;
    }
    lua_pop(L, 1);
  }
  require(lua_gc(L, LUA_GCSTEP, (size_t)0) == 0);
  lua_lock(L);
  luaC_waittrace(L);
  require(luaC_sweeping(L));
  lua_unlock(L);
  __atomic_store_n(&released_bytes, 0, __ATOMIC_RELAXED);
  while (luaC_sweeping(L)) {
    size_t before = __atomic_load_n(&released_bytes, __ATOMIC_RELAXED);
    require(++steps < TABLES);
    require(lua_gc(L, LUA_GCSTEP, (size_t)0) >= 0);
    require(__atomic_load_n(&released_bytes, __ATOMIC_RELAXED) - before <=
            BUDGET + LUA_ALLOC_PAGE_MAX);
  }
  require(__atomic_load_n(&released_bytes, __ATOMIC_RELAXED) >
          2 * LUA_ALLOC_PAGE_MAX);
  require(lua_tointeger(L, 1) == 71 && !lua_gc(L, LUA_GCISRUNNING));
  lua_close(L);
}

/* Fill dedicated pages, then leave both a live neighbour and whole
 * pages of dead tables. A resized array or hash must be freed separately. */
static void sweep_bare_pages(int grow) {
  lua_State *L = luaL_newstate();
  require(L != NULL);
  lua_gc(L, LUA_GCSTOP);
  lua_createtable(L, 1, 0);
  lua_pushinteger(L, 83);
  lua_rawseti(L, 1, 1);
  watched_bin = LUA_ALLOC_TABLE_POOL;
  __atomic_store_n(&page_releases, 0, __ATOMIC_RELAXED);
  for (int i = 0; i < 2048; ++i) {
    lua_createtable(L, 1, 0);
    lua_pushinteger(L, i);
    lua_rawseti(L, -2, 1);
    if (grow && i % 3 != 0) {
      lua_pushinteger(L, i);
      if (i % 3 == 1)
        lua_rawseti(L, -2, 2);
      else
        lua_setfield(L, -2, "extra");
    }
    lua_pop(L, 1);
  }
  lua_gc(L, LUA_GCCOLLECT);
  require(__atomic_load_n(&page_releases, __ATOMIC_RELAXED) != 0);
  require(lua_rawgeti(L, 1, 1) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 83);
  lua_close(L);
}

static void sweep_pooled(int separate_parts) {
  enum { SMALL_TABLES = 512, LARGE_ARRAY = 2048 };
  lua_State *L = luaL_newstate();
  global_State *g;
  LuaGCFrame frame;
  l_mem before;
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  lua_createtable(L, 2, 0);
  lua_pushinteger(L, 47);
  lua_rawseti(L, 1, 2);
  for (unsigned i = 0; i < SMALL_TABLES; i++) {
    lua_createtable(L, separate_parts ? 0 : 2, 0);
    if (separate_parts) {
      Table *table = (Table *)lua_topointer(L, -1);
      lua_lock(L);
      luaH_resize(L, table, 2, 2);
      require(luaH_pooledsize(table) > sizeof(Table) + table->inline_bytes);
      lua_unlock(L);
    }
    if (i == 0) {
      const void *table = lua_topointer(L, -1);
      watched_bin = luaMP_page((const LuaAllocBlock *)table - 1)->pool;
    }
    lua_pop(L, 1);
  }
  lua_createtable(L, LARGE_ARRAY, 0);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCRESTART);

  lua_lock(L);
  g = G(L);
  g->pacer.goal = MAX_LMEM;
  luaE_setdebt(g, 0);
  luaC_step(L);
  luaC_waittrace(L);
  require(luaC_sweeping(L));
  luaW_stop(L);
  luaC_entergc(L, &frame);
  before = gettotalbytes(g);
  luaC_waitsweep(L);
  require(__atomic_load_n(&page_releases, __ATOMIC_RELAXED) != 0);
  require(before - gettotalbytes(g) >= SMALL_TABLES * (l_mem)sizeof(Table));
  require(g->GCretired >= LARGE_ARRAY * (l_mem)sizeof(Value));
  require(gettotalbytes(g) - g->GCretired == g->GCcyclelive);
  luaC_leavegc(L, &frame);
  luaW_start(L);
  luaC_reclaim(L);
  lua_unlock(L);

  require(lua_rawgeti(L, 1, 2) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 47);
  lua_close(L);
}

struct closing_heap {
  size_t live;
  unsigned deny, failures, finalized, completed;
};

static void *closing_allocate(void *context, void *pointer, size_t old,
                              size_t size) {
  struct closing_heap *heap = context;
  void *replacement;
  if (pointer == NULL)
    old = 0;
  require(heap->live >= old);
  if (size >= 65536 && heap->deny) {
    heap->deny--;
    heap->failures++;
    return NULL;
  }
  if (size == 0) {
    free(pointer);
    heap->live -= old;
    return NULL;
  }
  replacement = realloc(pointer, size);
  if (replacement != NULL)
    heap->live = heap->live - old + size;
  return replacement;
}

static int closing_finalize(lua_State *L) {
  void *context;
  struct closing_heap *heap;
  lua_getallocf(L, &context);
  heap = context;
  require(heap->finalized++ == 0 && !luaC_tracing(L));
  /* Closing still owes an allocation retry when a finalizer needs memory.
   * This bypasses pooled free slots and deterministically fails once. */
  require(lua_newuserdatauv(L, 65536, 0) != NULL);
  heap->completed++;
  lua_pop(L, 1);
  return 0;
}

static void closing_pressure(const char *kind) {
  struct closing_heap heap = {0};
  lua_State *L = lua_newstate(closing_allocate, &heap, 0);
  int pending = strstr(kind, "pending") != NULL;
  require(L != NULL);
  lua_gc(L, strstr(kind, "generational") != NULL ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  lua_newuserdatauv(L, 0, 0);
  lua_newtable(L);
  lua_pushcfunction(L, closing_finalize);
  lua_setfield(L, -2, "__gc");
  lua_setmetatable(L, -2);
  if (pending) {
    require(luaL_loadstring(L, "local head; for i=1,10000 do "
                               "head={head} end; return head") == LUA_OK);
    require(lua_pcall(L, 0, 1, 0) == LUA_OK);
    lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 64);
    lua_gc(L, LUA_GCRESTART);
    lua_lock(L);
    G(L)->pacer.goal = MAX_LMEM;
    luaE_setdebt(G(L), 0);
    luaC_step(L);
    require(luaC_tracing(L));
    lua_unlock(L);
  }
  heap.deny = 1;
  lua_close(L);
  require(heap.failures == 1 && heap.finalized == 1 && heap.completed == 1 &&
          heap.live == 0);
}

/* Black allocations made during marking have not survived a tracing cycle.
 * They spend its allowance; they cannot also enlarge the next live base. */
static void born_black(int generational) {
  lua_State *L = luaL_newstate();
  size_t birth;
  require(L != NULL);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  require(luaL_loadstring(L, "local head; for i=1,10000 do "
                             "head={next=head} end; return head") == LUA_OK);
  require(lua_pcall(L, 0, 1, 0) == LUA_OK);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 64);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPMUL, 100);
  lua_gc(L, LUA_GCRESTART);
  lua_lock(L);
  luaE_setdebt(G(L), 0);
  luaC_step(L);
  require(luaC_tracing(L));
  birth = (size_t)gettotalbytes(G(L)) * 4;
  require(birth < 32 * 1024 * 1024);
  /* The public GC-control API finishes marking before changing options. This
   * fixture keeps that same job open while temporarily suppressing assists. */
  luaW_stop(L);
  G(L)->gcstp = GCSTPUSR;
  luaW_start(L);
  lua_unlock(L);
  require(lua_newuserdatauv(L, birth, 0) != NULL);
  lua_pop(L, 1);
  lua_lock(L);
  require(luaC_tracing(L));
  luaW_stop(L);
  luaC_waittrace(L);
  luaC_waitsweep(L);
  if (G(L)->gckind != KGC_GENMINOR)
    luaC_runtilstate(L, GCSpause, 1);
  luaW_start(L);
  require(!luaC_tracing(L) && !luaC_sweeping(L));
  /* No new growth allowance remains while these untraced bytes are live. */
  require(G(L)->pacer.goal < (l_mem)gettotalbytes(G(L)) - G(L)->GCretired);
  lua_unlock(L);
  lua_close(L);
}

static void persistent_storage(int generational, int refresh) {
  enum { CONTROL_BYTES = 1024 * 1024 };
  lua_State *L = luaL_newstate();
  void *control, *extra = NULL;
  unsigned freed = 0;
  char *text;
  require(L != NULL);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  lua_lock(L);
  control = luaM_alloccontrol(L, CONTROL_BYTES);
  require(control != NULL);
  memset(control, 0xa5, CONTROL_BYTES);
  lua_unlock(L);
  require(luaL_loadstring(L, "for i=1,500 do local t={i,i+1} end") == LUA_OK);
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_gc(L, LUA_GCCOUNT) >= CONTROL_BYTES / 1024);
  if (refresh) {
    l_mem before, spent;
    lua_lock(L);
    luaM_flushdebt(L);
    before = luaE_getdebt(G(L));
    extra = luaM_alloccontrol(L, 65536);
    require(extra != NULL);
    luaM_flushdebt(L);
    spent = luaE_getdebt(G(L));
    require(spent == before - 65536 && spent > 0);
    /* A late physical completion must preserve the outstanding allocation
     * liability rather than treating these new bytes as a fresh baseline. */
    luaC_finishreclaim(L);
    require(luaE_getdebt(G(L)) == spent);
    lua_unlock(L);
  }
  text = malloc(65);
  require(text != NULL);
  memset(text, 'x', 64);
  text[64] = '\0';
  lua_pushexternalstring(L, text, 64, release_string, &freed);
  lua_pop(L, 1);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  /* This bounded amount of allocation fits the live heap's allowance, even
   * when most live storage belongs to runtime records rather than GC objects.
   */
  require(freed == 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(freed == 1);
  lua_lock(L);
  require(((unsigned char *)control)[CONTROL_BYTES - 1] == 0xa5);
  luaM_free_(L, control, CONTROL_BYTES);
  if (extra != NULL)
    luaM_free_(L, extra, 65536);
  lua_unlock(L);
  lua_close(L);
}

static void borrowed_storage(int generational) {
  static const char prefix[] = "local payload=[[";
  static const char suffix[] =
      "]]; local function add(x) return x+40 end; return add(2),payload";
  enum { PAYLOAD_SIZE = 4097 };
  char source[sizeof(prefix) - 1 + PAYLOAD_SIZE + sizeof(suffix) - 1];
  struct test_chunk image = {0};
  lua_State *L = luaL_newstate();
  unsigned pass;
  require(L != NULL);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  memcpy(source, prefix, sizeof(prefix) - 1);
  memset(source + sizeof(prefix) - 1, 'a', PAYLOAD_SIZE);
  memcpy(source + sizeof(prefix) - 1 + PAYLOAD_SIZE, suffix,
         sizeof(suffix) - 1);
  require(luaL_loadbuffer(L, source, sizeof(source), "=borrowed") == LUA_OK);
  require(lua_dump(L, write_chunk, &image, 0) == 0);
  lua_pop(L, 1);
  map_chunk(&image);
  for (pass = 0; pass < 2; pass++) {
    const char *payload;
    size_t len;
    load_chunk(L, &image, "=borrowed");
    lua_lock(L);
    require(clLvalue(s2v(L->top.p - 1))->p->flag & PF_FIXED);
    lua_unlock(L);
    require(lua_pcall(L, 0, 2, 0) == LUA_OK);
    require(lua_tointeger(L, -2) == 42);
    payload = lua_tolstring(L, -1, &len);
    require(payload != NULL && len == PAYLOAD_SIZE && len < image.size);
    require((uintptr_t)payload >= (uintptr_t)image.mapping &&
            (uintptr_t)payload - (uintptr_t)image.mapping <= image.size - len);
    require(memcmp(payload, source + sizeof(prefix) - 1, len) == 0);
    lua_pop(L, 2);
    lua_gc(L, LUA_GCCOLLECT);
    require(G(L)->GCretired == 0);
    /* Reloading the same read-only mapping also proves that retirement did
     * not treat its borrowed code/debug arrays as allocator-owned buffers. */
    require(memcmp(image.mapping, image.bytes, image.size) == 0);
  }
  lua_close(L);
  free_chunk(&image);
}

static void young_cycle(lua_State *L) {
  require(minor_step(L) == 0);
  require(lua_gc(L, LUA_GCISRUNNING) == 0);
}

/* Marking can promote a parent before a subsequent store installs a child
 * allocated outside the sweep cohort. The next minor must retain that edge.
 */
static void cohort_promotion(void) {
  lua_State *L = luaL_newstate();
  GCObject *parent, *control, *child;
  require(L != NULL);
  lua_gc(L, LUA_GCGEN);
  lua_gc(L, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 64);
  lua_gc(L, LUA_GCSTOP);
  require(luaL_dostring(L, "return {}") == LUA_OK);
  parent = (GCObject *)lua_topointer(L, -1);
  lua_setglobal(L, "parent");
  require(luaL_dostring(L, "return {}") == LUA_OK);
  control = (GCObject *)lua_topointer(L, -1);
  lua_setglobal(L, "control");
  lua_newtable(L);
  lua_newtable(L);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  lua_setmetatable(L, -2);
  lua_setglobal(L, "weak_parent");
  young_cycle(L);
  require(getage(parent) == G_SURVIVAL);
  lua_lock(L);
  start_stopped_trace(L);
  luaC_waittrace(L);
  require(luaC_sweeping(L) && getage(parent) == G_OLD && !isgray(parent));
  require(getage(control) == G_OLD && !isgray(control));
  lua_unlock(L);
  lua_getglobal(L, "parent");
  lua_newtable(L);
  child = (GCObject *)lua_topointer(L, -1);
  lua_pushinteger(L, 42);
  lua_setfield(L, -2, "value");
  lua_setfield(L, -2, "child");
  lua_pop(L, 1);
  require(lua_getglobal(L, "weak_parent") == LUA_TTABLE);
  lua_newtable(L);
  lua_setfield(L, -2, "child");
  lua_pop(L, 1);
  lua_lock(L);
  luaC_waitsweep(L);
  require(getage(parent) == G_TOUCHED1 && isgray(parent));
  require(getage(control) == G_OLD && !isgray(control));
  require(getage(child) == G_NEW);
  lua_unlock(L);
  young_cycle(L);
  require(getage(child) == G_SURVIVAL);
  require(lua_getglobal(L, "weak_parent") == LUA_TTABLE);
  require(lua_getfield(L, -1, "child") == LUA_TNIL);
  lua_pop(L, 2);
  young_cycle(L);
  require(lua_getglobal(L, "parent") == LUA_TTABLE);
  require(lua_getfield(L, -1, "child") == LUA_TTABLE);
  require(lua_getfield(L, -1, "value") == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 42);
  require(getage(parent) == G_OLD && !isgray(parent));
  lua_close(L);
}

static void marking_edges(void) {
  lua_State *L = luaL_newstate();
  GCObject *parent;
  unsigned i;
  require(L != NULL);
  lua_gc(L, LUA_GCGEN);
  lua_gc(L, LUA_GCPARAM, LUA_GCPMINORMAJOR, 0);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPSIZE, 64);
  lua_gc(L, LUA_GCSTOP);
  lua_newtable(L);
  parent = (GCObject *)lua_topointer(L, -1);
  lua_setglobal(L, "parent");
  for (i = 0; i < 4; i++)
    young_cycle(L);
  require(getage(parent) == G_OLD && !isgray(parent));
  /* Leave enough young graph work to test writes both before and after this
   * owner is scanned, in the same collection. No automatic slices can race
   * the fixture's explicitly chosen publication points. */
  require(luaL_loadstring(L, "local h; for i=1,10000 do h={h} end; keep=h") ==
          LUA_OK);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  lua_lock(L);
  start_stopped_trace(L);
  require(luaC_tracing(L));
  lua_unlock(L);
  for (i = 0; i < 2; i++) {
    GCObject *child;
    lua_getglobal(L, "parent");
    lua_newtable(L);
    child = (GCObject *)lua_topointer(L, -1);
    lua_pushinteger(L, 42 + i);
    lua_setfield(L, -2, "value");
    lua_setfield(L, -2, i == 0 ? "first" : "second");
    lua_pop(L, 1);
    require(getage(child) == G_NEW && getage(parent) == G_TOUCHED0);
    if (i == 0) {
      unsigned batches = 0;
      lua_lock(L);
      while (getage(parent) == G_TOUCHED0) {
        luaC_tracebatch(L, 1);
        require(++batches < 1000);
      }
      require(getage(parent) == G_TOUCHED1 && luaC_tracing(L));
      lua_unlock(L);
    }
  }
  lua_lock(L);
  luaC_waittrace(L);
  luaC_waitsweep(L);
  lua_unlock(L);
  for (i = 0; i < 4; i++) {
    young_cycle(L);
    require(lua_getglobal(L, "parent") == LUA_TTABLE);
    require(lua_getfield(L, -1, "first") == LUA_TTABLE);
    lua_getfield(L, -1, "value");
    require(lua_tointeger(L, -1) == 42);
    lua_pop(L, 2);
    require(lua_getfield(L, -1, "second") == LUA_TTABLE);
    lua_getfield(L, -1, "value");
    require(lua_tointeger(L, -1) == 43);
    lua_pop(L, 3);
  }
  require(getage(parent) == G_OLD && !isgray(parent));
  lua_close(L);
}

static int identity(lua_State *L) { return lua_gettop(L); }

static int saved_table(lua_State *L) {
  lua_pushvalue(L, lua_upvalueindex(1));
  return 1;
}

static int retain_table(lua_State *L) {
  lua_pushcclosure(L, saved_table, 1);
  return 1;
}

static int move_table(lua_State *L) {
  lua_State *other = lua_tothread(L, lua_upvalueindex(1));
  require(other != NULL);
  lua_xmove(L, other, 1);
  return 0;
}

/* Interleave discarded runs with incoming edges from an older table.
 * The backing sizes cover bare, inline, pooled and host allocations. */
static void nursery_runs(lua_State *L) {
  lua_settop(L, 0);
  lua_createtable(L, 2, 0);
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  luaE_setdebt(G(L), MAX_LMEM);
  __atomic_store_n(&G(L)->pacer.hard, MAX_LMEM, __ATOMIC_RELAXED);
  lua_unlock(L);
  l_mem live = 0;
  for (int pass = 0; pass < 3; pass++) {
    for (int run = 0; run < 4; run++) {
      for (int i = 0; i < 80; i++) {
        lua_createtable(L, run, run == 2 ? 2 : 0);
        lua_pop(L, 1);
      }
      if (pass == 0 && run < 2) {
        lua_createtable(L, 1, 0);
        lua_pushinteger(L, 71 + run);
        lua_rawseti(L, -2, 1);
        lua_rawseti(L, 1, run + 1);
      }
      lua_createtable(L, run % 2 ? 256 : 32, 0);
      lua_pop(L, 1);
    }
    lua_lock(L);
    luaM_flushdebt(L);
    l_mem before = getgcbytes(G(L));
    luaC_collectnursery(L);
    l_mem after = getgcbytes(G(L));
    require(before - after >= (l_mem)(320 * sizeof(Table)));
    if (pass == 0)
      live = after;
    else
      require(after == live);
    lua_unlock(L);
    for (int i = 1; i <= 2; i++) {
      require(lua_rawgeti(L, 1, i) == LUA_TTABLE);
      require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
      require(lua_tointeger(L, -1) == 70 + i);
      lua_pop(L, 2);
    }
  }
}

static void nursery(int generational) {
  lua_State *L = luaL_newstate();
  lua_State *other;
  unsigned before;
  require(L != NULL);
  luaL_openlibs(L);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_newtable(L);
  other = lua_newthread(L);
  require(
      luaL_loadstring(
          L,
          "local old, make, move = ...; "
          "old.edge={{23}}; old[{39}]=true; "
          "local c=make({71}); "
          "local function bind(x) return function() return x[1] end end; "
          "local read=bind({27}); local root={left={37}}; "
          "local obj=setmetatable({}, {__index={word=19}}); "
          "move({{89}}); "
          "for i=1,2048 do local discarded={i,tag=true} end; "
          "local seen; for k in pairs(old) do "
          "if type(k)=='table' then seen=k[1] end end; "
          "return old.edge[1][1]+seen+c()[1]+read()+root.left[1]+obj.word") ==
      LUA_OK);
  lua_pushvalue(L, 1);
  lua_pushcfunction(L, retain_table);
  lua_pushvalue(L, 2);
  lua_pushcclosure(L, move_table, 1);
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  luaE_setdebt(G(L), 32768);
  __atomic_store_n(&G(L)->pacer.hard, getgcbytes(G(L)) + 65536,
                   __ATOMIC_RELAXED);
  lua_unlock(L);
  before = stops;
  require(lua_pcall(L, 3, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 216);
  require(stops == before);
  require(lua_rawgeti(other, 1, 1) == LUA_TTABLE);
  require(lua_rawgeti(other, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(other, -1) == 89);
  nursery_runs(L);
  lua_close(L);
}

static void discard_host_tables(lua_State *L) {
  lua_lock(L);
  luaE_setdebt(G(L), MAX_LMEM);
  __atomic_store_n(&G(L)->pacer.hard, MAX_LMEM, __ATOMIC_RELAXED);
  lua_unlock(L);
  for (int i = 0; i < 128; i++) {
    lua_createtable(L, 1, 0);
    lua_pop(L, 1);
  }
}

/* A host builds a result reachable from an older table. A local scan can
 * free the discarded tables but cannot clear the weak userdata reference.
 * The due minor must process both, preserving the result across the sweep. */
static void host_minor(void) {
  lua_State *parent = luaL_newstate();
  require(parent != NULL);
  lua_gc(parent, LUA_GCGEN);
  lua_State *L = lua_newthread(parent);
  if (!luaE_hostinline(L)) {
    lua_close(parent);
    return;
  }
  lua_createtable(L, 1, 0);
  lua_createtable(L, 1, 0);
  lua_newtable(L);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  lua_setmetatable(L, 2);
  lua_gc(parent, LUA_GCCOLLECT);
  discard_host_tables(L);
  lua_newuserdatauv(L, 32, 0);
  lua_rawseti(L, 2, 1);
  lua_createtable(L, 1, 0);
  lua_pushinteger(L, 42);
  lua_rawseti(L, -2, 1);
  lua_rawseti(L, 1, 1);
  require(lua_rawgeti(L, 2, 1) == LUA_TUSERDATA);
  lua_pop(L, 1);
  lua_lock(L);
  luaM_flushdebt(L);
  luaE_setdebt(G(L), 0);
  luaC_step(L);
  luaC_waittrace(L);
  luaC_waitsweep(L);
  lua_unlock(L);
  require(lua_rawgeti(L, 2, 1) == LUA_TNIL);
  require(lua_rawgeti(L, 1, 1) == LUA_TTABLE);
  require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 42);
  /* The pin applied only to the published batch. Discarding more tables
   * on this same stack should no longer need a shared collection. */
  discard_host_tables(L);
  lua_lock(L);
  luaM_flushdebt(L);
  l_mem before = getgcbytes(G(L));
  luaC_collectnursery(L);
  require(before - getgcbytes(G(L)) >= (l_mem)(128 * sizeof(Table)));
  lua_unlock(L);
  lua_close(parent);
}

static unsigned nursery_finalizers;

static void nursery_backing_wait(void) {
  lua_State *L = luaL_newstate();
  Table *table;
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  nursery_peer = lua_newthread(L);
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  luaE_setdebt(G(L), MAX_LMEM);
  __atomic_store_n(&G(L)->pacer.hard, MAX_LMEM, __ATOMIC_RELAXED);
  lua_unlock(L);

  lua_createtable(L, 256, 0);
  table = (Table *)lua_topointer(L, -1);
  nursery_slot = (LuaAllocBlock *)table - 1;
  nursery_backing = luaH_array(table) - table->asize;
  lua_pop(L, 1);
  for (unsigned i = 0; i < 64; i++) {
    lua_newtable(L);
    lua_pop(L, 1);
  }
  lua_lock(L);
  luaE_setdebt(G(L), 0);
  luaC_step(L);
  lua_unlock(L);
  require(nursery_backing == NULL);
  lua_close(L);
}

static int nursery_finalize(lua_State *L) {
  require(lua_type(L, 1) == LUA_TUSERDATA);
  nursery_finalizers++;
  return 0;
}

static void nursery_progress(void) {
  lua_State *L = luaL_newstate();
  require(L != NULL);
  lua_gc(L, LUA_GCINC);
  lua_newuserdatauv(L, 1, 0);
  lua_newtable(L);
  lua_pushcfunction(L, nursery_finalize);
  lua_setfield(L, -2, "__gc");
  lua_setmetatable(L, -2);
  require(
      luaL_loadstring(L, "for i=1,25000 do local discarded={i,tag=true} end") ==
      LUA_OK);
  lua_gc(L, LUA_GCCOLLECT);
  lua_remove(L, 1);
  lua_lock(L);
  luaE_setdebt(G(L), 32768);
  __atomic_store_n(&G(L)->pacer.hard, getgcbytes(G(L)) + 65536,
                   __ATOMIC_RELAXED);
  lua_unlock(L);
  require(lua_pcall(L, 0, 0, 0) == LUA_OK);
  require(nursery_finalizers == 1);
  lua_close(L);
}

static void table_growth(int generational, int stopped) {
  lua_State *L = luaL_newstate();
  uint64_t epoch;
  require(L != NULL);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCSTOP);
  require(luaL_loadstring(L, "local t = ...; for i=1,200000 do t[i]=i end; "
                             "return t[1], t[200000]") == LUA_OK);
  lua_newtable(L);
  lua_gc(L, LUA_GCCOLLECT);
  if (!stopped)
    lua_gc(L, LUA_GCRESTART);
  lua_lock(L);
  require(!luaC_tracing(L) && !luaC_sweeping(L));
  luaE_setdebt(G(L), LUA_GC_ASSIST_BYTES);
  require(!luaC_needstep(L) && !luaC_cyclepressure(L));
  epoch = luaC_traceepoch(G(L));
  lua_unlock(L);
  require(lua_pcall(L, 1, 2, 0) == LUA_OK);
  require((luaC_traceepoch(G(L)) != epoch) == !stopped);
  require(lua_tointeger(L, -2) == 1 && lua_tointeger(L, -1) == 200000);
  lua_close(L);
}

static void managed_function(int generational) {
  lua_State *L = luaL_newstate();
  unsigned before;
  require(L != NULL);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  luaQ_pushmanaged(L, identity, 0);
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  luaE_setdebt(G(L), 0);
  lua_unlock(L);
  before = stops;
  luaQ_pushmanaged(L, identity, 0);
  require(stops == before);
  require(lua_rawequal(L, 1, 2));
  lua_pushinteger(L, 42);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 42);
  lua_close(L);
}

static void leaf_publication(int generational) {
  lua_State *L = luaL_newstate();
  lua_State *peer;
  TValue index;
  Table *array, *hash, *first, *second, *graph;
  require(L != NULL);
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  require(luaL_dostring(
              L, "local keep; for i=1,6000 do keep={keep} end\n"
                 "local key='last'; local hash={}; hash[key]=false\n"
                 "return {false}, hash, {number=42,ratio=1.25},\n"
                 "       {number=-7,ratio=2.5}, {child={},number=3}, keep") ==
          LUA_OK);
  lua_pushliteral(L, "last");
  lua_lock(L);
  luaA_share(L, gcvalue(s2v(L->stack.p + 1)));
  luaA_share(L, gcvalue(s2v(L->stack.p + 2)));
  start_stopped_trace(L);
  require(luaC_tracing(L) && !luaW_stopped(&G(L)->world));
  array = hvalue(s2v(L->stack.p + 1));
  hash = hvalue(s2v(L->stack.p + 2));
  require(luaH_recordshape(hash->node) == 0);
  first = hvalue(s2v(L->stack.p + 3));
  second = hvalue(s2v(L->stack.p + 4));
  graph = hvalue(s2v(L->stack.p + 5));
  setivalue(&index, 1);
  require(!luaH_tryset(L, array, &index, s2v(L->stack.p + 5), 1));
  require(luaA_localtable(L, graph));
  require(luaH_tryset(L, array, &index, s2v(L->stack.p + 3), 1));
  require(luaH_tryset(L, hash, s2v(L->stack.p + 7), s2v(L->stack.p + 4), 0));
  require(first->sharing == LUA_OBJECT_SHARED &&
          second->sharing == LUA_OBJECT_SHARED);
  lua_unlock(L);
  lua_settop(L, 2); /* Only the published slots retain these children. */
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, 1, 1) == LUA_TTABLE);
  require(lua_getfield(L, -1, "number") == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
  require(lua_getfield(L, -1, "ratio") == LUA_TNUMBER);
  require(lua_tonumber(L, -1) == 1.25);
  lua_pop(L, 2);
  require(lua_getfield(L, 2, "last") == LUA_TTABLE);
  require(lua_getfield(L, -1, "number") == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == -7);
  lua_pop(L, 1);
  require(lua_getfield(L, -1, "ratio") == LUA_TNUMBER);
  require(lua_tonumber(L, -1) == 2.5);
  lua_pop(L, 1);
  peer = lua_newthread(L);
  lua_pushvalue(L, 3);
  lua_xmove(L, peer, 1);
  lua_pushliteral(peer, "changed");
  lua_setfield(peer, 1, "ratio");
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_getfield(L, 3, "ratio") == LUA_TSTRING);
  require(strcmp(lua_tostring(L, -1), "changed") == 0);
  lua_close(L);
}

static void allocate_until_nursery(lua_State *L) {
  for (unsigned i = 0; i < 4096 && luaC_kind(G(L)) != KGC_GENMINOR; i++) {
    lua_newuserdatauv(L, 1024, 0);
    lua_pop(L, 1);
  }
  require(luaC_kind(G(L)) == KGC_GENMINOR);
  require(lua_getfield(L, 1, "token") == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
}

static void automatic_policy(void) {
  lua_State *L = luaL_newstate();
  int step = 0;
  require(L != NULL);
  lua_newtable(L);
  lua_pushinteger(L, 42);
  lua_setfield(L, 1, "token");
  lua_gc(L, LUA_GCSTOP);
  for (unsigned i = 0; i < 256; i++) {
    lua_newuserdatauv(L, 1024, 0);
    lua_pop(L, 1);
  }
  lua_gc(L, LUA_GCRESTART);
  allocate_until_nursery(L);

  require(lua_gc(L, LUA_GCPARAM, LUA_GCPPAUSE, 200) > 0);
  require(lua_gc(L, LUA_GCPARAM, LUA_GCPPAUSE, -1) == 200);
  for (unsigned i = 0; i < 4096 && step == 0; i++)
    step = lua_gc(L, LUA_GCSTEP, (size_t)0);
  require(step == 1);
  require(luaC_kind(G(L)) == KGC_INC);
  allocate_until_nursery(L);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(lua_gc(L, LUA_GCGEN) == LUA_GCINC);
  require(lua_gc(L, LUA_GCINC) == LUA_GCGEN);
  for (unsigned i = 0; i < 512; i++) {
    lua_newuserdatauv(L, 1024, 0);
    lua_pop(L, 1);
  }
  require(luaC_kind(G(L)) == KGC_INC);
  require(lua_gc(L, LUA_GCINC) == LUA_GCINC);
  lua_close(L);
}

int main(int argc, char **argv) {
  l_mem basic, overdue;
  require(argc == 2);
  if (strcmp(argv[1], "automatic_policy") == 0) {
    automatic_policy();
    return 0;
  }
  if (strcmp(argv[1], "initial_mark") == 0) {
    lu_mem quota = LUA_GC_ASSIST_BYTES;
    for (unsigned slots = 0; slots <= 2; ++slots) {
      host_mark(COMPACT, slots);
      host_mark(SMALL_STEP, slots);
      host_mark(INTERRUPTED, slots);
      host_mark(BATCH_LIMIT, slots);
      host_mark(LARGE_HEAP, slots);
    }
    require(initial_mark(AUTOMATIC, 0, 0, 1) >= quota);
    require(initial_mark(EXPLICIT, 0, 0, 1) < quota);
    require(initial_mark(STOPPED, 0, 0, 0) < quota);
    require(initial_mark(AUTOMATIC, LUA_GCPSTEPSIZE, 4096, 0) < quota);
    require(initial_mark(AUTOMATIC, LUA_GCPSTEPMUL, 100, 0) < quota);
    require(initial_mark(AUTOMATIC, LUA_GCPSTEPSIZE, 80000, 1) >= 2 * quota);
    return 0;
  }
  if (strcmp(argv[1], "finalizer_slices") == 0 ||
      strcmp(argv[1], "finalizer_reentry") == 0) {
    finalizer_slices(strcmp(argv[1], "finalizer_reentry") == 0);
    return 0;
  }
  if (strncmp(argv[1], "table_growth_", 13) == 0) {
    table_growth(strstr(argv[1], "generational") != NULL,
                 strstr(argv[1], "stopped") != NULL);
    return 0;
  }
  if (strncmp(argv[1], "managed_function_", 17) == 0) {
    managed_function(strcmp(argv[1], "managed_function_generational") == 0);
    return 0;
  }
  if (strncmp(argv[1], "leaf_publication_", 17) == 0) {
    leaf_publication(strstr(argv[1], "generational") != NULL);
    return 0;
  }
  if (strcmp(argv[1], "marking_edges") == 0) {
    marking_edges();
    return 0;
  }
  if (strcmp(argv[1], "cohort_promotion") == 0) {
    cohort_promotion();
    return 0;
  }
  if (strcmp(argv[1], "sweep_pressure") == 0) {
    require(progress(0, SWEEP_PRESSURE) != 0);
    return 0;
  }
  if (strcmp(argv[1], "sweep_poll_pressure") == 0) {
    require(progress(0, SWEEP_POLL_PRESSURE) > 0);
    return 0;
  }
  if (strcmp(argv[1], "sweep_page_steps") == 0) {
    young_payload_pages(0);
    young_payload_pages(1);
    young_page_ranges(0, 0, 0);
    young_page_ranges(1, 0, 0);
    young_page_ranges(1, 1, 0);
    young_page_ranges(1, 0, 1);
    young_page_ranges(1, 1, 1);
    sweep_page_steps();
    return 0;
  }
  if (strcmp(argv[1], "sweep_slice") == 0) {
    require(progress(0, SWEEP_SLICE) > 0);
    return 0;
  }
  if (strcmp(argv[1], "sweep_credit") == 0) {
    require(progress(0, SWEEP_CREDIT) == 0);
    return 0;
  }
  if (strncmp(argv[1], "closing_", 8) == 0) {
    closing_pressure(argv[1]);
    return 0;
  }
  if (strcmp(argv[1], "sweep_growth") == 0) {
    sweep_growth();
    return 0;
  }
  if (strcmp(argv[1], "sweep_inline") == 0 ||
      strcmp(argv[1], "sweep_pooled") == 0) {
    int grow = strcmp(argv[1], "sweep_pooled") == 0;
    sweep_pooled(grow);
    sweep_bare_pages(grow);
    return 0;
  }
  if (strncmp(argv[1], "nursery_", 8) == 0) {
    if (strcmp(argv[1], "nursery_host_minor") == 0)
      host_minor();
    else if (strcmp(argv[1], "nursery_backing") == 0)
      nursery_backing_wait();
    else if (strcmp(argv[1], "nursery_progress") == 0)
      nursery_progress();
    else
      nursery(strstr(argv[1], "generational") != NULL);
    return 0;
  }
  if (strncmp(argv[1], "bounded_", 8) == 0 ||
      strncmp(argv[1], "idle_", 5) == 0 ||
      strncmp(argv[1], "pressure_", 9) == 0 ||
      strncmp(argv[1], "unavailable_", 12) == 0 ||
      strncmp(argv[1], "stopped_", 8) == 0 ||
      strncmp(argv[1], "unwind_", 7) == 0) {
    bounded_marking(argv[1]);
    return 0;
  }
  if (strncmp(argv[1], "borrowed_", 9) == 0) {
    borrowed_storage(strstr(argv[1], "generational") != NULL);
    return 0;
  }
  if (strncmp(argv[1], "born_black_", 11) == 0) {
    born_black(strstr(argv[1], "generational") != NULL);
    return 0;
  }
  if (strncmp(argv[1], "persistent_", 11) == 0 ||
      strncmp(argv[1], "refresh_", 8) == 0) {
    persistent_storage(strstr(argv[1], "generational") != NULL,
                       strncmp(argv[1], "refresh_", 8) == 0);
    return 0;
  }
  basic = progress(0, AUTOMATIC);
  require(basic > 0);
  if (strcmp(argv[1], "explicit") == 0) {
    overdue = progress(-8192, EXPLICIT);
    require(overdue == basic);
  } else if (strcmp(argv[1], "fast") == 0) {
    overdue = progress(-8192, FULL);
    require(overdue > basic * 8);
  } else {
    require(strcmp(argv[1], "overdue") == 0 ||
            strcmp(argv[1], "overflow") == 0);
    overdue = progress(strcmp(argv[1], "overflow") == 0 ? -MAX_LMEM : -8192,
                       AUTOMATIC);
    fprintf(stderr, "reclaimed strings: basic %lld, overdue %lld\n",
            (long long)basic, (long long)overdue);
    require(overdue > basic * 8);
  }
  return 0;
}
