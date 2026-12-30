#define _POSIX_C_SOURCE 200809L
#include "gc_probe.h"
#include "../../src/policy.h"
#include <inttypes.h>
#include <lgc.h>
#include <lmem.h>
#include <lscheduler.h>
#include <lstate.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { REASON_OTHER, REASON_GC, REASON_BARRIER };
enum {
  COLLECT_STEP,
  COLLECT_USER_STEP,
  COLLECT_FULL,
  COLLECT_ASSIST,
  COLLECT_POLL,
  COLLECT_SWEEP,
  COLLECT_SWEEP_ASSIST
};
static lua_State *host;
static GcProbe *host_probe;
static unsigned scanners;
static unsigned sweepers;
static __thread GcProbe *worker_probe;
static GcProbe worker_total;
static pthread_mutex_t workers_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t workers_changed = PTHREAD_COND_INITIALIZER;
static unsigned worker_observers;
static int worker_sampling;
static int phase_enabled;
enum { PHASE_SAMPLES = 8192 };
typedef struct {
  uint64_t started;
  size_t count;
  uint64_t elapsed[PHASE_SAMPLES];
} PhaseSamples;
#define DECLARE_PHASE(name) static PhaseSamples name##_samples;
GC_PROBE_PHASES(DECLARE_PHASE)
#undef DECLARE_PHASE

/* Each node lives on the waiting invocation's native/fiber stack. The probe's
 * short mutex lets wake observers inspect it from any runtime source file or
 * resource, including releases that the linker cannot interpose directly. */
struct metadata_wait {
  struct metadata_wait *next;
  LuaWaiter **waiters;
  LuaWorld *world;
  void *owner;
  uint64_t granted;
};
static struct metadata_wait *metadata_waiters;
static pthread_mutex_t metadata_probe_mutex = PTHREAD_MUTEX_INITIALIZER;

/* These registrations belong to the bound VM's world mutex. A task's
 * luaQ_wait call returns under that mutex, after the wake publisher exits. */
struct minor_wait {
  struct minor_wait *next;
  uint64_t wake_start, wake_end, dispatched;
  int first;
};
static struct minor_wait *minor_waiters;
static LuaWaiter **minor_queue;

static uint64_t now(void) {
  struct timespec stamp;
  if (clock_gettime(CLOCK_MONOTONIC, &stamp) != 0)
    abort();
  return (uint64_t)stamp.tv_sec * 1000000000 + (uint64_t)stamp.tv_nsec;
}

void gc_probe_enable_phases(void) { phase_enabled = 1; }

static void record_duration(PhaseSamples *phase, uint64_t elapsed) {
  if (phase->count == PHASE_SAMPLES) {
    fputs("CMS phase sample capacity exceeded; reduce iterations per run\n",
          stderr);
    abort();
  }
  phase->elapsed[phase->count++] = elapsed;
}

static void phase_duration(PhaseSamples *phase, uint64_t elapsed) {
  if (!phase_enabled)
    return;
  luaX_checksync(pthread_mutex_lock(&workers_mutex));
  if (worker_sampling)
    record_duration(phase, elapsed);
  luaX_checksync(pthread_mutex_unlock(&workers_mutex));
}

/* Transitions can be driven by different tasks in the same VM. Match
 * their timestamps at the phase boundaries, independent of task ownership. */
static void phase_event(global_State *g, PhaseSamples *phase, int start) {
  if (!phase_enabled || host == NULL || G(host) != g)
    return;
  uint64_t stamp = now();
  luaX_checksync(pthread_mutex_lock(&workers_mutex));
  if (worker_sampling) {
    if (start)
      phase->started = stamp;
    else if (phase->started != 0) {
      record_duration(phase, stamp - phase->started);
      phase->started = 0;
    }
  }
  luaX_checksync(pthread_mutex_unlock(&workers_mutex));
}

static int compare_time(const void *left, const void *right) {
  uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
  return (a > b) - (a < b);
}

static void summarize_phase(PhaseSamples *phase, uint64_t *samples,
                            uint64_t *p50, uint64_t *p99, uint64_t *maximum) {
  size_t count = phase->count;
  *samples = count;
  if (count != 0) {
    qsort(phase->elapsed, count, sizeof(phase->elapsed[0]), compare_time);
    *p50 = phase->elapsed[(count - 1) / 2];
    *p99 = phase->elapsed[(count * 99 - 1) / 100];
    *maximum = phase->elapsed[count - 1];
  }
}

static GcProbe *probe(lua_State *L) {
  /* Ownership already exists here. The public context getter would reenter
   * the stack gate. Only this executable installs these invocation contexts. */
  GcProbe *result = worker_probe != NULL ? worker_probe
                    : L == host          ? host_probe
                                         : luthr_policy_get_context(L->policy);
  return result != NULL && result->enabled ? result : NULL;
}

void gc_probe_bind(lua_State *L, GcProbe *record) {
  /* Called before carriers start; immutable until they have been joined. */
  host = L;
  host_probe = record;
  minor_queue = L != NULL ? &G(L)->minor_waiters : NULL;
}

void *__real_luaAL_realloc(lua_State *, void *, size_t, size_t);
void *__wrap_luaAL_realloc(lua_State *L, void *block, size_t old, size_t size) {
  GcProbe *record = probe(L);
  if (record != NULL)
    record->allocator_calls++;
  return __real_luaAL_realloc(L, block, old, size);
}

void gc_probe_add(GcProbe *total, const GcProbe *record) {
#define GC_PROBE_ADD(name) total->name += record->name;
  GC_PROBE_COUNTERS(GC_PROBE_ADD)
#undef GC_PROBE_ADD
#define GC_PROBE_MAX(name)                                                     \
  if (record->name > total->name)                                              \
    total->name = record->name;
  GC_PROBE_MAXIMA(GC_PROBE_MAX)
#undef GC_PROBE_MAX
}

void gc_probe_begin_workers(void) {
  luaX_checksync(pthread_mutex_lock(&workers_mutex));
  if (worker_observers != 0 || worker_sampling)
    abort();
  memset(&worker_total, 0, sizeof(worker_total));
#define RESET_PHASE(name) name##_samples.started = name##_samples.count = 0;
  GC_PROBE_PHASES(RESET_PHASE)
#undef RESET_PHASE
  worker_sampling = 1;
  luaX_checksync(pthread_mutex_unlock(&workers_mutex));
}

void gc_probe_end_workers(GcProbe *total) {
  luaX_checksync(pthread_mutex_lock(&workers_mutex));
  worker_sampling = 0;
  while (worker_observers != 0)
    luaX_checksync(pthread_cond_wait(&workers_changed, &workers_mutex));
  gc_probe_add(total, &worker_total);
#define SUMMARIZE_PHASE(name)                                                  \
  summarize_phase(&name##_samples, &total->name##_samples,                     \
                  &total->name##_p50_ns, &total->name##_p99_ns,                \
                  &total->name##_max_ns);
  GC_PROBE_PHASES(SUMMARIZE_PHASE)
#undef SUMMARIZE_PHASE
  luaX_checksync(pthread_mutex_unlock(&workers_mutex));
}

void __real_luaSC_collectidle(LuaCarrier *, LuaExecutionSlot *);
void __wrap_luaSC_collectidle(LuaCarrier *carrier, LuaExecutionSlot *slot) {
  GcProbe record = {0};
  uint64_t started;
  luaX_checksync(pthread_mutex_lock(&workers_mutex));
  if (!worker_sampling) {
    luaX_checksync(pthread_mutex_unlock(&workers_mutex));
    __real_luaSC_collectidle(carrier, slot);
    return;
  }
  worker_observers++;
  luaX_checksync(pthread_mutex_unlock(&workers_mutex));
  record.enabled = 1;
  record.gc_depth = 1;
  worker_probe = &record;
  started = now();
  __real_luaSC_collectidle(carrier, slot);
  record.worker_ns = now() - started;
  worker_probe = NULL;
  record.worker_calls = record.collector_calls = 1;
  if (record.trace_calls != 0 || record.sweep_calls != 0) {
    record.collector_running_calls = 1;
    record.collector_body_ns += record.worker_ns - record.coordination_ns;
  } else {
    record.worker_empty_calls = 1;
    record.collector_disabled_ns += record.worker_ns - record.coordination_ns;
  }
  luaX_checksync(pthread_mutex_lock(&workers_mutex));
  gc_probe_add(&worker_total, &record);
  if (--worker_observers == 0)
    luaX_checksync(pthread_cond_broadcast(&workers_changed));
  luaX_checksync(pthread_mutex_unlock(&workers_mutex));
}

void gc_probe_emit(const GcProbe *record) {
#define GC_PROBE_EMIT(name) printf(",\"gc_" #name "\":%" PRIu64, record->name);
  GC_PROBE_COUNTERS(GC_PROBE_EMIT)
  GC_PROBE_MAXIMA(GC_PROBE_EMIT)
#define EMIT_PHASE(name)                                                       \
  GC_PROBE_EMIT(name##_samples)                                                \
  GC_PROBE_EMIT(name##_p50_ns)                                                 \
  GC_PROBE_EMIT(name##_p99_ns) GC_PROBE_EMIT(name##_max_ns)
  GC_PROBE_PHASES(EMIT_PHASE)
#undef EMIT_PHASE
#undef GC_PROBE_EMIT
}

void gc_probe_allocation(uint64_t live) {
  GcProbe *record = host_probe;
  uint64_t *peak, previous;
  global_State *g;
  if (record == NULL || !record->enabled)
    return;
  g = G(host);
  previous =
      __atomic_load_n(&record->logical_live_peak_bytes, __ATOMIC_RELAXED);
  {
    l_mem observed = getlivebytes(g);
    uint64_t logical = observed > 0 ? (uint64_t)observed : 0;
    while (previous < logical &&
           !__atomic_compare_exchange_n(&record->logical_live_peak_bytes,
                                        &previous, logical, 0, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
    }
  }
  if (luaC_tracing(host))
    peak = &record->mark_peak_bytes;
  else if (issweepphase(g))
    peak = &record->sweep_peak_bytes;
  else if (luaC_hasreclaimers(host))
    peak = &record->reclaim_peak_bytes;
  else
    peak = &record->idle_peak_bytes;
  previous = __atomic_load_n(peak, __ATOMIC_RELAXED);
  while (previous < live &&
         !__atomic_compare_exchange_n(peak, &previous, live, 0,
                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
  }
}

static void coordination_begin(GcProbe *record) {
  if (record->coordination_depth++ == 0)
    record->coordination_start = now();
}
static void coordination_end(GcProbe *record) {
  if (--record->coordination_depth == 0)
    record->coordination_ns += now() - record->coordination_start;
}

void __real_luaW_stop(lua_State *);
void __real_luaW_start(lua_State *);
void __real_luaW_armtrace(lua_State *);
void __real_luaC_publishtraceplan(global_State *);
void __real_luaC_initialtrace(lua_State *);
void __real_luaC_beginsweep(lua_State *, unsigned, l_mem);
void __real_luaC_endsweep(lua_State *);
void __real_luaW_heapenter(lua_State *);
void __real_luaW_collectenter(lua_State *);
int __real_luaW_trycollectenter(lua_State *);
void __real_luaW_heapleave(lua_State *);
void __real_luaQ_wake(pthread_cond_t *, LuaWaiter **);
void __real_luaC_step(lua_State *);
int __real_luaC_userstep(lua_State *, l_mem);
void __real_luaC_fullgc(lua_State *, int);
void __real_luaC_finishtrace(lua_State *);
void __real_luaC_syncbarrier(lua_State *, GCObject *, GCObject *);
lu_mem __real_luaC_sweepbatch(lua_State *, unsigned, int);
void __real_luaC_scansweep(lua_State *, LuaSweepWork *);
void __real_luaC_pollsweep(lua_State *);
void __real_luaC_assistsweep(lua_State *);
void __real_luaC_publish(lua_State *);
void __real_luaC_drainbarriers(lua_State *);
void __real_luaC_reclaim(lua_State *);
void __real_luaC_assistreclaim(lua_State *);
lu_mem __real_luaC_tracebatch(lua_State *, unsigned);
void __real_luaC_scantrace(lua_State *, LuaTraceWork *, unsigned);
void __real_luaC_assisttrace(lua_State *);
void __real_luaC_polltrace(lua_State *);
unsigned __real_luaC_snapshot(lua_State *, lua_State *);
unsigned __real_luaC_checksnapshot(lua_State *);
void __real_luaW_waitcollector(lua_State *, int);
void __real_luaM_reclaimpages(lua_State *);
void __real_luaQ_wait(lua_State *, pthread_mutex_t *, pthread_cond_t *,
                      LuaWaiter **);
void __real_luaQ_waitcarrier(lua_State *, pthread_mutex_t *, pthread_cond_t *,
                             LuaWaiter **);

void __wrap_luaW_stop(lua_State *L) {
  GcProbe *record = probe(L);
  uint64_t started;
  if (L->world_depth != 0 || (record == NULL && !phase_enabled)) {
    __real_luaW_stop(L);
    return;
  }
  started = now();
  if (record != NULL) {
    coordination_begin(record);
    record->stop_requests++;
    if (record->reason == REASON_GC)
      record->stop_gc++;
    else if (record->reason == REASON_BARRIER)
      record->stop_barrier++;
    else
      record->stop_other++;
  }
  __real_luaW_stop(L);
  uint64_t elapsed = now() - started;
  if (record != NULL) {
    coordination_end(record);
    record->stop_request_ns += elapsed;
  }
  phase_duration(&rendezvous_samples, elapsed);
}

void __wrap_luaW_start(lua_State *L) {
  GcProbe *record = probe(L);
  uint64_t started;
  if (record == NULL || L->world_depth != 1) {
    __real_luaW_start(L);
    return;
  }
  started = now();
  coordination_begin(record);
  __real_luaW_start(L);
  coordination_end(record);
  record->resume_ns += now() - started;
}

void __wrap_luaW_armtrace(lua_State *L) {
  phase_event(G(L), &cycle_samples, 1);
  phase_event(G(L), &arm_samples, 1);
  __real_luaW_armtrace(L);
}

void __wrap_luaC_publishtraceplan(global_State *g) {
  __real_luaC_publishtraceplan(g);
  phase_event(g, &arm_samples, 0);
  phase_event(g, &mark_samples, 1);
}

void __wrap_luaC_initialtrace(lua_State *L) {
  /* The stopped startup calls this externally. Armed traces initialize the
   * root queue inside lgc.c, then publish it through the wrapper above. */
  phase_event(G(L), &cycle_samples, 1);
  phase_event(G(L), &mark_samples, 1);
  __real_luaC_initialtrace(L);
}

void __wrap_luaC_beginsweep(lua_State *L, unsigned kind, l_mem marked) {
  phase_event(G(L), &sweep_samples, 1);
  __real_luaC_beginsweep(L, kind, marked);
}

void __wrap_luaC_endsweep(lua_State *L) {
  phase_event(G(L), &sweep_samples, 0);
  phase_event(G(L), &cycle_samples, 0);
  __real_luaC_endsweep(L);
}

static void heapenter(lua_State *L, void (*enter)(lua_State *)) {
  GcProbe *record = probe(L);
  uint64_t waits = 0, wait_ns = 0;
  int collector = 0;
  if (record != NULL) {
    waits = record->metadata_waits;
    wait_ns = record->metadata_wait_ns;
    collector = record->gc_depth != 0 || enter == __real_luaW_collectenter;
    record->heap_entries++;
    record->heap_gc_entries += collector;
    coordination_begin(record);
  }
  enter(L);
  if (record != NULL) {
    coordination_end(record);
    record->heap_contended_entries += record->metadata_waits != waits;
    if (collector)
      record->heap_gc_wait_ns += record->metadata_wait_ns - wait_ns;
  }
}
void __wrap_luaW_heapenter(lua_State *L) {
  heapenter(L, __real_luaW_heapenter);
}
void __wrap_luaW_collectenter(lua_State *L) {
  heapenter(L, __real_luaW_collectenter);
}
int __wrap_luaW_trycollectenter(lua_State *L) {
  GcProbe *record = probe(L);
  int acquired;
  if (record != NULL)
    coordination_begin(record);
  acquired = __real_luaW_trycollectenter(L);
  if (record != NULL) {
    coordination_end(record);
    record->heap_entries += acquired;
    record->heap_gc_entries += acquired;
    record->heap_deferred_entries += !acquired;
  }
  return acquired;
}
void __wrap_luaW_heapleave(lua_State *L) {
  GcProbe *record = probe(L);
  if (record != NULL)
    coordination_begin(record);
  __real_luaW_heapleave(L);
  if (record != NULL)
    coordination_end(record);
}

void __wrap_luaQ_wake(pthread_cond_t *changed, LuaWaiter **waiters) {
  if (waiters == minor_queue && minor_waiters != NULL) {
    struct minor_wait *wait = minor_waiters;
    uint64_t started = now(), ended;
    minor_waiters = NULL;
    wait->first = 1;
    __real_luaQ_wake(changed, waiters);
    ended = now();
    for (; wait != NULL; wait = wait->next) {
      wait->wake_start = started;
      wait->wake_end = ended;
    }
    return;
  }
  if (host != NULL) {
    struct metadata_wait *wait;
    luaX_checksync(pthread_mutex_lock(&metadata_probe_mutex));
    for (wait = metadata_waiters; wait != NULL; wait = wait->next) {
      /* Identity matches only this metadata waiter's condition registration.
       * The runtime has assigned its owner before notifying that condition. */
      if (wait->waiters == waiters &&
          wait->owner == __atomic_load_n(&wait->world->heap_owner.token,
                                         __ATOMIC_ACQUIRE) &&
          wait->granted == 0) {
        wait->granted = now();
        break;
      }
    }
    luaX_checksync(pthread_mutex_unlock(&metadata_probe_mutex));
  }
  __real_luaQ_wake(changed, waiters);
}

static int collect(lua_State *L, int operation, l_mem argument) {
  GcProbe *record = probe(L);
  uint64_t started = 0, excluded = 0, elapsed;
  unsigned reason = REASON_OTHER;
  unsigned previous_operation = 0;
  int outer = 0, running = 0, result = 0;
  if (record != NULL) {
    previous_operation = record->operation;
    record->operation =
        operation == COLLECT_USER_STEP ? COLLECT_STEP : operation;
    outer = record->gc_depth++ == 0;
    reason = record->reason;
    record->reason = REASON_GC;
    if (outer) {
      started = now();
      excluded = record->coordination_ns + record->reclaim_ns;
      running = operation == COLLECT_FULL || operation == COLLECT_USER_STEP ||
                gcrunning(G(L)) != 0;
      record->collector_calls++;
      record->collector_running_calls += running;
    }
  }
  if (operation == COLLECT_FULL)
    __real_luaC_fullgc(L, (int)argument);
  else if (operation == COLLECT_STEP)
    __real_luaC_step(L);
  else if (operation == COLLECT_USER_STEP)
    result = __real_luaC_userstep(L, argument);
  else if (operation == COLLECT_ASSIST)
    __real_luaC_assisttrace(L);
  else if (operation == COLLECT_POLL)
    __real_luaC_polltrace(L);
  else if (operation == COLLECT_SWEEP_ASSIST)
    __real_luaC_assistsweep(L);
  else
    __real_luaC_pollsweep(L);
  if (record != NULL) {
    if (outer) {
      elapsed = now() - started;
      excluded = record->coordination_ns + record->reclaim_ns - excluded;
      if (excluded > elapsed)
        abort();
      if (running)
        record->collector_body_ns += elapsed - excluded;
      else
        record->collector_disabled_ns += elapsed - excluded;
    }
    record->operation = previous_operation;
    record->reason = reason;
    record->gc_depth--;
  }
  return result;
}
void __wrap_luaC_step(lua_State *L) { collect(L, COLLECT_STEP, 0); }
int __wrap_luaC_userstep(lua_State *L, l_mem bytes) {
  return collect(L, COLLECT_USER_STEP, bytes);
}
void __wrap_luaC_fullgc(lua_State *L, int emergency) {
  GcProbe *record = probe(L);
  if (record != NULL && emergency)
    record->emergency_collections++;
  collect(L, COLLECT_FULL, emergency);
}

void __wrap_luaC_finishtrace(lua_State *L) {
  GcProbe *record = probe(L);
  if (record != NULL)
    record->trace_cycles++;
  phase_event(G(L), &mark_samples, 0);
  __real_luaC_finishtrace(L);
}

void __wrap_luaC_syncbarrier(lua_State *L, GCObject *owner, GCObject *value) {
  GcProbe *record = probe(L);
  unsigned previous = REASON_OTHER;
  if (record != NULL) {
    previous = record->reason;
    record->reason = REASON_BARRIER;
  }
  __real_luaC_syncbarrier(L, owner, value);
  if (record != NULL)
    record->reason = previous;
}

void __wrap_luaC_publish(lua_State *L) {
  GcProbe *record = probe(L);
  uint64_t started = record != NULL ? now() : 0;
  /* World stop invokes publication after every mutator has withdrawn. The
   * first snapshot check on resume ends this interval, before root work. */
  if (record != NULL && L->world_depth == 1 && !record->stopped_start)
    record->stopped_start = started;
  __real_luaC_publish(L);
  if (record != NULL) {
    /* Publication owns quiescence, so these scalar controller observations
     * cannot combine values from two different cycles. */
    if (L->world_depth != 0) {
      LuaGCPacer *pacer = &G(L)->pacer;
      if (record->pacer_parallelism_peak < pacer->parallelism)
        record->pacer_parallelism_peak = pacer->parallelism;
      if (pacer->goal > 0 &&
          record->pacer_goal_peak_bytes < (uint64_t)pacer->goal)
        record->pacer_goal_peak_bytes = (uint64_t)pacer->goal;
      if (pacer->hard > 0 &&
          record->pacer_hard_peak_bytes < (uint64_t)pacer->hard)
        record->pacer_hard_peak_bytes = (uint64_t)pacer->hard;
    }
    record->publish_calls++;
    record->publish_ns += now() - started;
  }
}

void __wrap_luaC_drainbarriers(lua_State *L) {
  GcProbe *record = probe(L);
  uint64_t started;
  if (record != NULL) {
    unsigned shard,
        ready = __atomic_load_n(&G(L)->barrier_ready, __ATOMIC_ACQUIRE);
    started = now();
    for (shard = 0; shard < LUA_BARRIER_SHARDS; shard++) {
      LuaBarrierQueue *queue = &G(L)->barriers[shard];
      GCObject *object;
      if (!(ready & (1u << shard)))
        continue;
      for (object = __atomic_load_n(&queue->forward, __ATOMIC_ACQUIRE);
           object != NULL; object = luaC_barriernext(object))
        record->barrier_records++;
      for (object = __atomic_load_n(&queue->back, __ATOMIC_ACQUIRE);
           object != NULL; object = luaC_barriernext(object)) {
        record->barrier_records++;
        record->back_records++;
      }
    }
    record->inspection_ns += now() - started;
  }
  started = record != NULL ? now() : 0;
  __real_luaC_drainbarriers(L);
  if (record != NULL) {
    record->drain_calls++;
    record->drain_ns += now() - started;
  }
}

void __wrap_luaM_reclaimpages(lua_State *L) {
  GcProbe *record = probe(L);
  uint64_t started = record != NULL ? now() : 0;
  uint64_t excluded = record != NULL ? record->coordination_ns : 0;
  __real_luaM_reclaimpages(L);
  if (record != NULL) {
    uint64_t elapsed = now() - started;
    excluded = record->coordination_ns - excluded;
    if (excluded > elapsed)
      abort();
    record->reclaim_calls++;
    /* Page jobs now rendezvous and yield internally. Their coordination is
     * already accounted separately; an outer collector must exclude it once. */
    record->reclaim_ns += elapsed - excluded;
  }
}

static void reclaim(lua_State *L, int assist) {
  GcProbe *record = probe(L);
  uint64_t started = 0, excluded = 0;
  int outside = 0;
  int objects = luaC_retired(L) != NULL ||
                (assist && __atomic_load_n(&G(L)->world.reclaimers,
                                           __ATOMIC_ACQUIRE) != NULL);
  unsigned reason = REASON_OTHER;
  if (record != NULL) {
    started = now();
    excluded = record->coordination_ns + record->reclaim_ns;
    outside = record->gc_depth == 0;
    record->gc_depth++;
    reason = record->reason;
    record->reason = REASON_GC;
  }
  if (assist)
    __real_luaC_assistreclaim(L);
  else
    __real_luaC_reclaim(L);
  if (record != NULL) {
    uint64_t elapsed = now() - started;
    excluded = record->coordination_ns + record->reclaim_ns - excluded;
    if (excluded > elapsed)
      abort();
    if (objects) {
      record->object_reclaim_calls++;
      record->reclaim_assist_calls += assist;
      record->object_reclaim_ns += elapsed - excluded;
      /* API exits may destroy objects after the collecting call returns. */
      if (outside)
        record->collector_body_ns += elapsed - excluded;
    } else {
      /* Explicit table-buffer returns can leave only pool-page cleanup here.
       * Include its dispatch overhead with page work, not collector body. */
      record->reclaim_ns += elapsed - excluded;
    }
    record->gc_depth--;
    record->reason = reason;
  }
}

void __wrap_luaC_reclaim(lua_State *L) { reclaim(L, 0); }
void __wrap_luaC_assistreclaim(lua_State *L) { reclaim(L, 1); }

lu_mem __wrap_luaC_tracebatch(lua_State *L, unsigned limit) {
  GcProbe *record = probe(L);
  unsigned phase = luaC_tracephase(G(L));
  unsigned busy = __atomic_load_n(&G(L)->trace_busy, __ATOMIC_RELAXED);
  unsigned ready = __atomic_load_n(&G(L)->trace_ready, __ATOMIC_ACQUIRE);
  int pressure = luaC_cyclepressure(L);
  void *metadata =
      __atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE);
  uint64_t started = record != NULL ? now() : 0;
  lu_mem marked = __real_luaC_tracebatch(L, limit);
  if (record != NULL) {
    uint64_t elapsed = now() - started;
    record->trace_calls++;
    record->worker_trace_calls += record == worker_probe;
    record->trace_ns += elapsed;
    record->trace_work_bytes += marked;
    record->trace_zero_progress_batches += marked == 0;
    if (marked == 0) {
      record->trace_empty_soft += !pressure;
      record->trace_empty_busy += busy != 0;
      record->trace_empty_ready += ready != 0;
      record->trace_empty_metadata +=
          metadata != NULL && metadata != luaX_token(L);
      record->trace_empty_quiescing += luaW_stopped(&G(L)->world);
      if (phase == TRACE_INIT)
        record->trace_empty_init++;
      else if (phase == TRACE_MARK)
        record->trace_empty_mark++;
      else
        record->trace_empty_weak++;
      switch (record->operation) {
      case COLLECT_ASSIST:
        record->trace_empty_assist++;
        break;
      case COLLECT_POLL:
        record->trace_empty_poll++;
        break;
      case COLLECT_FULL:
        record->trace_empty_full++;
        break;
      default:
        record->trace_empty_step++;
        break;
      }
    }
    if (!record->gc_depth)
      record->collector_body_ns += elapsed;
  }
  return marked;
}

void __wrap_luaC_scantrace(lua_State *L, LuaTraceWork *work, unsigned limit) {
  GcProbe *record = probe(L);
  uint64_t started = record != NULL ? now() : 0;
  unsigned active = __atomic_add_fetch(&scanners, 1, __ATOMIC_ACQ_REL);
  if (record != NULL && record->trace_peak_workers < active)
    record->trace_peak_workers = active;
  __real_luaC_scantrace(L, work, limit);
  __atomic_fetch_sub(&scanners, 1, __ATOMIC_ACQ_REL);
  if (record != NULL) {
    GCObject *object;
    uint64_t elapsed = now() - started;
    int ephemerons = work->phase == TRACE_EPHEMERONS;
    record->trace_scan_ns += elapsed;
    if (ephemerons) {
      record->ephemeron_scan_ns += elapsed;
      record->ephemeron_scan_tables += work->object_count;
    }
    /* These lists are still private to this admitted batch. Attribute failed
     * payload reservations before publication makes them available again. */
    for (object = work->deferred.head; object != NULL;
         object = *luaC_graylink(object)) {
      switch (object->tt) {
      case LUA_VTABLE:
        record->trace_retry_tables++;
        break;
      case LUA_VTHREAD:
        record->trace_retry_threads++;
        break;
      case LUA_VPROTO:
        record->trace_retry_protos++;
        break;
      case LUA_VUPVAL:
        record->trace_retry_upvalues++;
        break;
      case LUA_VLCL:
      case LUA_VCCL:
        record->trace_retry_closures++;
        break;
      case LUA_VUSERDATA:
        record->trace_retry_userdata++;
        break;
      default:
        abort();
      }
    }
    for (object = work->retry; object != NULL; object = luaC_allocnext(object)) {
      record->trace_retry_tables++;
      record->ephemeron_retry_tables += ephemerons;
    }
    for (object = work->stacks.head; object != NULL;
         object = *luaC_graylink(object))
      record->trace_retry_threads++;
  }
}

void __wrap_luaC_assisttrace(lua_State *L) {
  GcProbe *record = probe(L);
  if (record != NULL) {
    record->trace_assist_calls++;
    record->hard_trace_assists += luaC_cyclepressure(L) != 0;
  }
  collect(L, COLLECT_ASSIST, 0);
}

void __wrap_luaC_polltrace(lua_State *L) {
  GcProbe *record = probe(L);
  if (record != NULL)
    record->trace_poll_calls++;
  collect(L, COLLECT_POLL, 0);
}

lu_mem __wrap_luaC_sweepbatch(lua_State *L, unsigned limit, int complete) {
  GcProbe *record = probe(L);
  uint64_t started = record != NULL ? now() : 0;
  lu_mem worked = __real_luaC_sweepbatch(L, limit, complete);
  if (record != NULL) {
    record->sweep_calls++;
    record->sweep_empty_calls += worked == 0;
    record->sweep_complete_calls += complete != 0;
    record->sweep_ns += now() - started;
  }
  return worked;
}

lu_mem __real_luaC_sweeppayload(lua_State *, unsigned);
lu_mem __wrap_luaC_sweeppayload(lua_State *L, unsigned limit) {
  GcProbe *record = probe(L);
  uint64_t started = record != NULL ? now() : 0;
  lu_mem worked = __real_luaC_sweeppayload(L, limit);
  if (record != NULL) {
    record->sweep_calls++;
    record->sweep_empty_calls += worked == 0;
    record->worker_sweep_calls++;
    record->sweep_ns += now() - started;
  }
  return worked;
}

void __real_luaC_runfinalizers(lua_State *L);
void __wrap_luaC_runfinalizers(lua_State *L) {
  /* The reference from lsweep.c runs inside the sweep timer. Calls inside
   * lgc.c are accounted by their enclosing collection operation. */
  GcProbe *record = probe(L);
  uint64_t started = record != NULL ? now() : 0;
  __real_luaC_runfinalizers(L);
  if (record != NULL) {
    record->sweep_finalizer_calls++;
    record->sweep_finalizer_ns += now() - started;
  }
}

void __wrap_luaC_scansweep(lua_State *L, LuaSweepWork *work) {
  GcProbe *record = probe(L);
  uint64_t started = record != NULL ? now() : 0;
  unsigned active = __atomic_add_fetch(&sweepers, 1, __ATOMIC_ACQ_REL);
  if (record != NULL && record->sweep_peak_workers < active)
    record->sweep_peak_workers = active;
  __real_luaC_scansweep(L, work);
  __atomic_fetch_sub(&sweepers, 1, __ATOMIC_ACQ_REL);
  if (record != NULL) {
    record->sweep_records += work->count;
    if (L->world_depth != 0)
      record->sweep_paused_records += work->count;
    record->sweep_scan_ns += now() - started;
  }
}

void __wrap_luaC_pollsweep(lua_State *L) {
  GcProbe *record = probe(L);
  if (record != NULL)
    record->sweep_poll_calls++;
  collect(L, COLLECT_SWEEP, 0);
}
void __wrap_luaC_assistsweep(lua_State *L) {
  GcProbe *record = probe(L);
  if (record != NULL) {
    record->sweep_assist_calls++;
    record->hard_sweep_assists += luaC_cyclepressure(L) != 0;
  }
  collect(L, COLLECT_SWEEP_ASSIST, 0);
}

static unsigned snapshot(lua_State *L, lua_State *thread) {
  GcProbe *record = probe(L);
  uint64_t started = 0;
  unsigned count;
  int outer = 0;
  if (record != NULL) {
    outer = record->root_depth++ == 0;
    if (thread == NULL && record->stopped_start && L->world_depth == 0) {
      uint64_t elapsed = now() - record->stopped_start;
      record->stopped_ns += elapsed;
      phase_duration(&pause_samples, elapsed);
      record->stopped_start = 0;
    }
    if (outer) {
      record->root_snapshot_requests++;
      started = now();
    }
  }
  count = thread != NULL ? __real_luaC_snapshot(L, thread)
                         : __real_luaC_checksnapshot(L);
  if (record != NULL) {
    if (outer && count) {
      uint64_t elapsed = now() - started;
      record->root_snapshot_calls += count;
      record->root_snapshot_ns += elapsed;
      if (elapsed > record->root_snapshot_max_ns)
        record->root_snapshot_max_ns = elapsed;
    }
    record->root_depth--;
  }
  return count;
}

unsigned __wrap_luaC_snapshot(lua_State *L, lua_State *thread) {
  return snapshot(L, thread);
}
unsigned __wrap_luaC_checksnapshot(lua_State *L) { return snapshot(L, NULL); }

void __wrap_luaW_waitcollector(lua_State *L, int reason) {
  GcProbe *record = probe(L);
  uint64_t started = record != NULL ? now() : 0;
  if (record != NULL)
    coordination_begin(record);
  __real_luaW_waitcollector(L, reason);
  if (record != NULL) {
    uint64_t elapsed = now() - started;
    coordination_end(record);
    switch (reason) {
    case LUA_WAIT_START:
      record->startup_waits++;
      record->startup_wait_ns += elapsed;
      break;
    case LUA_WAIT_ARM:
      record->arm_waits++;
      record->arm_wait_ns += elapsed;
      break;
    case LUA_WAIT_MINOR:
      record->minor_waits++;
      record->minor_wait_ns += elapsed;
      break;
    case LUA_WAIT_PHASE:
      record->phase_waits++;
      record->phase_wait_ns += elapsed;
      break;
    case LUA_WAIT_TRACE:
      record->trace_waits++;
      record->trace_wait_ns += elapsed;
      break;
    case LUA_WAIT_RECLAIM:
      record->reclaim_waits++;
      record->reclaim_wait_ns += elapsed;
      break;
    default:
      abort();
    }
  }
}

static void waitminor(lua_State *L, GcProbe *record, pthread_mutex_t *mutex,
                      pthread_cond_t *changed, LuaWaiter **waiters) {
  struct minor_wait pending = {.next = minor_waiters};
  uint64_t started = now();
  if (record->minor_wait != NULL)
    abort();
  record->minor_wait = &pending;
  minor_waiters = &pending;
  __real_luaQ_wait(L, mutex, changed, waiters);
  record->minor_wait = NULL;
  if (pending.wake_end != 0) {
    uint64_t publish = pending.wake_end - pending.wake_start;
    uint64_t restored = now();
    record->minor_woken++;
    record->minor_before_wake_ns += pending.wake_start - started;
    record->minor_during_wake_ns += publish;
    record->minor_after_wake_ns += restored - pending.wake_end;
    if (pending.dispatched != 0) {
      uint64_t dispatch = pending.dispatched > pending.wake_end
                              ? pending.dispatched
                              : pending.wake_end;
      record->minor_fiber_woken++;
      record->minor_dispatch_ns += dispatch - pending.wake_end;
      record->minor_restore_ns += restored - dispatch;
    }
    record->minor_wake_batches += pending.first;
    if (pending.first)
      record->minor_wake_ns += publish;
  } else {
    struct minor_wait **link = &minor_waiters;
    while (*link != &pending)
      link = &(*link)->next;
    *link = pending.next;
  }
}

void __real_luaCT_pause(LuaFiber *);
void __wrap_luaCT_pause(LuaFiber *fiber) {
  struct minor_wait *wait = NULL;
  LuaExecution *execution = &fiber->execution;
  if (execution->scheduler != NULL &&
      &execution->scheduler->global->minor_waiters == minor_queue) {
    const LuaScheduledTask *task = execution->context;
    if (task->waiter != NULL) {
      GcProbe *record = luthr_policy_get_context(execution->policy);
      if (record != NULL)
        wait = record->minor_wait;
    }
  }
  __real_luaCT_pause(fiber);
  if (wait != NULL)
    wait->dispatched = now();
}

static void probewait(lua_State *L, pthread_mutex_t *mutex,
                      pthread_cond_t *changed, LuaWaiter **waiters,
                      void (*wait)(lua_State *, pthread_mutex_t *,
                                   pthread_cond_t *, LuaWaiter **)) {
  GcProbe *record = probe(L);
  struct metadata_wait pending = {0};
  uint64_t started = 0;
  int category = 0;
  if (record != NULL && waiters == minor_queue) {
    waitminor(L, record, mutex, changed, waiters);
    return;
  }
  if (record != NULL && mutex == &G(L)->allocator.mutex) {
    started = now();
    category = 4;
  } else if (record != NULL && mutex == &G(L)->world.mutex) {
    started = now();
    if (luaW_stopped(&G(L)->world) && luaQ_isowner(&G(L)->world.collector))
      category = 1;
    else if (L->heap_waiting)
      category = 2;
    else if (luaW_stopped(&G(L)->world))
      category = 3;
  }
  if (category == 2 && host != NULL && G(L) == G(host)) {
    pending.waiters = waiters;
    pending.world = &G(L)->world;
    pending.owner = luaX_token(L);
    luaX_checksync(pthread_mutex_lock(&metadata_probe_mutex));
    pending.next = metadata_waiters;
    metadata_waiters = &pending;
    luaX_checksync(pthread_mutex_unlock(&metadata_probe_mutex));
  }
  wait(L, mutex, changed, waiters);
  if (pending.waiters != NULL) {
    struct metadata_wait **link;
    luaX_checksync(pthread_mutex_lock(&metadata_probe_mutex));
    link = &metadata_waiters;
    while (*link != &pending) {
      if (*link == NULL)
        abort();
      link = &(*link)->next;
    }
    *link = pending.next;
    luaX_checksync(pthread_mutex_unlock(&metadata_probe_mutex));
    if (pending.granted != 0) {
      uint64_t elapsed = now() - pending.granted;
      record->metadata_handoffs++;
      record->metadata_handoff_ns += elapsed;
      if (record->metadata_handoff_max_ns < elapsed)
        record->metadata_handoff_max_ns = elapsed;
    }
  }
  if (category == 1) {
    record->quiesce_waits++;
    record->quiesce_wait_ns += now() - started;
  } else if (category == 2) {
    record->metadata_waits++;
    record->metadata_wait_ns += now() - started;
  } else if (category == 3) {
    record->mutator_stop_waits++;
    record->mutator_stop_wait_ns += now() - started;
  } else if (category == 4) {
    record->allocator_waits++;
    record->allocator_wait_ns += now() - started;
  }
}

void __wrap_luaQ_wait(lua_State *L, pthread_mutex_t *mutex,
                      pthread_cond_t *changed, LuaWaiter **waiters) {
  probewait(L, mutex, changed, waiters, __real_luaQ_wait);
}

void __wrap_luaQ_waitcarrier(lua_State *L, pthread_mutex_t *mutex,
                             pthread_cond_t *changed, LuaWaiter **waiters) {
  probewait(L, mutex, changed, waiters, __real_luaQ_waitcarrier);
}
