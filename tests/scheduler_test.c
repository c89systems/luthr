#define _GNU_SOURCE
#include "private/aligned.h"
#include "private/require.h"
#include <ldo.h>
#include <errno.h>
#include <lapi.h>
#include <lauxlib.h>
#include <lgc.h>
#include <lscheduler.h>
#include <lstring.h>
#include <ltable.h>
#include <lualib.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define TASKS 12

struct fixture {
  LuaScheduler scheduler;
  LuaScheduledTask tasks[TASKS];
  lua_State *main;
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  pthread_mutex_t idle_mutex;
  pthread_cond_t idle_changed;
  pthread_barrier_t parallel;
  LuaWaiter *waiters;
  unsigned started, seen[TASKS];
  unsigned waiting, native_entered, native_release;
  int hold_creation, creation_entered, release_creation;
  pthread_t destroyer, retired_worker;
  unsigned observe_reap, retired_joins, teardown_joins;
  unsigned admission_pause, admission_paused, admission_release;
  unsigned hold_grant_attach, grant_attach_seen, grant_attach_release;
  int admission_fifo, cancel_grant;
  unsigned pause_hold, pause_seen, pause_release;
  unsigned finalized, nursery_finished;
  uintptr_t spare_pages[16];
  uintptr_t array_storage;
  size_t array_storage_bytes;
  size_t warm_spawn_bytes;
  const void *metatable_under_edit;
  unsigned finalizer_sampled, finalizer_resume;
  unsigned native_callback_done;
  unsigned idle_entries, host_channel_entries;
  lua_State *metadata_peer;
  unsigned metadata_held, metadata_queued, metadata_released;
  unsigned full_stage;
  unsigned trace_mutator_waiting;
  int hold_full;
  size_t live;
  uint64_t poll_time_ns;
  unsigned native_lease_test, native_lease_polls;
  unsigned hash_route, hash_checked;
  int hash_expiry, hash_blocked, hash_release;
  int inspect_polls, shutting_down, parallel_check, deny;
  int expire_spawn_idle;  /* scheduler mutex */
};
static struct fixture *fixture;
static __thread int inspecting;
static __thread int measuring_scheduler;
static __thread unsigned engine_locks, queue_locks;
static unsigned poll_locks, poll_calls;
static pthread_mutex_t *early_wake_queue;
static int fail_mutex = -1, fail_condition = -1, fail_carrier = -1;
static unsigned fail_carrier_block;
static int fail_mapping, fail_protection;
/* One mapping can be released as several independent stacks and a suffix. */
static size_t live_mapping_bytes;
static int observe_idle, observe_recall, simulate_slice, simulate_spawn_idle;
static __thread uint64_t last_clock_ns;
static unsigned recall_waits, recall_timeouts;
static int observe_trace_pause, delay_return;

void *__real_luaM_allocscheduler(lua_State *, size_t);
void *__wrap_luaM_allocscheduler(lua_State *L, size_t size) {
  if ((size == LUA_CARRIER_SMALL * sizeof(LuaCarrier) ||
       size == LUA_CARRIER_BLOCK * sizeof(LuaCarrier)) &&
      __atomic_exchange_n(&fail_carrier_block, 0, __ATOMIC_RELAXED))
    return NULL;
  return __real_luaM_allocscheduler(L, size);
}

__typeof__(luaH_readshortstr) __real_luaH_readshortstr;
int __wrap_luaH_readshortstr(global_State *g, lua_State *L, Table *table,
                             TString *key, TValue *result) {
  struct fixture *f = fixture;
  int ready = __real_luaH_readshortstr(g, L, table, key, result);
  if (ready && f != NULL &&
      __atomic_load_n(&f->metatable_under_edit, __ATOMIC_ACQUIRE) == table &&
      key == g->tmname[TM_GC] &&
      (__atomic_load_n(&L->stack_gate.values, __ATOMIC_RELAXED) &
       LUA_GATE_SHARED_READ)) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    if (!f->finalizer_sampled) {
      f->finalizer_sampled = 1;
      require(pthread_cond_broadcast(&f->changed) == 0);
      while (!f->finalizer_resume)
        require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    }
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  return ready;
}

enum {
  FULL_OLD_READY = 1,
  FULL_PREPARED,
  FULL_NEW_READY,
  FULL_RESUME,
  FULL_COMPLETE
};

void __real_luaC_preparefull(lua_State *);
void __wrap_luaC_preparefull(lua_State *L) {
  struct fixture *f = fixture;
  __real_luaC_preparefull(L);
  if (f == NULL || !f->hold_full || L != f->main)
    return;
  require(pthread_mutex_lock(&f->mutex) == 0);
  if (f->full_stage == FULL_OLD_READY) {
    f->full_stage = FULL_PREPARED;
    require(pthread_cond_broadcast(&f->changed) == 0);
    while (f->full_stage < FULL_RESUME)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  }
  require(pthread_mutex_unlock(&f->mutex) == 0);
}

void __real_luaC_endtask(lua_State *);
void __wrap_luaC_endtask(lua_State *L) {
  struct fixture *f = fixture;
  if (f != NULL && f->tasks[0].root.thread == L) {
    require(luaC_hastaskheap(L));
    f->nursery_finished++;
  }
  __real_luaC_endtask(L);
}

void __real_luaW_attach(lua_State *, LuaWorldScope);
void __wrap_luaW_attach(lua_State *L, LuaWorldScope scope) {
  struct fixture *f = fixture;
  if (f != NULL && f->hold_grant_attach) {
    LuaExecution *execution = luaQ_current();
    if (execution == &f->tasks[1].fiber.execution &&
        __atomic_load_n(&f->tasks[1].native, __ATOMIC_RELAXED) != 0) {
      require(pthread_mutex_lock(&f->mutex) == 0);
      f->grant_attach_seen = 1;
      require(pthread_cond_broadcast(&f->changed) == 0);
      while (!f->grant_attach_release)
        require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
      require(pthread_mutex_unlock(&f->mutex) == 0);
    }
  }
  __real_luaW_attach(L, scope);
}

#if defined(LUTHR_TEST_TIME64_CLOCK)
#define __real_clock_gettime __real___clock_gettime64
#define __wrap_clock_gettime __wrap___clock_gettime64
#define __real_pthread_cond_timedwait __real___pthread_cond_timedwait_time64
#define __wrap_pthread_cond_timedwait __wrap___pthread_cond_timedwait_time64
#endif

int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t clock, struct timespec *time) {
  if (clock == CLOCK_MONOTONIC && fixture != NULL &&
      (luaQ_current() != NULL || fixture->hash_route != 0)) {
    uint64_t ns = __atomic_load_n(&fixture->poll_time_ns, __ATOMIC_RELAXED);
    if (ns != 0) {
      time->tv_sec = (time_t)(ns / 1000000000);
      time->tv_nsec = (long)(ns % 1000000000);
      return 0;
    }
  }
  int status = __real_clock_gettime(clock, time);
  if (!status && (observe_recall || simulate_slice) && clock == CLOCK_MONOTONIC)
    last_clock_ns = (uint64_t)time->tv_sec * 1000000000 + time->tv_nsec;
  return status;
}

/* Compare requested deadlines, independent of host wakeup latency. */
int __real_pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *,
                                  const struct timespec *);
int __wrap_pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                                  const struct timespec *until) {
  if (simulate_spawn_idle && mutex == &fixture->scheduler.mutex &&
      fixture->scheduler.spawn_watcher != NULL &&
      cond == &fixture->scheduler.spawn_watcher->changed) {
    struct timespec now;
    require(__real_clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    require(until->tv_sec - now.tv_sec >= 898 && until->tv_sec - now.tv_sec <= 900);
    if (!fixture->expire_spawn_idle) {
      int status = pthread_cond_wait(cond, mutex);
      if (status != 0) return status;
    }
    return fixture->expire_spawn_idle ? ETIMEDOUT : 0;
  }
  if ((observe_recall || simulate_slice) &&
      mutex == &fixture->scheduler.mutex &&
      fixture->scheduler.slot_watcher != NULL &&
      cond == &fixture->scheduler.slot_watcher->changed) {
    uint64_t deadline = (uint64_t)until->tv_sec * 1000000000 + until->tv_nsec;
    uint64_t interval = deadline - last_clock_ns;
    if (simulate_slice) {
      /* Only the task advances the slice clock. A slow host can wake
       * the watcher before that clock has reached its deadline. */
      uint64_t start =
          __atomic_load_n(&fixture->poll_time_ns, __ATOMIC_ACQUIRE);
      int status = __real_pthread_cond_timedwait(cond, mutex, until);
      if (status == ETIMEDOUT && start != 0 &&
          __atomic_load_n(&fixture->poll_time_ns, __ATOMIC_ACQUIRE) - start <
              interval)
        return 0;
      return status;
    }
    require(interval == 100000);
    recall_waits++;
    int status = __real_pthread_cond_timedwait(cond, mutex, until);
    if (status == ETIMEDOUT)
      recall_timeouts++;
    return status;
  }
  return __real_pthread_cond_timedwait(cond, mutex, until);
}

void __real_luaQ_wait(lua_State *, pthread_mutex_t *, pthread_cond_t *,
                      LuaWaiter **);
void __wrap_luaQ_wait(lua_State *L, pthread_mutex_t *mutex,
                      pthread_cond_t *changed, LuaWaiter **waiters) {
  if (fixture != NULL && L == fixture->metadata_peer &&
      mutex == &G(L)->world.mutex) {
    require(pthread_mutex_lock(&fixture->mutex) == 0);
    fixture->metadata_queued = 1;
    luaQ_wake(&fixture->changed, &fixture->waiters);
    require(pthread_mutex_unlock(&fixture->mutex) == 0);
  }
  __real_luaQ_wait(L, mutex, changed, waiters);
}

/* The scheduler mutex protects publication. A new worker can wait before its
 * pthread is published, and that startup wait does not count as idle. */
static int published_carrier(LuaScheduler *scheduler) {
  pthread_t self = pthread_self();
  unsigned workers = luaSC_workercount(scheduler);
  for (unsigned i = 0; i < workers; i++) {
    if (pthread_equal(self, luaSC_carrier(scheduler, i)->thread))
      return 1;
  }
  return 0;
}

int __real_pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int __wrap_pthread_cond_wait(pthread_cond_t *condition,
                             pthread_mutex_t *mutex) {
  if (delay_return && condition == &fixture->scheduler.reentry_changed) {
    /* Model a descheduled native waiter. Let its peer run up to the
     * scheduling handoff or completion before the waiter can reclaim. */
    struct fixture *f = fixture;
    require(__real_pthread_cond_wait(condition, mutex) == 0);
    require(pthread_mutex_unlock(mutex) == 0);
    while (!luaSC_runnable(&f->scheduler) &&
           !__atomic_load_n(&f->tasks[2].complete, __ATOMIC_ACQUIRE))
      sched_yield();
    return pthread_mutex_lock(mutex);
  }
  if (observe_idle && mutex == &fixture->scheduler.mutex &&
      published_carrier(&fixture->scheduler)) {
    require(pthread_mutex_lock(&fixture->idle_mutex) == 0);
    fixture->idle_entries++;
    if (condition == &fixture->scheduler.changed)
      fixture->host_channel_entries++;
    require(pthread_cond_broadcast(&fixture->idle_changed) == 0);
    require(pthread_mutex_unlock(&fixture->idle_mutex) == 0);
  }
  if (observe_trace_pause && condition == &G(fixture->main)->world.rendezvous) {
    LuaExecution *execution = luaQ_current();
    require(execution == &fixture->tasks[1].fiber.execution);
    require(execution->managed_depth == 1 && execution->allocation_cache);
    __atomic_store_n(&fixture->waiting, 1, __ATOMIC_RELEASE);
  }
  if ((observe_trace_pause & LUA_WORLD_RETAIN_MUTATORS) &&
      condition == &G(fixture->main)->world.resumed) {
    LuaExecution *execution = luaQ_current();
    require(execution == &fixture->tasks[0].fiber.execution);
    require(execution->managed_depth == 1 && execution->allocation_cache);
    require(pthread_mutex_lock(&fixture->mutex) == 0);
    fixture->trace_mutator_waiting = 1;
    require(pthread_cond_broadcast(&fixture->changed) == 0);
    require(pthread_mutex_unlock(&fixture->mutex) == 0);
  }
  return __real_pthread_cond_wait(condition, mutex);
}

void *__real_mmap(void *, size_t, int, int, int, off_t);
void *__wrap_mmap(void *address, size_t size, int protection, int flags, int fd,
                  off_t offset) {
  void *mapping;
  if (fail_mapping) {
    fail_mapping = 0;
    errno = ENOMEM;
    return MAP_FAILED;
  }
  mapping = __real_mmap(address, size, protection, flags, fd, offset);
  if (mapping != MAP_FAILED)
    __atomic_fetch_add(&live_mapping_bytes, size, __ATOMIC_RELAXED);
  return mapping;
}
int __real_mprotect(void *, size_t, int);
int __wrap_mprotect(void *address, size_t size, int protection) {
  if (fail_protection && --fail_protection == 0) {
    errno = ENOMEM;
    return -1;
  }
  return __real_mprotect(address, size, protection);
}
int __real_munmap(void *, size_t);
int __wrap_munmap(void *address, size_t size) {
  int status = __real_munmap(address, size);
  if (status == 0)
    __atomic_fetch_sub(&live_mapping_bytes, size, __ATOMIC_RELAXED);
  return status;
}

static int fail_at(int *counter) {
  if (*counter < 0)
    return 0;
  if (*counter == 0) {
    *counter = -1;
    return 1;
  }
  --*counter;
  return 0;
}
int __real_pthread_mutex_init(pthread_mutex_t *, const pthread_mutexattr_t *);
int __wrap_pthread_mutex_init(pthread_mutex_t *mutex,
                              const pthread_mutexattr_t *attributes) {
  return fail_at(&fail_mutex) ? EAGAIN
                              : __real_pthread_mutex_init(mutex, attributes);
}
int __real_pthread_cond_init(pthread_cond_t *, const pthread_condattr_t *);
int __wrap_pthread_cond_init(pthread_cond_t *condition,
                             const pthread_condattr_t *attributes) {
  return fail_at(&fail_condition)
             ? EAGAIN
             : __real_pthread_cond_init(condition, attributes);
}
int __real_pthread_create(pthread_t *, const pthread_attr_t *,
                          void *(*)(void *), void *);
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
                          void *(*entry)(void *), void *argument) {
  struct fixture *f = fixture;
  if (f != NULL && f->hold_creation) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->creation_entered = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
    while (!f->release_creation)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  return fail_at(&fail_carrier)
             ? EAGAIN
             : __real_pthread_create(thread, attributes, entry, argument);
}

int __real_pthread_join(pthread_t, void **);
int __wrap_pthread_join(pthread_t thread, void **result) {
  struct fixture *f = fixture;
  if (f != NULL && __atomic_load_n(&f->observe_reap, __ATOMIC_ACQUIRE)) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    if (!pthread_equal(pthread_self(), f->destroyer)) {
      require(pthread_equal(thread, f->retired_worker));
      require(++f->retired_joins == 1);
      require(pthread_cond_broadcast(&f->changed) == 0);
      while (f->teardown_joins == 0)
        require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    } else {
      if (f->teardown_joins == 0)
        require(!pthread_equal(thread, f->retired_worker));
      require(++f->teardown_joins <= 2);
      require(pthread_cond_broadcast(&f->changed) == 0);
    }
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  return __real_pthread_join(thread, result);
}

int __real_pthread_mutex_lock(pthread_mutex_t *);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
  struct fixture *f = fixture;
  if (inspecting)
    __atomic_fetch_add(&poll_locks, 1, __ATOMIC_RELAXED);
  if (measuring_scheduler) {
    if (mutex == &f->scheduler.mutex)
      engine_locks++;
    for (unsigned i = 0; i < f->scheduler.config.slots; i++)
      if (mutex == &f->scheduler.slots[i].mutex)
        queue_locks++;
  }
  if (f != NULL && f->admission_pause && mutex == &f->scheduler.native_mutex &&
      luaQ_current() == &f->tasks[1].fiber.execution) {
    require(__real_pthread_mutex_lock(&f->mutex) == 0);
    f->admission_paused = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
    while (!f->admission_release)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  return __real_pthread_mutex_lock(mutex);
}

static void meet_peer(void) {
  int status = pthread_barrier_wait(&fixture->parallel);
  require(status == 0 || status == PTHREAD_BARRIER_SERIAL_THREAD);
}

static __thread lua_State *pause_seal;

/* Another carrier can take the recipient as soon as the queue unlocks.
 * Check the accounting at that boundary, before either carrier can race. */
int __real_pthread_mutex_unlock(pthread_mutex_t *);
int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex) {
  /* Stop full collection after publishing its requests, before it
   * borrows the admitted stack. Retraction must retire the request. */
  if (pause_seal != NULL && mutex == &G(pause_seal)->world.mutex &&
      __atomic_load_n(&pause_seal->task_seal_requested, __ATOMIC_ACQUIRE)) {
    pause_seal = NULL;
    require(__real_pthread_mutex_unlock(mutex) == 0);
    meet_peer();
    meet_peer();
    return 0;
  }
  if (mutex == __atomic_load_n(&early_wake_queue, __ATOMIC_ACQUIRE)) {
    LuaScheduler *s = &fixture->scheduler;
    LuaScheduledTask *tail = s->slots[0].tail;
    if (tail && tail->root.detached && tail->early_wakes) {
      require(__atomic_load_n(&s->pending_ready, __ATOMIC_ACQUIRE) == 0);
      __atomic_store_n(&early_wake_queue, NULL, __ATOMIC_RELEASE);
    }
  }
  return __real_pthread_mutex_unlock(mutex);
}

void __real_luaQ_wakewaiter(LuaWaiter *);
void __wrap_luaQ_wakewaiter(LuaWaiter *waiter) {
  struct fixture *f = fixture;
  if (f->cancel_grant && waiter->execution == &f->tasks[1].fiber.execution) {
    require(f->tasks[1].native);
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->admission_paused = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
    while (!f->admission_release)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  __real_luaQ_wakewaiter(waiter);
}
void __real_luaX_poll(lua_State *);
void __wrap_luaX_poll(lua_State *L) {
  LuaExecution *execution = luaQ_current();
  struct fixture *f = fixture;
  LuaCarrier *route = NULL;
  unsigned lease_poll = 0;
  if (f->hash_expiry && execution == &f->tasks[0].fiber.execution &&
      isLua(L->ci)) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    if (!f->hash_blocked) {
      f->hash_blocked = 1;
      require(pthread_cond_broadcast(&f->changed) == 0);
      while (!f->hash_release)
        require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    }
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  if (f->hash_route != 0 &&
      execution == &f->tasks[f->hash_route - 1].fiber.execution &&
      !f->hash_checked && isLua(L->ci) && execution->native_depth == 0) {
    LuaScheduledTask *task = execution->context;
    LuaScheduler *s = &f->scheduler;
    unsigned index = task->carrier->index == 0 ? 1 : 0;
    const void *cell = (void *)(uintptr_t)((index + s->config.slots) * 64);
    for (unsigned i = 0; i < 3; i++)
      luaSC_writeconflict(L, cell);
    require(task->write_carrier == NULL);
    luaSC_writeconflict(L, cell);
    require(task->write_move && task->write_carrier->index == index);
    route = task->write_carrier;
    if (f->hash_expiry) {
      route = f->tasks[0].carrier;
      require(route != NULL && route != task->carrier);
      require(__atomic_load_n(&route->reserved, __ATOMIC_ACQUIRE) == NULL);
      task->write_carrier = route;
    } else if (f->hash_route == 2) {
      /* The occupied carrier can change while the destination is queued.
       * A native reservation must override the temporary preference. */
      task->write_carrier =
          __atomic_load_n(&f->tasks[0].affinity, __ATOMIC_ACQUIRE);
      require(task->write_carrier != NULL &&
              task->write_carrier != task->carrier);
      route = task->carrier;
    }
    f->hash_checked = 1;
  }
  if (fixture->native_lease_test && execution != NULL &&
      L == fixture->tasks[0].root.thread && fixture->seen[0] && isLua(L->ci) &&
      execution->native_depth == 0 && fixture->native_lease_polls < 2) {
    lease_poll = ++fixture->native_lease_polls;
    if (fixture->native_lease_test == 1 && lease_poll == 2)
      __atomic_fetch_add(&fixture->poll_time_ns, 2000000, __ATOMIC_RELAXED);
  }
  if (fixture->inspect_polls && execution != NULL) {
    inspecting = 1;
    __atomic_fetch_add(&poll_calls, 1, __ATOMIC_RELAXED);
    __real_luaX_poll(L);
    inspecting = 0;
  } else
    __real_luaX_poll(L);
  if (route != NULL) {
    LuaScheduledTask *task = execution->context;
    require(!task->write_move);
    if (f->hash_expiry) {
      struct timespec now;
      require(task->carrier != route);
      require(__real_clock_gettime(CLOCK_MONOTONIC, &now) == 0);
      require((uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec >=
              task->write_deadline);
    } else
      require(task->carrier == route);
  }
  if (lease_poll != 0) {
    LuaScheduler *s = &fixture->scheduler;
    require(pthread_mutex_lock(&s->native_mutex) == 0);
    require((s->native_waiters.head != NULL) == (lease_poll == 1));
    require(pthread_mutex_unlock(&s->native_mutex) == 0);
  }
  if (fixture->metadata_peer != NULL && L == fixture->tasks[0].root.thread) {
    require(pthread_mutex_lock(&fixture->mutex) == 0);
    if (fixture->metadata_released && !fixture->pause_release) {
      /* The first handoff poll ran while the recipient's context was still
       * unpublished. Queue that recipient before allowing Lua to continue. */
      LuaScheduler *s = &fixture->scheduler;
      require(fixture->pause_seen);
      fixture->pause_release = 1;
      require(pthread_cond_broadcast(&fixture->changed) == 0);
      require(pthread_mutex_unlock(&fixture->mutex) == 0);
      require(pthread_mutex_lock(&s->mutex) == 0);
      while (luaSC_runnable(s) == 0)
        require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
      require(pthread_mutex_unlock(&s->mutex) == 0);
    } else
      require(pthread_mutex_unlock(&fixture->mutex) == 0);
  }
}
void __real_luaCT_pause(LuaFiber *);
void __wrap_luaCT_pause(LuaFiber *fiber) {
  struct fixture *f = fixture;
  LuaScheduledTask *task = fiber->execution.context;
  if (task->waiter != NULL &&
      ((f->pause_hold &&
        (!f->admission_fifo ||
         task->waiter->queue == &f->scheduler.native_waiters)) ||
       task->root.thread == f->metadata_peer)) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    if (!f->pause_seen) {
      f->pause_seen = 1;
      require(pthread_cond_broadcast(&f->changed) == 0);
      while (!f->pause_release)
        require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    }
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  __real_luaCT_pause(fiber);
}

static void initwithstate(struct fixture *f, unsigned slots, unsigned native,
                          lua_State *L) {
  LuaSchedulerConfig config = {.slots = slots,
                               .carriers = slots + native,
                               .native_limit = native,
                               .quantum_polls = 1,
                               .callback_limit = 1};
  fixture = f;
  f->main = L;
  require(f->main != NULL);
  luaL_openlibs(f->main);
  require(pthread_mutex_init(&f->mutex, NULL) == 0);
  require(pthread_cond_init(&f->changed, NULL) == 0);
  if (observe_idle) {
    require(pthread_mutex_init(&f->idle_mutex, NULL) == 0);
    require(pthread_cond_init(&f->idle_changed, NULL) == 0);
  }
  require(luaSC_init(f->main, &f->scheduler, &config) == 0);
  require(luaSC_workercount(&f->scheduler) == slots + 1);
  if (slots == 2) {
    f->parallel_check = 1;
    require(pthread_barrier_init(&f->parallel, NULL, 2) == 0);
  }
}

static void initlimits(struct fixture *f, unsigned slots, unsigned native) {
  initwithstate(f, slots, native, luaL_newstate());
}

static void init(struct fixture *f, unsigned slots) { initlimits(f, slots, 1); }

static void finish(struct fixture *f) {
  require(luaSC_destroy(f->main, &f->scheduler) == 0);
  require(f->main->l_G->slot_caches == NULL);
  lua_close(f->main);
  if (observe_idle) {
    require(pthread_cond_destroy(&f->idle_changed) == 0);
    require(pthread_mutex_destroy(&f->idle_mutex) == 0);
  }
  require(pthread_cond_destroy(&f->changed) == 0);
  require(pthread_mutex_destroy(&f->mutex) == 0);
  if (f->parallel_check)
    require(pthread_barrier_destroy(&f->parallel) == 0);
}

static void managed(lua_State *L, const char *name, lua_CFunction function) {
  luaQ_pushmanaged(L, function, 0);
  lua_setglobal(L, name);
}

static void submit(struct fixture *f, unsigned i, const char *source, int id) {
  lua_State *L = lua_newthread(f->main);
  require(luaL_loadstring(L, source) == LUA_OK);
  lua_pushinteger(L, id);
  require(luaSC_submit(&f->scheduler, &f->tasks[i], L, 1) == 0);
  lua_pop(f->main, 1); /* only the admitted root retains the task */
}

static void collect_one(struct fixture *f, unsigned i, int expected) {
  int status = -9, results = -9;
  LuaScheduledTask *task = &f->tasks[i];
  luaSC_wait(task);
  require(task->slot == NULL && task->fiber.execution.allocation_cache == NULL);
  require(task->fiber.execution.managed_depth == 0);
  require(task->fiber.execution.native_depth == 0);
  int top = lua_gettop(f->main);
  require(luaSC_collect(f->main, task, &status, &results) == LUA_OK);
  require(status == expected && results == 1 && lua_gettop(f->main) == top + 1);
  require(luaSC_collect(f->main, task, &status, &results) == LUA_TK_COLLECTED);
  require(lua_gettop(f->main) == top + 1);
}

static lua_Integer collect(struct fixture *f, unsigned i) {
  collect_one(f, i, LUA_OK);
  require(lua_isinteger(f->main, -1));
  lua_Integer value = lua_tointeger(f->main, -1);
  lua_pop(f->main, 1);
  return value;
}

static void collect_stopped(struct fixture *f, unsigned i) {
  collect_one(f, i, LUA_ERRRUN);
  require(f->tasks[i].root.stop_delivered);
  require(lua_type(f->main, -1) == LUA_TSTRING &&
          strcmp(lua_tostring(f->main, -1), "task stopped") == 0);
  lua_pop(f->main, 1);
}

static int metadata_owner(lua_State *L) {
  struct fixture *f = fixture;
  lua_lock(L);
  luaW_heapenter(L);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->metadata_held = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  /* Keep ownership while the peer queues; this controlled internal wait
   * releases the sole execution slot without running a GC-dependent action. */
  while (!f->metadata_queued)
    luaQ_wait(L, &f->mutex, &f->changed, &f->waiters);
  while (!f->pause_seen)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  luaW_heapleave(L);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->metadata_released = 1;
  require(pthread_mutex_unlock(&f->mutex) == 0);
  lua_unlock(L);
  return 0;
}

static int metadata_need(lua_State *L) {
  lua_lock(L);
  luaW_heapenter(L);
  luaW_heapleave(L);
  lua_unlock(L);
  return 0;
}

static void metadata_progress(struct fixture *f, unsigned quantum_polls) {
  lua_State *owner, *peer;
  if (quantum_polls == 0)
    f->poll_time_ns = 1; /* require a requested handoff */
  init(f, 1);
  f->scheduler.config.quantum_polls = quantum_polls;
  managed(f->main, "metadata_owner", metadata_owner);
  managed(f->main, "metadata_need", metadata_need);
  lua_pushboolean(f->main, 0);
  lua_setglobal(f->main, "metadata_ready");
  owner = lua_newthread(f->main);
  peer = lua_newthread(f->main);
  require(luaL_loadstring(
              owner, "metadata_owner(); "
                     "for i=1,2000000 do "
                     "if metadata_ready then return 1 end end; "
                     "error('metadata recipient did not progress')") == LUA_OK);
  require(
      luaL_loadstring(peer, "metadata_need(); metadata_ready=true; return 2") ==
      LUA_OK);
  f->metadata_peer = peer;
  lua_gc(f->main, LUA_GCSTOP);
  require(luaSC_submit(&f->scheduler, &f->tasks[0], owner, 0) == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->metadata_held)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(luaSC_submit(&f->scheduler, &f->tasks[1], peer, 0) == 0);
  require(collect(f, 0) == 1);
  require(collect(f, 1) == 2);
  f->metadata_peer = NULL;
  finish(f);
}

static int started(lua_State *L) {
  unsigned id = (unsigned)lua_tointeger(L, 1);
  LuaExecution *execution = luaQ_current();
  LuaScheduledTask *task = execution->context;
  require(id < TASKS && task->slot != NULL);
  require(execution->allocation_cache == &task->slot->allocation);
  require(__atomic_fetch_add(&fixture->seen[id], 1, __ATOMIC_RELAXED) == 0);
  __atomic_fetch_add(&fixture->started, 1, __ATOMIC_RELEASE);
  if (fixture->parallel_check && id < 2) {
    LuaWorldScope world = luaW_suspendapi();
    meet_peer();
    luaW_restoreapi(world);
  }
  return 0;
}

static int all_started(lua_State *L) {
  lua_pushboolean(L, __atomic_load_n(&fixture->started, __ATOMIC_ACQUIRE) ==
                         TASKS);
  return 1;
}

static int finalize(lua_State *L) {
  (void)L;
  __atomic_fetch_add(&fixture->finalized, 1, __ATOMIC_RELAXED);
  return 0;
}

static int mark_running(lua_State *L) {
  struct fixture *f = fixture;
  (void)L;
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->waiting = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  return 0;
}

enum { SLICE_PEERS = 3 };

static void wait_slice_peers(lua_State *L) {
  while (luaSC_runnable(&fixture->scheduler) < SLICE_PEERS)
    luaX_pollrequests(L);
}

static int poll_slice(lua_State *L) {
  struct fixture *f = fixture;
  uint64_t slice_ns = (uint64_t)luaL_checkinteger(L, 1);
  lua_lock(L);
  wait_slice_peers(L);
  /* Repeated polls keep the current task until its slice expires. */
  for (unsigned i = 0; i < 16; i++)
    luaQ_poll(L);
  __atomic_fetch_add(&f->poll_time_ns, slice_ns - 1, __ATOMIC_RELAXED);
  luaQ_poll(L);
  require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == 0);
  __atomic_fetch_add(&f->poll_time_ns, 1, __ATOMIC_RELAXED);
  luaQ_poll(L);
  /* Already queued peers run before the preempted task resumes. */
  for (unsigned i = 1; i <= SLICE_PEERS; i++)
    require(__atomic_load_n(&f->seen[i], __ATOMIC_ACQUIRE) == 1);
  lua_unlock(L);
  return 0;
}

static int poll_retained(lua_State *L) {
  struct fixture *f = fixture;
  int grew = lua_toboolean(L, 1);
  int first = lua_toboolean(L, 2);
  unsigned peer = (unsigned)lua_tointeger(L, 3);
  lua_lock(L);
  if (!grew) {
    wait_slice_peers(L);
    luaQ_poll(L);
  } else if (first) {
    /* One suspended heap still allows the full first turn. With two,
     * the last waiting peer must run even while the clock is frozen. */
    if (peer < 2) {
      require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == peer);
      __atomic_fetch_add(&f->poll_time_ns, 250000, __ATOMIC_RELAXED);
    }
    luaQ_poll(L);
    require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == SLICE_PEERS);
  } else {
    __atomic_fetch_add(&f->poll_time_ns, 10000000, __ATOMIC_RELAXED);
    luaQ_poll(L);
    require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == 0);
    __atomic_fetch_add(&f->poll_time_ns, 30000000, __ATOMIC_RELAXED);
    luaQ_poll(L);
    require(__atomic_load_n(&f->seen[1], __ATOMIC_ACQUIRE) == 1);
    require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == 1);
    /* A resumed continuation can finish a read-only traversal. Upon expiry
     * without heap growth it returns to FIFO, even with the graph held. */
    luaQ_poll(L);
    __atomic_fetch_add(&f->poll_time_ns, 10000000, __ATOMIC_RELAXED);
    luaQ_poll(L);
    require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == 1);
    __atomic_fetch_add(&f->poll_time_ns, 30000000, __ATOMIC_RELAXED);
    luaQ_poll(L);
    require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == SLICE_PEERS);
  }
  lua_unlock(L);
  return 0;
}

static int begin_native_slice(lua_State *L) {
  lua_newuserdatauv(L, 32, 0);
  luaL_setmetatable(L, "native.resource");
  __atomic_store_n(&fixture->poll_time_ns, 1, __ATOMIC_RELEASE);
  mark_running(L);
  lua_lock(L);
  wait_slice_peers(L);
  luaQ_poll(L);
  lua_unlock(L);
  return 1;
}

static int advance_native_slice(lua_State *L) {
  uint64_t delta = (uint64_t)luaL_checkinteger(L, 1);
  require(__atomic_load_n(&fixture->started, __ATOMIC_ACQUIRE) == 0);
  lua_lock(L);
  __atomic_fetch_add(&fixture->poll_time_ns, delta, __ATOMIC_RELAXED);
  L->poll_remaining = 1; /* poll back in Lua after this native return */
  lua_unlock(L);
  return 0;
}

static int check_native_slice(lua_State *L) {
  require(__atomic_load_n(&fixture->started, __ATOMIC_ACQUIRE) == SLICE_PEERS);
  lua_pushinteger(L, 10);
  return 1;
}

static int hold_second_permit(lua_State *L) {
  struct fixture *f = fixture;
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->seen[5] = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->admission_release)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  lua_pushinteger(L, 66);
  return 1;
}

static void occupy_second_permit(struct fixture *f) {
  lua_pushcfunction(f->main, hold_second_permit);
  lua_setglobal(f->main, "hold_second_permit");
  submit(f, 5, "return hold_second_permit()", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->seen[5])
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
}

static void release_second_permit(struct fixture *f) {
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->admission_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 5) == 66);
}

static int expire_bypass(lua_State *L) {
  /* The queue deadline uses real time outside the running Lua fiber.
   * Keep the slot until the first skipped peer's 20 ms limit passes. */
  struct timespec delay = {0, 21000000};
  (void)L;
  require(__atomic_load_n(&fixture->started, __ATOMIC_ACQUIRE) == 0);
  while (nanosleep(&delay, &delay) != 0)
    require(errno == EINTR);
  return 0;
}

static int check_bypass(lua_State *L) {
  /* The deadline belongs to the skipped head. Later peers get their own. */
  require(__atomic_load_n(&fixture->seen[1], __ATOMIC_ACQUIRE) == 1);
  lua_pushinteger(L, 10);
  return 1;
}

static void *backing(void *context, void *block, size_t old, size_t size);

static int poll_large_peer(lua_State *L) {
  struct fixture *f = fixture;
  lua_lock(L);
  __atomic_fetch_add(&f->poll_time_ns, 250000, __ATOMIC_RELAXED);
  luaQ_poll(L);
  require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == 1);
  __atomic_fetch_add(&f->poll_time_ns, 1749999, __ATOMIC_RELAXED);
  luaQ_poll(L);
  require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == 1);
  __atomic_fetch_add(&f->poll_time_ns, 1, __ATOMIC_RELAXED);
  luaQ_poll(L);
  require(__atomic_load_n(&f->started, __ATOMIC_ACQUIRE) == SLICE_PEERS);
  lua_unlock(L);
  return 0;
}

enum slice_kind { NORMAL, RETAINED, NATIVE, NATIVE_OVERLAP, LARGE_PEER };

static void timed_slice(struct fixture *f, int continuation,
                        enum slice_kind kind) {
  const char *chunk = "mark_running(); poll_slice(...); return 10";
  int overlap = kind == NATIVE_OVERLAP;
  f->poll_time_ns = overlap ? 0 : 1;
  simulate_slice = kind == NATIVE || overlap;
  if (kind == LARGE_PEER)
    initwithstate(f, 1, 1, lua_newstate(backing, f, 42));
  else
    initlimits(f, 1, overlap ? 2 : 1);
  f->scheduler.config.quantum_polls = 0;
  if (kind == NATIVE || overlap) {
    require(luaL_newmetatable(f->main, "native.resource"));
    lua_pushcfunction(f->main, finalize);
    lua_setfield(f->main, -2, "__gc");
    lua_pop(f->main, 1);
    managed(f->main, "begin_native_slice", begin_native_slice);
    managed(f->main, "check_native_slice",
            overlap ? check_bypass : check_native_slice);
    lua_pushcfunction(f->main, advance_native_slice);
    lua_setglobal(f->main, "advance");
    chunk = "local resource=begin_native_slice(); "
            "advance(250000); advance(9749999); advance(1); "
            "return check_native_slice(resource)";
    if (overlap) {
      managed(f->main, "expire_bypass", expire_bypass);
      occupy_second_permit(f);
      /* Provision the second permit before queueing fresh peers. */
      chunk =
          "advance(0); local resource=begin_native_slice(); "
          "advance(10000000); expire_bypass(); "
          "advance(0); advance(10000000); return check_native_slice(resource)";
    }
  } else if (kind != NORMAL) {
    if (kind == LARGE_PEER)
      managed(f->main, "poll_large_peer", poll_large_peer);
    if (continuation)
      chunk = "coroutine.yield(); mark_running(); poll_retained(false); "
              "local rows={}; for i=1,8192 do rows[i]={i,i+1} end; "
              "poll_retained(true); return rows[8192][2]-8183";
    else
      chunk = "mark_running(); poll_retained(false); "
              "local rows={}; for i=1,8192 do rows[i]={i,i+1} end; "
              "poll_retained(true,true); return rows[8192][2]-8183";
    managed(f->main, "poll_retained", poll_retained);
  } else {
    if (continuation)
      chunk = "coroutine.yield(); mark_running(); poll_slice(...); return 10";
    lua_gc(f->main, LUA_GCSTOP);
    managed(f->main, "poll_slice", poll_slice);
  }
  managed(f->main, "started", started);
  managed(f->main, "mark_running", mark_running);
  submit(f, 0, chunk, continuation ? 10000000 : 250000);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (f->waiting == 0)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  for (unsigned i = 1; i <= SLICE_PEERS; i++) {
    const char *peer = "started(...); return ...";
    if (kind == LARGE_PEER && i == 1)
      peer = "started(...); poll_retained(false); local rows={}; "
             "for i=1,8192 do rows[i]={i,i+1} end; "
             "poll_large_peer(); return rows[1][1]";
    if (kind == RETAINED && !continuation && i <= 2)
      peer = "started(...); poll_retained(false); local rows={}; "
             "for i=1,8192 do rows[i]={i,i+1} end; "
             "poll_retained(true,true,...); return rows[...][1]";
    submit(f, i, peer, (int)i);
  }
  require(collect(f, 0) == 10);
  if (overlap)
    release_second_permit(f);
  for (unsigned i = 1; i <= SLICE_PEERS; i++)
    require(collect(f, i) == (lua_Integer)i);
  finish(f);
}

static void fairness(struct fixture *f, unsigned slots, int generational) {
  unsigned i, handoffs = 0;
  init(f, slots);
  if (generational)
    lua_gc(f->main, LUA_GCGEN);
  managed(f->main, "started", started);
  managed(f->main, "all_started", all_started);
  managed(f->main, "finalize", finalize);
  for (i = 0; i < TASKS; i++)
    submit(
        f, i,
        "local id=...; started(id); local t=setmetatable({}, {__gc=finalize}); "
        "local n=0; local function step() n=n+1; t[n%23]=n end; "
        "repeat for i=1,100 do step() end until all_started(); "
        "for i=1,200 do step() end; if id==11 then error(t) end; return "
        "id+1000",
        (int)i);
  for (i = 0; i < TASKS; i++) {
    if (i == 11) {
      collect_one(f, i, LUA_ERRRUN);
      require(lua_istable(f->main, -1));
      for (int j = 0; j < 23; ++j) {
        lua_rawgeti(f->main, -1, j);
        require(lua_isinteger(f->main, -1) &&
                lua_tointeger(f->main, -1) % 23 == j);
        lua_pop(f->main, 1);
      }
      lua_pop(f->main, 1);
    } else
      require(collect(f, i) == (lua_Integer)i + 1000);
    handoffs += f->tasks[i].handoffs;
  }
  require(f->started == TASKS && handoffs != 0);
  require(luaSC_submitted(&f->scheduler) == TASKS &&
          f->scheduler.tasks == NULL);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(f->finalized == TASKS);
  finish(f);
}

static int retained_ready(lua_State *L) {
  struct fixture *f = fixture;
  lua_lock(L);
  luaQ_poll(L);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->waiting++;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  while (!__atomic_load_n(&f->native_release, __ATOMIC_ACQUIRE)) {
    luaX_pollrequests(L);
    sched_yield();
  }
  lua_unlock(L);
  return 0;
}

static void retained_fairness(struct fixture *f) {
  init(f, 2);
  f->scheduler.config.quantum_polls = 0;
  lua_gc(f->main, LUA_GCGEN);
  managed(f->main, "started", started);
  managed(f->main, "all_started", all_started);
  managed(f->main, "retained_ready", retained_ready);
  for (unsigned i = 0; i < 2; ++i)
    submit(f, i,
           "started(...); local rows={}; "
           "for i=1,8192 do rows[i]={i,i+1} end; retained_ready(); "
           "while not all_started() do coroutine.yield() end; "
           "return rows[8192][2]",
           (int)i);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (f->waiting != 2)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  /* The queued tasks must start while both resident graphs remain live. */
  for (unsigned i = 2; i < TASKS; ++i)
    submit(f, i, "started(...); return ...", (int)i);
  __atomic_store_n(&f->native_release, 1, __ATOMIC_RELEASE);
  for (unsigned i = 2; i < TASKS; ++i)
    require(collect(f, i) == (lua_Integer)i);
  for (unsigned i = 0; i < 2; ++i)
    require(collect(f, i) == 8193);
  finish(f);
}

static void no_requests(struct fixture *f) {
  init(f, 1);
  /* Measure idle polling without an outstanding collector-assistance job. */
  lua_gc(f->main, LUA_GCCOLLECT);
  lua_gc(f->main, LUA_GCSTOP);
  f->inspect_polls = 1;
  submit(f, 0, "local n=0; for i=1,10000 do n=n+i end; return n", 0);
  require(collect(f, 0) == 50005000);
  require(poll_calls > 10 && poll_locks == 0);
  require(f->tasks[0].handoffs == 0);
  finish(f);
}

static int event_wait(lua_State *L) {
  struct fixture *f = fixture;
  LuaWorldScope world = luaW_suspendapi();
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->waiting++;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->native_release) {
    if (luaQ_waitstop(L, &f->mutex, &f->changed, &f->waiters)) {
      require(pthread_mutex_unlock(&f->mutex) == 0);
      lua_lock(L);
      luaTK_checkstop(L);
      abort();
    }
  }
  require(pthread_mutex_unlock(&f->mutex) == 0);
  luaW_restoreapi(world);
  lua_pushinteger(L, 77);
  return 1;
}

static int local_api(lua_State *L) {
  pthread_t carrier = pthread_self();
  lua_Integer sum = 0;
  unsigned i;
  engine_locks = 0;
  measuring_scheduler = 1;
  for (i = 0; i < 2000; i++) {
    lua_pushinteger(L, (lua_Integer)i);
    sum += lua_tointeger(L, -1);
    lua_settop(L, 0);
  }
  measuring_scheduler = 0;
  require(sum == 1999000 && pthread_equal(pthread_self(), carrier));
  require(engine_locks == 0);
  lua_pushinteger(L, sum);
  return 1;
}

static void native_reentry(struct fixture *f) {
  init(f, 1);
  lua_pushcfunction(f->main, local_api);
  lua_setglobal(f->main, "local_api");
  require(pthread_mutex_lock(&f->scheduler.native_mutex) == 0);
  submit(f, 0, "return local_api()", 0);
  luaSC_wait(&f->tasks[0]);
  require(pthread_mutex_unlock(&f->scheduler.native_mutex) == 0);
  require(collect(f, 0) == 1999000);
  require(f->scheduler.native_peak == 1 && (uint32_t)f->scheduler.native == 0);
  require(f->scheduler.reentry_waiting == 0);
  finish(f);
}

static int replaced_callback(lua_State *L) {
  if (lua_tointeger(L, 2) == 400) {
    /* A shared field can change to a Lua closure without a rehash. */
    lua_getglobal(L, "callbacks");
    lua_getglobal(L, "replacement");
    lua_setfield(L, -2, "apply");
    lua_pop(L, 1);
  }
  lua_call(L, 1, 1);
  lua_pushinteger(L, luaL_checkinteger(L, -1) + 10);
  return 1;
}

static int callback_field(lua_State *L) {
  require(lua_isuserdata(L, 1) && strcmp(luaL_checkstring(L, 2), "value") == 0);
  lua_pushinteger(L, 3);
  return 1;
}

static int forwarding_callback(lua_State *L) {
  luaL_checktype(L, 1, LUA_TFUNCTION);
  lua_settop(L, 2);
  lua_Integer i = luaL_checkinteger(L, 2);
  if (i == 200) {
    /* Replace the live target and force a rehash during the call. */
    lua_getglobal(L, "callbacks");
    for (int j = 0; j < 128; j++) {
      lua_pushfstring(L, "key%d", j);
      lua_pushinteger(L, j);
      lua_rawset(L, -3);
    }
    lua_pushcfunction(L, replaced_callback);
    lua_setfield(L, -2, "apply");
    lua_pop(L, 1);
    lua_gc(L, LUA_GCCOLLECT);
  }
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  lua_call(L, 1, 1);
  return 1;
}

static void native_callback(struct fixture *f, int generational) {
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  lua_newtable(f->main);
  lua_pushcfunction(f->main, forwarding_callback);
  lua_setfield(f->main, -2, "apply");
  lua_setglobal(f->main, "callbacks");
  lua_newuserdatauv(f->main, 1, 0);
  lua_newtable(f->main);
  lua_pushcfunction(f->main, callback_field);
  lua_setfield(f->main, -2, "__index");
  lua_setmetatable(f->main, -2);
  lua_setglobal(f->main, "row");
  submit(f, 0,
         "local t=callbacks; local function add(i) return i+1 end "
         "local function run(fn,n) local s=0 "
         "for i=1,n do s=s+t.apply(fn,i) end return s end "
         "local forward=t.apply; "
         "function replacement(fn,i) return fn(i)+20 end "
         "local total=run(add,600); "
         "assert(t.apply==replacement); "
         "t.apply=forward; "
         "assert(not pcall(run,function(x,y) return x+y end,1)); "
         "local calls=0; debug.sethook(function() "
         "if debug.getinfo(2,'f').func==add then calls=calls+1 end end,'c'); "
         "assert(run(add,1)==2); debug.sethook(); assert(calls==1); "
         "local r=row; local s=0; "
         "for i=1,600 do s=s+forward(add,1)+r.value end "
         "assert(s==3000); "
         "return total",
         0);
  require(collect(f, 0) == 180300 + 600 + 200 * 10 + 200 * 20);
  require(f->scheduler.native_peak == 1 && f->scheduler.reentry_waiting == 0);
  finish(f);
}

static int pinned_wait(lua_State *L) {
  LuaCarrierPin pin = {0};
  pthread_t carrier = pthread_self();
  int results;
  require(luaQ_pincarrier(&pin) == LUA_OK);
  results = event_wait(L);
  require(luaQ_pinowner(&pin) && pthread_equal(pthread_self(), carrier));
  luaQ_unpincarrier(&pin);
  return results;
}

static void wake_before_publication(struct fixture *f, int generational) {
  init(f, 1);
  if (generational)
    lua_gc(f->main, LUA_GCGEN);
  managed(f->main, "event_wait", event_wait);
  managed(f->main, "finalize", finalize);
  f->pause_hold = 1;
  submit(f, 0,
         "local t=setmetatable({value=42}, {__gc=finalize}); "
         "local r=event_wait(); return t.value+r",
         0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->pause_seen)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(f->finalized == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_release = 1;
  luaQ_wake(&f->changed, &f->waiters);
  f->pause_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 119);
  require(f->tasks[0].early_wakes == 1 && f->tasks[0].parks == 1);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(f->finalized == 1);
  finish(f);
}

static void detached_wake(struct fixture *f, int early) {
  LuaScheduler *s = &f->scheduler;
  LuaScheduledTask *child;
  init(f, 1);
  s->config.quantum_polls = 0;
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "event_wait", event_wait);
  f->pause_hold = early;
  submit(f, 0,
         "done=coroutine.channel(1); coroutine.spawn(function() "
         "done:send(event_wait()) end); return 42",
         0);
  require(collect(f, 0) == 42);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->waiting || (early && !f->pause_seen))
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(f->waiters != NULL && f->waiters->next == NULL);
  child = f->waiters->execution->context;
  require(child->root.detached);
  /* The predicate keeps this record alive until we send the only wake. */
  if (!early)
    while (!__atomic_load_n(&child->published, __ATOMIC_ACQUIRE))
      sched_yield();
  f->native_release = 1;
  luaQ_wake(&f->changed, &f->waiters);
  if (early) {
    require(__atomic_load_n(&s->pending_ready, __ATOMIC_ACQUIRE) == 1);
    __atomic_store_n(&early_wake_queue, &s->slots[0].mutex, __ATOMIC_RELEASE);
    f->pause_release = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
  }
  require(pthread_mutex_unlock(&f->mutex) == 0);
  submit(f, 1, "return (done:recv())", 0);
  require(collect(f, 1) == 77);
  while (luaSC_spawns(s) != 0)
    sched_yield();
  require(__atomic_load_n(&early_wake_queue, __ATOMIC_ACQUIRE) == NULL);
  require(__atomic_load_n(&s->pending_ready, __ATOMIC_ACQUIRE) == 0);
  finish(f);
}

static void wake_waiters(struct fixture *f) {
  enum { WAITING_TASKS = 7 };
  LuaScheduler *s = &f->scheduler;
  init(f, 2);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "event_wait", event_wait);
  managed(f->main, "pinned_wait", pinned_wait);
  f->pause_hold = 1;
  submit(f, 0, "return event_wait()", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->pause_seen)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  for (unsigned i = 1; i < WAITING_TASKS; i++)
    submit(f, i,
           i == WAITING_TASKS - 1 ? "return pinned_wait()"
                                  : "return event_wait()",
           0);
  require(pthread_mutex_lock(&s->mutex) == 0);
  for (unsigned i = 1; i < WAITING_TASKS; i++)
    while (!f->tasks[i].published)
      require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  require(!f->tasks[0].published);
  require(pthread_mutex_unlock(&s->mutex) == 0);

  require(pthread_mutex_lock(&f->mutex) == 0);
  require(f->waiting == WAITING_TASKS);
  f->native_release = 1;
  engine_locks = queue_locks = 0;
  measuring_scheduler = 1;
  luaQ_wake(&f->changed, &f->waiters);
  measuring_scheduler = 0;
  require(engine_locks == 1 && queue_locks == 2 && f->waiters == NULL);
  f->pause_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);

  for (unsigned i = 0; i < WAITING_TASKS; i++) {
    require(collect(f, i) == 77);
    require(f->tasks[i].early_wakes == (i == 0) && f->tasks[i].parks == 1);
  }
  require(s->pending_ready == 0);
  finish(f);
}

static void wait_native(struct fixture *f, unsigned count) {
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (f->native_entered < count)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(f->native_entered == count);
  require(pthread_mutex_unlock(&f->mutex) == 0);
}

static void release_native(struct fixture *f) {
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
}

static void release_after_peer_starts(struct fixture *f) {
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->waiting)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  f->native_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
}

static int blocked_leaf(lua_State *L) {
  struct fixture *f = fixture;
  (void)L;
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_entered = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->native_release)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  return 0;
}

static int pinned_broadcast_wait(lua_State *L) {
  LuaCarrierPin pin = {0};
  pthread_t carrier = pthread_self();
  require(luaQ_pincarrier(&pin) == LUA_OK);
  lua_call(L, 1, 0);
  require(luaQ_pinowner(&pin) && pthread_equal(pthread_self(), carrier));
  luaQ_unpincarrier(&pin);
  return 0;
}

static void broadcast_fairness(struct fixture *f) {
  int shutdown;
  init(f, 1);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "hold_broadcast_slot", blocked_leaf);
  managed(f->main, "pinned_broadcast_wait", pinned_broadcast_wait);
  require(
      luaL_dostring(
          f->main,
          "local spawn, channel = coroutine.spawn, coroutine.channel; "
          "ready, gate, peer, events = channel(97), channel(), channel(1), "
          "channel(129); "
          "local function receive(i) ready:send(true); "
          "  local _, open=gate:recv(); assert(not open); events:send(i) end; "
          "for i=1,95 do spawn(receive, i) end; "
          "spawn(pinned_broadcast_wait, receive, 96); "
          "spawn(function() ready:send(true); assert(peer:recv()); "
          "events:send(0) end); "
          "for i=1,97 do assert(ready:recv()) end") == LUA_OK);

  /* Hold the only Lua slot while queuing a broadcast followed by both kinds
   * of ordinary work. The observed dispatch order is independent of timing. */
  submit(f, 0, "hold_broadcast_slot(); return 42", 0);
  wait_native(f, 1);

  require(luaL_dostring(f->main, "gate:close(); peer:send(true); "
                                 "for i=97,128 do coroutine.spawn(function() "
                                 "events:send(i) end) end") == LUA_OK);
  release_native(f);

  require(collect(f, 0) == 42);
  require(luaL_dostring(
              f->main,
              "local seen, bulk, ordinary = {}, 0, 0; "
              "local early_spawn, early_peer = false, false; "
              "for i=1,129 do local id = events:recv(); "
              "  assert(id>=0 and id<=128 and not seen[id]); seen[id]=true; "
              "  if id>=1 and id<=95 then bulk=bulk+1; assert(ordinary<33 or "
              "bulk>1); "
              "  elseif id~=96 then ordinary=ordinary+1; "
              "    if bulk<95 then "
              "      if id==0 then early_peer=true else early_spawn=true end "
              "    end "
              "  end "
              "end; assert(early_spawn and early_peer and ordinary==33 and "
              "bulk==95)") == LUA_OK);
  shutdown = luaSC_shutdown(&f->scheduler);
  require(shutdown == LUA_OK || shutdown == LUA_TK_PENDING);
  luaSC_drainspawned(&f->scheduler);
  finish(f);
}

static int park_at_stop(lua_State *L) {
  LuaWorld *world = &G(L)->world;
  mark_running(L);
  while (!luaW_stopped(world))
    sched_yield();
  return event_wait(L);
}

static void stopped_dispatch(struct fixture *f) {
  LuaScheduler *s = &f->scheduler;
  init(f, 1);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "park_at_stop", park_at_stop);
  submit(f, 0, "park_at_stop(); return 42", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->waiting)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  submit(f, 1, "return 43", 0);
  lua_lock(f->main);
  luaW_stop(f->main);
  for (;;) {
    require(pthread_mutex_lock(&s->mutex) == 0);
    if (f->tasks[0].published && s->idle != NULL) {
      /* The dispatcher has had a chance to run the queued task. */
      require(f->tasks[1].dispatches == 0);
      require(pthread_mutex_unlock(&s->mutex) == 0);
      break;
    }
    require(pthread_mutex_unlock(&s->mutex) == 0);
    sched_yield();
  }
  luaW_start(f->main);
  lua_unlock(f->main);
  /* The existing task is parked on its own resource. Only reopening the
   * world can dispatch the fresh task. */
  require(collect(f, 1) == 43);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_release = 1;
  luaQ_wake(&f->changed, &f->waiters);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 42);
  finish(f);
}

static int poll_at_trace_pause(lua_State *L) {
  struct fixture *f = fixture;
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_entered = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  while (!__atomic_load_n(&f->waiting, __ATOMIC_ACQUIRE))
    sched_yield();
  luaX_pollrequests(L);
  return 0;
}

static int close_trace_pause(lua_State *L) {
  luaW_collectenter(L);
  G(L)->world.stop_slots = (unsigned)observe_trace_pause;
  luaW_stop(L);
  luaW_heapleave(L);
  if (observe_trace_pause & LUA_WORLD_RETAIN_MUTATORS) {
    struct fixture *f = fixture;
    require(pthread_mutex_lock(&f->mutex) == 0);
    while (!f->trace_mutator_waiting)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  luaW_start(L);
  return 0;
}

static void trace_pause(struct fixture *f, int retain_mutators) {
  observe_trace_pause = LUA_WORLD_RETAIN_COLLECTOR |
                        (retain_mutators ? LUA_WORLD_RETAIN_MUTATORS : 0);
  init(f, 2);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "poll_at_trace_pause", poll_at_trace_pause);
  managed(f->main, "close_trace_pause", close_trace_pause);
  submit(f, 0, "poll_at_trace_pause(); return 42", 0);
  wait_native(f, 1);
  submit(f, 1, "close_trace_pause(); return 43", 0);
  require(collect(f, 0) == 42);
  require(collect(f, 1) == 43 && f->tasks[1].parks == 0);
  require(!retain_mutators || f->tasks[0].parks == 0);
  finish(f);
}

static int block_binding(lua_State *L) {
  struct fixture *f = fixture;
  pthread_t carrier = pthread_self();
  lua_Integer id = f->admission_fifo ? lua_tointeger(L, 1) : 0;
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_entered++;
  if (f->admission_fifo) {
    require(id >= 0 && id < TASKS);
    f->seen[id] = f->native_entered;
  }
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->native_release)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_equal(carrier, pthread_self()));
  /* Synchronous API reentry happens at native saturation on this carrier. */
  {
    int status =
        luaL_loadstring(L, "local n=0; for i=1,1000 do n=n+i end; return n");
    if (status == LUA_OK)
      status = lua_pcall(L, 0, 1, 0);
    require(status == (f->shutting_down ? LUA_ERRRUN : LUA_OK));
  }
  __atomic_store_n(&f->native_callback_done, 1, __ATOMIC_RELEASE);
  require(pthread_equal(carrier, pthread_self()));
  return 1;
}

static int hold_userdata(lua_State *L) {
  unsigned char *bytes = lua_newuserdatauv(L, 4096, 0);
  bytes[0] = 41;
  bytes[4095] = 1;
  blocked_leaf(L);
  lua_newuserdatauv(L, 4096, 0); /* leave a fresh batch for the task's exit */
  lua_pushinteger(L, bytes[0] + bytes[4095]);
  return 1;
}

static void native_accounting(struct fixture *f, int arm) {
  LuaAllocationDebt withdrawn;
  global_State *g;
  lua_State *owner;
  l_mem total, shared;
  init(f, 1);
  lua_gc(f->main, LUA_GCGEN);
  lua_gc(f->main, LUA_GCSTOP);
  lua_pushcfunction(f->main, hold_userdata);
  lua_setglobal(f->main, "hold_userdata");
  submit(f, 0, "return hold_userdata()", 0);
  wait_native(f, 1);
  owner = f->tasks[0].root.thread;
  g = G(f->main);
  withdrawn.pending = __atomic_load_n(&owner->withdrawn_debt, __ATOMIC_ACQUIRE);
  require(withdrawn.batch.total <= -4096 && withdrawn.batch.shared <= -4096);
  total = gettotalbytes(g) - withdrawn.batch.total;
  shared = getgcbytes(g) - withdrawn.batch.shared;
  if (arm) {
    uint64_t epoch = luaC_traceepoch(g);
    require(lua_gc(f->main, LUA_GCSTEP, (size_t)0) >= 0);
    require(luaC_traceepoch(g) != epoch && g->pacer.start == shared);
  } else {
    l_mem kib = lua_gc(f->main, LUA_GCCOUNT);
    require(kib * 1024 + lua_gc(f->main, LUA_GCCOUNTB) == total);
    require(getgcbytes(g) == shared);
  }
  require(__atomic_load_n(&owner->withdrawn_debt, __ATOMIC_ACQUIRE) == 0);
  release_native(f);
  luaSC_wait(&f->tasks[0]);
  require(__atomic_load_n(&owner->withdrawn_debt, __ATOMIC_ACQUIRE) == 0);
  require(collect(f, 0) == 42);
  finish(f);
}

static void native_progress(struct fixture *f, int shutdown, int nested) {
  unsigned i;
  init(f, 1);
  lua_pushcfunction(f->main, block_binding); /* unchanged foreign binding */
  lua_setglobal(f->main, "block_binding");
  submit(f, 0,
         nested ? "local call=coroutine.wrap(function() coroutine.yield(); "
                  "local result=block_binding(); return result end); "
                  "call(); local result=call(); return result"
                : "return block_binding()",
         0);
  wait_native(f, 1);
  if (nested) {
    lua_State *caller = f->tasks[0].root.thread;
    lua_Debug frame;
    require(lua_status(caller) == LUA_OK);
    require(lua_checkstack(caller, 4096));
    require(lua_getstack(caller, 0, &frame));
    require(lua_getinfo(caller, "Sf", &frame) && strcmp(frame.what, "C") == 0);
    /* Drop the wrapper's capture before the other task collects. */
    lua_pushnil(caller);
    require(lua_setupvalue(caller, -2, 1) != NULL);
    lua_pop(caller, 1);
  }
  for (i = 1; i < 5; i++)
    submit(f, i,
           nested && i == 1
               ? "collectgarbage('collect'); return 500"
               : "local t={}; for i=1,500 do t[i]=i end; return t[500]",
           (int)i);
  for (i = 1; i < 5; i++)
    require(collect(f, i) == 500);
  require(!luaSC_complete(&f->tasks[0]) && f->scheduler.native_peak == 1);
  if (shutdown) {
    f->shutting_down = 1;
    require(luaSC_shutdown(&f->scheduler) == LUA_TK_PENDING);
    require(luaSC_shutdown(&f->scheduler) == LUA_TK_PENDING);
    require(!luaSC_complete(&f->tasks[0]));
    require(luaSC_destroy(f->main, &f->scheduler) == EBUSY);
    {
      lua_State *L = lua_newthread(f->main);
      require(luaL_loadstring(L, "return 42") == LUA_OK);
      require(luaSC_submit(&f->scheduler, &f->tasks[5], L, 0) == ESHUTDOWN);
      require(f->tasks[5].root.phase == LUA_TASK_UNUSED);
      lua_pop(f->main, 1);
    }
  }
  release_native(f);
  if (shutdown)
    collect_stopped(f, 0);
  else
    require(collect(f, 0) == 500500);
  require((uint32_t)f->scheduler.native == 0);
  if (shutdown)
    require(luaSC_shutdown(&f->scheduler) == LUA_OK);
  finish(f);
}

static int native_stop_gate(lua_State *L) {
  struct fixture *f = fixture;
  lua_Integer index = luaL_checkinteger(L, 1);
  require(index == 0 || index == 1);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_entered++;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!(f->native_release & (1u << index)))
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  return 1;
}

static void native_overlapping_stops(struct fixture *f) {
  initlimits(f, 2, 2);
  lua_pushcfunction(f->main, native_stop_gate);
  lua_setglobal(f->main, "native_stop_gate");
  for (unsigned i = 0; i < 2; i++)
    submit(f, i, "local value=native_stop_gate(...); return value", (int)i);
  wait_native(f, 2);
  for (unsigned i = 0; i < 2; i++) {
    require(luaTK_requeststop(&f->tasks[i].root) == LUA_OK);
    require(luaTK_requeststop(&f->tasks[i].root) == LUA_OK);
  }
  for (unsigned i = 0; i < 2; i++) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->native_release |= 1u << i;
    require(pthread_cond_broadcast(&f->changed) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
    luaSC_wait(&f->tasks[i]);
    require(luaTK_hasstops(f->main) == (i == 0));
    collect_stopped(f, i);
    if (i == 0) {
      submit(f, 2, "local function answer() return 42 end; return answer()", 0);
      require(collect(f, 2) == 42);
    }
  }
  require(!luaTK_hasstops(f->main));
  finish(f);
}

static void parallel_native_compensation(struct fixture *f) {
  initlimits(f, 2, 2);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "started", started);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  submit(f, 0, "return block_binding()", 0);
  submit(f, 1, "return block_binding()", 0);
  wait_native(f, 2);

  /* Both managed executions must reach the barrier before either C call
   * returns. Progress in only one reclaimed slot cannot pass this test. */
  submit(f, 2, "started(...); return 42", 0);
  submit(f, 3, "started(...); return 43", 1);
  require(collect(f, 2) == 42);
  require(collect(f, 3) == 43);
  require(luaSC_nativeactive(&f->scheduler) == 2);

  release_native(f);
  require(collect(f, 0) == 500500);
  require(collect(f, 1) == 500500);
  finish(f);
}

static void hash_placement(struct fixture *f, int mode) {
  struct timespec now;
  unsigned worker = mode != 0;
  f->hash_expiry = mode == 2;
  if (!f->hash_expiry) {
    require(__real_clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    f->poll_time_ns = (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
  }
  f->hash_route = worker + 1;
  init(f, 2);
  lua_gc(f->main, LUA_GCSTOP);
  if (mode == 1) {
    lua_pushcfunction(f->main, block_binding);
    lua_setglobal(f->main, "block_binding");
    submit(f, 0, "return block_binding()", 0);
    wait_native(f, 1);
  }
  if (f->hash_expiry) {
    submit(f, 0, "local n=0; for i=1,10000 do n=n+i end; return n", 0);
    require(pthread_mutex_lock(&f->mutex) == 0);
    while (!f->hash_blocked)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  submit(f, worker,
         "local n=0; for i=1,10000 do n=n+i end; "
         "coroutine.yield(); return n",
         0);
  require(collect(f, worker) == 50005000);
  require(f->hash_checked);
  if (mode == 1) {
    require(luaSC_nativeactive(&f->scheduler) == 1);
    release_native(f);
    require(collect(f, 0) == 500500);
  }
  if (f->hash_expiry) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->hash_release = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
    require(collect(f, 0) == 50005000);
  }
  finish(f);
}

static int independently_blocked(lua_State *L) {
  struct fixture *f = fixture;
  unsigned id;
  require(pthread_mutex_lock(&f->mutex) == 0);
  id = f->native_entered++;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!(f->native_release & (1 << id)))
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  /* The native caller may have lost its last slot. Allocating must obtain
   * a current cache borrow before it can return to the interpreter. */
  lua_newtable(L);
  lua_pushinteger(L, 50 + id);
  lua_setfield(L, -2, "value");
  return 1;
}

static int wait_for_native_return(lua_State *L) {
  LuaScheduler *s = &fixture->scheduler;
  mark_running(L);
  while (__atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) == 0)
    sched_yield();
  require(pthread_mutex_lock(&s->mutex) == 0);
  require(s->reentry_waiting == 1);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  return 0;
}

static void native_return_compensation(struct fixture *f, int handoff) {
  unsigned i;
  initlimits(f, 1, 2);
  lua_gc(f->main, LUA_GCSTOP);
  if (handoff)
    managed(f->main, "wait_for_native_return", wait_for_native_return);
  lua_pushcfunction(f->main, independently_blocked);
  lua_setglobal(f->main, "independently_blocked");
  for (i = 0; i < 2; i++) {
    submit(
        f, i,
        handoff && i == 1
            ? "wait_for_native_return(); return independently_blocked().value"
            : "return independently_blocked().value",
        0);
    require(pthread_mutex_lock(&f->mutex) == 0);
    if (handoff && i == 1) {
      while (!f->waiting)
        require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
      /* The second task holds the slot until the first has blocked on its
       * native return. Entering C then has to notify the first task. */
      f->native_release = 1;
      require(pthread_cond_broadcast(&f->changed) == 0);
    }
    while (f->native_entered != i + 1)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  /* The second call took the sole slot to enter C. The first return must
   * proceed now, with no queued Lua work and the second still blocked. */
  release_native(f);
  require(collect(f, 0) == 50);
  require(luaSC_nativeactive(&f->scheduler) == 1);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_release = 3;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 1) == 51);
  finish(f);
}

static void lua_hook_without_native_slot(struct fixture *f, int without_offer) {
  lua_State *observer;
  init(f, 1);
  if (without_offer)
    f->scheduler.slots[0].stack_offer = 0;
  lua_pushcfunction(f->main, blocked_leaf);
  lua_setglobal(f->main, "hook_blocker");
  observer = lua_newthread(f->main);
  require(luaL_loadstring(observer,
                          "local function answer() return 42 end; "
                          "local result=answer(); "
                          "return hook_calls>=2 and result or -1") == LUA_OK);
  require(luaL_loadstring(f->main,
                          "local observer=...; hook_calls=0; "
                          "debug.sethook(observer, function() "
                          "hook_calls=hook_calls+1 end, 'c')") == LUA_OK);
  lua_pushvalue(f->main, -2);
  require(lua_pcall(f->main, 1, 0, 0) == LUA_OK);
  submit(f, 0, "hook_blocker(); return 43", 0);
  wait_native(f, 1);
  require(luaSC_nativeactive(&f->scheduler) == 1);

  require(luaSC_submit(&f->scheduler, &f->tasks[1], observer, 0) == 0);
  lua_pop(f->main, 1);
  require(collect(f, 1) == 42);
  require(luaSC_nativeactive(&f->scheduler) == 1);

  release_native(f);
  require(collect(f, 0) == 43);
  finish(f);
}

static int native_index_method(lua_State *L) {
  const char *key = luaL_checkstring(L, 2);
  require(lua_type(L, 1) == LUA_TUSERDATA);
  if (strcmp(key, "blocked") == 0)
    blocked_leaf(L);
  else if (strcmp(key, "failure") == 0)
    return luaL_error(L, "index failure");
  else if (strcmp(key, "yielded") == 0) {
    lua_pushinteger(L, 42);
    return lua_yield(L, 1);
  }
  lua_pushinteger(L, 41);
  return 1;
}

static int native_index_api(lua_State *L) {
  lua_getfield(L, 1, "yielded");
  return 1;
}

static void native_index_dispatch(struct fixture *f) {
  init(f, 1);
  lua_newuserdatauv(f->main, 1, 0);
  lua_newtable(f->main);
  lua_pushcfunction(f->main, native_index_method);
  lua_setfield(f->main, -2, "__index");
  require(lua_setmetatable(f->main, -2));
  lua_setglobal(f->main, "index_target");
  lua_pushcfunction(f->main, native_index_api);
  lua_setglobal(f->main, "native_index_api");
  submit(
      f, 0,
      "local u=index_target; assert(u.value==41 and u.value==41); "
      "local ok,err=pcall(function() return u.failure end); "
      "assert(not ok and err:find('index failure',1,true)); "
      "local co=coroutine.wrap(function() return u.yielded end); "
      "assert(co()==42 and co(43)==43); "
      "ok,err=pcall(native_index_api,u); "
      "assert(not ok and err:find('yield across a C-call boundary',1,true)); "
      "local old=u.blocked; return old+u.replaced",
      0);
  wait_native(f, 1);
  submit(f, 1,
         "local mt=getmetatable(index_target); mt.__index=nil; "
         "for i=1,300 do mt['grow'..i]=i end; "
         "mt.__index={replaced=10}; collectgarbage('collect'); return 52",
         0);
  require(collect(f, 1) == 52);
  release_native(f);
  require(collect(f, 0) == 51);
  finish(f);
}

static int inspect_leaf_return(lua_State *L) {
  struct fixture *f = fixture;
  lua_State *target = f->tasks[0].root.thread;
  int reservation;
  mark_running(L);
  while (__atomic_load_n(&f->scheduler.reentry_waiting, __ATOMIC_ACQUIRE) == 0)
    sched_yield();
  /* The worker holds the leaf's old slot. The return must leave its stack
   * available for root scanning while it waits for managed capacity. */
  reservation = luaX_tryreserve(target);
  require(reservation == 1);
  luaX_endreserve(target, reservation);
  return 0;
}

static void native_leaf_return(struct fixture *f) {
  init(f, 1);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "inspect_leaf_return", inspect_leaf_return);
  lua_pushcfunction(f->main, blocked_leaf);
  lua_setglobal(f->main, "blocked_leaf");
  submit(f, 0, "blocked_leaf(); return 51", 0);
  wait_native(f, 1);
  submit(f, 1, "inspect_leaf_return(); return 52", 0);
  release_after_peer_starts(f);
  require(collect(f, 0) == 51);
  require(collect(f, 1) == 52);
  finish(f);
}

static int warm_native_permit(lua_State *L) {
  (void)L;
  return 0;
}

static int hold_for_return(lua_State *L) {
  struct fixture *f = fixture;
  int status;
  (void)L;
  /* Release the native caller only once both managed slots are busy. */
  status = pthread_barrier_wait(&f->parallel);
  if (status == PTHREAD_BARRIER_SERIAL_THREAD) {
    release_native(f);
    while (!__atomic_load_n(&f->scheduler.reentry_waiting, __ATOMIC_ACQUIRE))
      sched_yield();
    /* Join the waiter's final slot scan before releasing either slot. */
    require(pthread_mutex_lock(&f->scheduler.mutex) == 0);
    require(pthread_mutex_unlock(&f->scheduler.mutex) == 0);
  } else
    require(status == 0);
  meet_peer();
  return 0;
}

static void return_burst(struct fixture *f, int timed) {
  delay_return = 1;
  f->poll_time_ns = 1; /* the ordinary time slice never expires */
  initlimits(f, 2, 2);
  f->scheduler.config.quantum_polls = timed ? 0 : 1000000;
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "hold", hold_for_return);
  managed(f->main, "inside", warm_native_permit);
  lua_pushcfunction(f->main, blocked_leaf);
  lua_setglobal(f->main, "gate");
  lua_pushcfunction(f->main, warm_native_permit);
  lua_setglobal(f->main, "step");
  submit(f, 0, "gate(); return 40", 0);
  wait_native(f, 1);
  submit(f, 1, "hold(); return 41", 0);
  /* Alternate native and managed calls to return to Lua on every step. */
  submit(f, 2,
         "local s=step; s(); hold(); "
         "for i=1,16 do s(); inside() end; return 42",
         0);
  for (unsigned i = 0; i < 3; i++)
    require(collect(f, i) == (lua_Integer)i + 40);
  require(f->tasks[2].handoffs == (unsigned)timed);
  finish(f);
}

static int hold_for_queued_return(lua_State *L) {
  struct fixture *f = fixture;
  hold_for_return(L);
  if (lua_toboolean(L, 1)) {
    /* Keep one slot occupied until the native task finishes. */
    while (!luaSC_complete(&f->tasks[0]))
      sched_yield();
  } else {
    mark_running(L);
    while (!luaSC_runnable(&f->scheduler))
      sched_yield();
  }
  return 0;
}

static int wait_for_queued_peer(lua_State *L) {
  (void)L;
  while (!luaSC_complete(&fixture->tasks[3]))
    sched_yield();
  return 0;
}

static void queued_native_return(struct fixture *f, int timed) {
  f->poll_time_ns = 1;
  initlimits(f, 2, 2);
  f->scheduler.config.quantum_polls = timed ? 0 : 1000000;
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "hold", hold_for_queued_return);
  lua_pushcfunction(f->main, blocked_leaf);
  lua_setglobal(f->main, "gate");
  lua_pushcfunction(f->main, wait_for_queued_peer);
  lua_setglobal(f->main, "wait_peer");
  /* With a fixed quantum the return keeps its slot until the next C
   * call. The other slot stays occupied, so a worker must notice the
   * stalled offer and run the peer submitted during reentry. */
  submit(f, 0, timed ? "gate(); return 40" : "gate(); wait_peer(); return 40",
         0);
  wait_native(f, 1);
  submit(f, 1, "hold(true); return 41", 0);
  submit(f, 2, "hold(false); return 42", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->waiting)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  /* The return has priority for the released slot. Its own queue entry
   * is gone by the time it can hand off to this peer. */
  submit(f, 3, "return 43", 0);
  for (unsigned i = 0; i < 4; i++)
    require(collect(f, i) == (lua_Integer)i + 40);
  require(f->tasks[0].handoffs == (unsigned)timed);
  finish(f);
}

static int make_argument(lua_State *L) {
  int *value = lua_newuserdatauv(L, sizeof(*value), 0);
  *value = 41;
  return 1;
}

static int observe_arguments(lua_State *L) {
  size_t len;
  int nargs = lua_gettop(L);
  require(nargs == 2 || nargs == 8);
  require(lua_type(L, nargs + 1) == LUA_TNONE);
  require(lua_type(L, nargs + LUA_MINSTACK) == LUA_TNONE);
  const char *before = lua_tolstring(L, 2, &len);
  const int *value = lua_touserdata(L, 1);
  require(lua_type(L, 1) == LUA_TUSERDATA && value && *value == 41);
  require(before && len == 7 && memcmp(before, "old\0key", len) == 0);
  len = 0;
  require(luaL_checklstring(L, 2, &len) == before && len == 7);
  require(lua_tolstring(L, 1, NULL) == NULL);
  if (nargs > 2) {
    int isnum;
    require(lua_type(L, 3) == LUA_TNUMBER && lua_type(L, 8) == LUA_TBOOLEAN);
    require(lua_isinteger(L, 3) && lua_tointegerx(L, 3, &isnum) == -17 &&
            isnum);
    require(lua_tonumberx(L, 3, &isnum) == -17 && isnum);
    /* Read the unpacked numbers only after the foreign stack edit. */
    require(lua_isboolean(L, 6) && !lua_toboolean(L, 6) && lua_isnil(L, 7) &&
            lua_toboolean(L, 8));
    require(lua_checkstack(L, 3));
  }
  lua_pushinteger(L, 17);
  require(lua_type(L, nargs + 1) == LUA_TNUMBER);
  lua_pushcfunction(L, warm_native_permit);
  require(lua_tolstring(L, 2, &len) == before && len == 7);
  require(lua_gettop(L) == nargs + 2);
  require(lua_type(L, nargs + 3) == LUA_TNONE);
  blocked_leaf(L);
  require(lua_type(L, nargs + 3) == LUA_TNIL);
  /* The old string is now at index 1 and still roots this borrowed pointer. */
  require(lua_type(L, 1) == LUA_TSTRING && lua_touserdata(L, 1) == NULL);
  require(memcmp(before, "old\0key", 7) == 0);
  require(lua_tolstring(L, 1, &len) == before && len == 7);
  const char *after = luaL_checklstring(L, 2, &len);
  require(len == 8 && memcmp(after, "next\0key", len) == 0);
  require(luaL_checkstring(L, 1) == before);
  if (nargs > 2) {
    require(lua_type(L, 3) == LUA_TNUMBER && !lua_isinteger(L, 3) &&
            lua_tonumber(L, 3) == 4.5);
    require(lua_isinteger(L, 4) && lua_tointeger(L, 4) == LUA_MININTEGER);
    require(lua_type(L, 5) == LUA_TNUMBER && !lua_isinteger(L, 5) &&
            lua_tonumber(L, 5) == 2.0);
  }
  lua_getglobal(L, "check_native_arguments");
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  require(lua_pcall(L, 2, 1, 0) == LUA_OK);
  return 1;
}

static void native_argument_observation(struct fixture *f, int wide) {
  lua_State *target;
  size_t len;
  const char *bytes;
  init(f, 1);
  lua_pushcfunction(f->main, warm_native_permit);
  lua_setglobal(f->main, "warm_native_permit");
  lua_pushcfunction(f->main, make_argument);
  lua_setglobal(f->main, "make_argument");
  lua_pushcfunction(f->main, observe_arguments);
  lua_setglobal(f->main, "observe_arguments");
  require(luaL_dostring(f->main, "function check_native_arguments(a,b) "
                                 "assert(a=='old\\0key' and b=='next\\0key'); "
                                 "return 51 end") == LUA_OK);
  submit(f, 0,
         wide ? "warm_native_permit(); return observe_arguments("
                "make_argument(),'old\\0key',-17,math.mininteger,2.0,false,nil,"
                "true)"
              : "warm_native_permit(); "
                "return observe_arguments(make_argument(),'old\\0key')",
         0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->native_entered)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  target = f->tasks[0].root.thread;
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(lua_gettop(target) == (wide ? 8 : 2) + 2);
  bytes = lua_tolstring(target, 2, &len);
  require(bytes && len == 7 && memcmp(bytes, "old\0key", len) == 0);
  require(lua_tocfunction(target, -1) == warm_native_permit);
  lua_pushnil(target);
  require(lua_type(target, 1) == LUA_TUSERDATA);
  lua_copy(target, 2, 1);
  require(lua_type(target, 1) == LUA_TSTRING);
  lua_pushlstring(target, "next\0key", 8);
  lua_replace(target, 2);
  if (wide) {
    lua_pushnumber(target, 4.5);
    lua_replace(target, 3);
  }
  submit(f, 1, "return 52", 0);
  require(collect(f, 1) == 52);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(lua_tolstring(target, 1, &len) == bytes && len == 7);
  release_native(f);
  require(collect(f, 0) == 51);
  finish(f);
}

static unsigned char light_argument[2];

static int make_light_argument(lua_State *L) {
  lua_pushlightuserdata(L, lua_toboolean(L, 1) ? NULL : light_argument + 1);
  return 1;
}

static int protected_argument_addresses(lua_State *L) {
  require(lua_type(L, 1) == LUA_TLIGHTUSERDATA &&
          lua_touserdata(L, 1) == light_argument + 1);
  require(lua_type(L, 2) == LUA_TLIGHTUSERDATA && lua_touserdata(L, 2) == NULL);
  /* This opaque token exceeds the packed address width on 64-bit hosts. */
  require(lua_touserdata(L, 3) == (void *)UINTPTR_MAX);
  require(lua_touserdata(L, -1) == (void *)UINTPTR_MAX);
  lua_pushinteger(L, 53);
  return 1;
}

static int observe_argument_addresses(lua_State *L) {
  const char *bytes;
  size_t len;
  lua_Integer cutoff = (lua_Integer)1 << 56;
  require(lua_type(L, 1) == LUA_TLIGHTUSERDATA &&
          lua_touserdata(L, 1) == light_argument + 1);
  require(lua_type(L, 2) == LUA_TLIGHTUSERDATA && lua_touserdata(L, 2) == NULL);
  bytes = lua_tolstring(L, 3, &len);
  require(bytes != NULL && len == 0);
  require(luaL_checkstring(L, 3) == bytes);
  bytes = lua_tolstring(L, 4, &len);
  require(bytes != NULL && len == 1023 && bytes[0] == 'a' &&
          bytes[len - 1] == 'a');
  /* Check both sides of the packed length limit and a relative index. */
  len = 0;
  require(luaL_checklstring(L, 4, &len) == bytes && len == 1023);
  /* The length uses the same bit as the inline userdata flag. */
  require(lua_touserdata(L, 4) == NULL);
  bytes = lua_tolstring(L, 5, &len);
  require(bytes != NULL && len == 1024 && bytes[0] == 'b' &&
          bytes[len - 1] == 'b');
  len = 0;
  require(luaL_checklstring(L, 5, &len) == bytes && len == 1024);
  require(luaL_checkstring(L, -4) == bytes);
  require(lua_isinteger(L, 6) && lua_tointeger(L, 6) == -cutoff);
  require(lua_isinteger(L, 7) && lua_tointeger(L, 7) == cutoff - 1);
  require(lua_isinteger(L, 8) && lua_tointeger(L, 8) == cutoff);
  bytes = luaL_checklstring(L, 8, &len);
  require(len == 17 && !strcmp(bytes, "72057594037927936"));
  require(lua_type(L, 8) == LUA_TSTRING);
  for (int i = 0; i < 4; i++) {
    lua_pushcfunction(L, protected_argument_addresses);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_pushlightuserdata(L, (void *)UINTPTR_MAX);
    require(lua_pcall(L, 3, 1, 0) == LUA_OK);
    require(lua_tointeger(L, -1) == 53);
    lua_pop(L, 1);
  }
  lua_pushinteger(L, 53);
  return 1;
}

static unsigned receiver_calls;

static int observe_receiver(lua_State *L) {
  unsigned call = receiver_calls++;
  int width = call % 2 == 0 ? 4 : 5;
  require(lua_gettop(L) == width);
  if (call < 512 || call >= 1024) {
    require(lua_type(L, 1) == LUA_TUSERDATA);
    int *value = lua_touserdata(L, 1);
    require(value && *value == (call < 512 ? 31 : 47));
  } else {
    require(lua_isinteger(L, 1) && lua_tointeger(L, 1) == 29);
    require(lua_touserdata(L, 1) == NULL);
  }
  require(!strcmp(luaL_checkstring(L, 2), "key"));
  require(lua_tointeger(L, 3) == 17 && lua_toboolean(L, 4));
  if (width == 5)
    require(lua_tointeger(L, 5) == (lua_Integer)(call / 2 % 256 + 1));
  require(lua_type(L, -1) == (width == 5 ? LUA_TNUMBER : LUA_TBOOLEAN));
  require(lua_type(L, -2) == (width == 5 ? LUA_TBOOLEAN : LUA_TNUMBER));
  return 0;
}

static void native_argument_addresses(struct fixture *f) {
  init(f, 1);
  lua_pushcfunction(f->main, warm_native_permit);
  lua_setglobal(f->main, "warm_native_permit");
  lua_pushcfunction(f->main, make_light_argument);
  lua_setglobal(f->main, "make_light_argument");
  lua_pushcfunction(f->main, observe_argument_addresses);
  lua_setglobal(f->main, "observe_argument_addresses");
  submit(f, 0,
         "warm_native_permit(); "
         "local a,b=make_light_argument(false),make_light_argument(true); "
         "local p=1<<56; return observe_argument_addresses(a,b,'',"
         "('a'):rep(1023), ('b'):rep(1024), -p, p-1, p)",
         0);
  require(collect(f, 0) == 53);
  /* Reuse the same call sites across receiver types and userdata layouts.
   * The second call also has a dynamic slot beyond three literals. */
  receiver_calls = 0;
  lua_pushcfunction(f->main, observe_receiver);
  lua_setglobal(f->main, "observe_receiver");
  *(int *)lua_newuserdatauv(f->main, sizeof(int), 0) = 31;
  lua_setglobal(f->main, "first_receiver");
  *(int *)lua_newuserdatauv(f->main, sizeof(int), 2) = 47;
  lua_setglobal(f->main, "last_receiver");
  submit(f, 1,
         "local function run(check,v) for i=1,256 do "
         " check(v,'key',17,true); check(v,'key',17,true,i) end end "
         "run(observe_receiver,first_receiver); run(observe_receiver,29); "
         "run(observe_receiver,last_receiver); return 54",
         0);
  require(collect(f, 1) == 54 && receiver_calls == 1536);
  finish(f);
}

static int retire_before_native(lua_State *L) {
  Table *table = (Table *)lua_topointer(L, 1);
  require(table != NULL);
  luaH_resize(L, table, 64, 0);
  require(L->storage_retired != NULL);
  return 0;
}

static void native_recall_during_stack_borrow(struct fixture *f, int root_offer,
                                              int retirement) {
  lua_State *target;
  int reservation;
  init(f, 1);
  /* Exercise the slot-owner offer when the stack has no slot encoding. */
  if (!root_offer)
    f->scheduler.slots[0].stack_offer = 0;
  lua_pushcfunction(f->main, warm_native_permit);
  lua_setglobal(f->main, "warm_native_permit");
  lua_pushcfunction(f->main, blocked_leaf);
  lua_setglobal(f->main, "blocked_leaf");
  if (retirement) {
    lua_gc(f->main, LUA_GCSTOP);
    lua_createtable(f->main, 32, 0);
    lua_pushinteger(f->main, 51);
    lua_rawseti(f->main, -2, 1);
    lua_setglobal(f->main, "resize_target");
    managed(f->main, "retire_before_native", retire_before_native);
    submit(f, 0,
           "warm_native_permit(); retire_before_native(resize_target); "
           "blocked_leaf(resize_target); return resize_target[1]",
           0);
  } else {
    submit(
        f, 0,
        "local value={answer=51}; warm_native_permit(); blocked_leaf(value); "
        "return value.answer",
        0);
  }
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->native_entered)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  target = f->tasks[0].root.thread;
  require(pthread_mutex_unlock(&f->mutex) == 0);

  reservation = luaX_tryreserve(target);
  require(reservation == 1);
  require(target->storage_retired == NULL && target->storage_bytes == 0);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  /* The independent task can use the sole slot while this stack stays held. */
  submit(f, 1, "return 52", 0);
  require(collect(f, 1) == 52);
  release_native(f);
  while (!(__atomic_load_n(&target->stack_gate.word, __ATOMIC_ACQUIRE) &
           LUA_GATE_WAITING))
    sched_yield();
  luaX_endreserve(target, reservation);
  require(collect(f, 0) == 51);
  finish(f);
}

static void native_operation_done(void) {
  struct fixture *f = fixture;
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_entered++;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
}

static int read_native_metadata(lua_State *L) {
  blocked_leaf(L);
  require(lua_getmetatable(L, 1) && lua_rawequal(L, -1, 2));
  lua_pop(L, 1);
  require(lua_getiuservalue(L, 1, 1) == LUA_TTABLE);
  require(lua_getiuservalue(L, 1, 2) == LUA_TNONE && lua_isnil(L, -1));
  lua_pop(L, 1);
  native_operation_done();
  return 1;
}

static int wait_for_native_operation(lua_State *L) {
  struct fixture *f = fixture;
  mark_running(L);
  wait_native(f, 2);
  return 0;
}

static int wait_for_metadata_read(lua_State *L) {
  wait_for_native_operation(L);
  /* The native stack is now the only root of the result table. */
  lua_pushnil(L);
  require(lua_setiuservalue(L, 1, 1));
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(lua_getiuservalue(L, 1, 1) == LUA_TNIL);
  lua_pop(L, 1);
  return 0;
}

static void native_metadata_without_slot(struct fixture *f) {
  init(f, 1);
  lua_gc(f->main, LUA_GCSTOP);
  lua_newuserdatauv(f->main, 1, 1);
  lua_newtable(f->main);
  lua_setmetatable(f->main, -2);
  lua_newtable(f->main);
  lua_pushinteger(f->main, 51);
  lua_setfield(f->main, -2, "answer");
  require(lua_setiuservalue(f->main, -2, 1));
  lua_setglobal(f->main, "metadata_owner");
  lua_pushcfunction(f->main, read_native_metadata);
  lua_setglobal(f->main, "read_native_metadata");
  managed(f->main, "wait_for_metadata_read", wait_for_metadata_read);
  submit(f, 0,
         "return read_native_metadata(metadata_owner, "
         "getmetatable(metadata_owner)).answer",
         0);
  wait_native(f, 1);
  submit(f, 1, "wait_for_metadata_read(metadata_owner); return 52", 0);
  release_after_peer_starts(f);
  require(collect(f, 0) == 51);
  require(collect(f, 1) == 52);
  finish(f);
}

static const char native_registry_probe[] = "luthr.registry-probe";

static int read_native_registry(lua_State *L) {
  int ref = (int)luaL_checkinteger(L, 2);
  lua_pushstring(L, native_registry_probe);
  lua_pop(L, 1);
  require(lua_getfield(L, LUA_REGISTRYINDEX, native_registry_probe) ==
          LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 35);
  lua_pop(L, 1);
  require(lua_rawgeti(L, LUA_REGISTRYINDEX, ref) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 59);
  lua_pop(L, 1);
  blocked_leaf(L);
  for (int i = 0; i < 2; ++i) {
    require(lua_getfield(L, LUA_REGISTRYINDEX, native_registry_probe) ==
            LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 36);
    lua_pop(L, 1);
    require(lua_rawgeti(L, LUA_REGISTRYINDEX, ref) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 61);
    lua_pop(L, 1);
  }
  unsigned *payload = luaL_checkudata(L, 1, "luthr.registry-read");
  require(*payload == 42);
  require(lua_getfield(L, LUA_REGISTRYINDEX, "luthr.registry-read") ==
          LUA_TTABLE);
  require(lua_getfield(L, -1, "answer") == LUA_TNUMBER);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
  lua_pushinteger(L, 60);
  require(luaL_ref(L, LUA_REGISTRYINDEX) == ref);
  require(lua_rawgeti(L, LUA_REGISTRYINDEX, ref) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 60);
  lua_pop(L, 1);
  native_operation_done();
  return 1;
}

static void native_registry_without_slot(struct fixture *f) {
  init(f, 1);
  lua_gc(f->main, LUA_GCSTOP);
  lua_pushinteger(f->main, 35);
  lua_setfield(f->main, LUA_REGISTRYINDEX, native_registry_probe);
  luaL_newmetatable(f->main, "luthr.registry-read");
  lua_pushinteger(f->main, 51);
  lua_setfield(f->main, -2, "answer");
  unsigned *payload = lua_newuserdatauv(f->main, sizeof(*payload), 0);
  *payload = 42;
  lua_pushvalue(f->main, -2);
  lua_setmetatable(f->main, -2);
  lua_setglobal(f->main, "registry_object");
  lua_pop(f->main, 1);
  lua_pushcfunction(f->main, read_native_registry);
  lua_setglobal(f->main, "read_native_registry");
  managed(f->main, "wait_for_native_operation", wait_for_native_operation);
  lua_State *reader = lua_newthread(f->main);
  lua_pushinteger(reader, 59);
  int ref = luaL_ref(reader, LUA_REGISTRYINDEX);
  require(luaL_loadstring(
              reader, "return read_native_registry(registry_object, ...)") ==
          LUA_OK);
  lua_pushinteger(reader, ref);
  require(luaSC_submit(&f->scheduler, &f->tasks[0], reader, 1) == 0);
  lua_pop(f->main, 1);
  wait_native(f, 1);
  /* A cached location must see a sibling's same-type replacement. */
  lua_pushinteger(f->main, 61);
  lua_rawseti(f->main, LUA_REGISTRYINDEX, ref);
  lua_pushinteger(f->main, 36);
  lua_setfield(f->main, LUA_REGISTRYINDEX, native_registry_probe);
  submit(f, 1, "wait_for_native_operation(); return 52", 0);
  release_after_peer_starts(f);
  require(collect(f, 0) == 51);
  require(collect(f, 1) == 52);
  require(lua_rawgeti(f->main, LUA_REGISTRYINDEX, ref) == LUA_TNUMBER);
  require(lua_tointeger(f->main, -1) == 60);
  lua_pop(f->main, 1);
  luaL_unref(f->main, LUA_REGISTRYINDEX, ref);
  finish(f);
}

static int edit_native_array(lua_State *L) {
  blocked_leaf(L);
  const Table *table = lua_topointer(L, 1);
  require(table != NULL && luaC_tasktable(table));
  lua_pushvalue(L, 2);
  lua_rawseti(L, 1, 1);
  require(lua_rawgeti(L, 1, 1) == LUA_TTABLE);
  require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
  native_operation_done();
  return 1;
}

static int create_native_array(lua_State *L) {
  blocked_leaf(L);
  lua_newtable(L);
  require(lua_rawgeti(L, -1, 1) == LUA_TNIL);
  lua_pop(L, 1);
  lua_createtable(L, 6, 0);
  lua_pushvalue(L, 1);
  lua_rawseti(L, -3, 1);
  lua_pushvalue(L, -2);
  lua_rawseti(L, -2, 1);
  native_operation_done();
  return 1;
}

static void check_cached_strings(lua_State *L) {
  char text[LUA_NATIVE_WORK_SLICE + 2];
  const size_t lengths[] = {0,
                            1,
                            16,
                            LUA_NATIVE_WORK_SLICE / 2,
                            LUA_NATIVE_WORK_SLICE / 2 + 1,
                            LUA_NATIVE_WORK_SLICE,
                            sizeof(text) - 1};
  int top = lua_gettop(L);
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
    size_t len = lengths[i];
    memset(text, 'x', len);
    text[len] = '\0';
    lua_pushstring(L, text);
    lua_pop(L, 1);
    require(strcmp(lua_pushstring(L, text), text) == 0);
    /* A hit must root the whole value even if the buffer changes and
       the next collection expires the weak cache. */
    if (len) {
      text[len - 1] = 'y';
      require(strcmp(lua_pushstring(L, text), text) == 0);
      lua_pop(L, 1);
      text[len - 1] = 'x';
      /* The older entry can still match. Check the entire string and
       * repeat across the combined native comparison limit. */
      require(strcmp(lua_pushstring(L, text), text) == 0);
      require(lua_rawlen(L, -1) == len);
      lua_pop(L, 1);
    }
    lua_gc(L, LUA_GCCOLLECT);
    require(lua_rawlen(L, -1) == len && strcmp(lua_tostring(L, -1), text) == 0);
    lua_pop(L, 1);
  }
  lua_pushlstring(L, "a\0b", 3);
  require(strcmp(lua_pushstring(L, "a\0b"), "a") == 0);
  require(lua_rawlen(L, -1) == 1 && lua_rawlen(L, -2) == 3);
  /* Case changes in the sampled bytes collide in the default cache.
   * Exercise replacement and comparison past an embedded zero. */
  const unsigned cases[] = {0, 1, 0, 2, 3, 2, 1, 0};
  for (size_t j = 0; j < sizeof(cases) / sizeof(cases[0]); ++j) {
    unsigned i = cases[j];
    char key[] = "a\0bc";
    if (i & 1)
      key[2] = 'B';
    if (i & 2)
      key[3] = 'C';
    const char *value = lua_pushlstring(L, key, sizeof(key) - 1);
    require(lua_rawlen(L, -1) == sizeof(key) - 1);
    require(memcmp(value, key, sizeof(key) - 1) == 0);
    lua_pop(L, 1);
  }
  require(lua_pushstring(L, NULL) == NULL && lua_isnil(L, -1));
  lua_pop(L, 3);
  require(lua_gettop(L) == top);
}

/* Reuse one address for different names at the intern limit. Cross the
 * small hash limit with a live table and keep the longer prefix distinct. */
static void check_cached_field_growth(lua_State *L) {
  char key[LUAI_MAXSHORTLEN + 2];
  memset(key, 'x', sizeof(key));
  key[LUAI_MAXSHORTLEN + 1] = '\0';
  lua_createtable(L, 0, 16);
  for (int i = 0; i < 18; ++i) {
    key[LUAI_MAXSHORTLEN - 1] = (char)('a' + i);
    key[LUAI_MAXSHORTLEN] = '\0';
    lua_pushstring(L, key);
    lua_setfield(L, -2, key);
  }
  key[LUAI_MAXSHORTLEN] = 'z';
  lua_pushinteger(L, 42);
  lua_setfield(L, -2, key);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_getfield(L, -1, key) == LUA_TNUMBER &&
          lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
  key[LUAI_MAXSHORTLEN] = '\0';
  for (int i = 17; i >= 0; --i) {
    key[LUAI_MAXSHORTLEN - 1] = (char)('a' + i);
    require(lua_getfield(L, -1, key) == LUA_TSTRING);
    require(strcmp(lua_tostring(L, -1), key) == 0);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
}

static int populate_cached_fields(lua_State *L) {
  char key[] = "before";
  static const char first[] = "first";
  check_cached_strings(L);
  check_cached_field_growth(L);
  lua_createtable(L, 0, 8);
  lua_pushinteger(L, 10);
  lua_setfield(L, 2, key);
  /* Reusing an address must not reuse the previous field name. */
  memcpy(key, "after", sizeof("after"));
  lua_pushinteger(L, 12);
  lua_setfield(L, -2, key);
  /* Both names came from this buffer. Revisit the older one, then
   * give it a shorter prefix that matches neither cached name. */
  memcpy(key, "before", sizeof("before"));
  lua_pushvalue(L, 1);
  lua_setfield(L, 2, key);
  key[3] = '\0';
  lua_pushinteger(L, 16);
  lua_setfield(L, -2, key);
  lua_pushlstring(L, "after\0suffix", sizeof("after\0suffix") - 1);
  lua_pushinteger(L, 13);
  lua_settable(L, 2);
  lua_pushinteger(L, 14);
  lua_setfield(L, 2, "after\0suffix");
  require(lua_gettop(L) == 2);

  /* A warmed name cannot bypass a new receiver's __newindex. */
  lua_createtable(L, 0, 1);
  lua_createtable(L, 0, 1);
  lua_createtable(L, 0, 1);
  lua_pushvalue(L, 3);
  lua_setfield(L, -2, "__newindex");
  lua_setmetatable(L, 4);
  lua_pushstring(L, first);
  lua_pop(L, 1);
  lua_pushinteger(L, 15);
  lua_setfield(L, 4, first);
  require(lua_gettop(L) == 4);
  return 3;
}

static void cached_fields(struct fixture *f) {
  init(f, 1);
  lua_pushcfunction(f->main, populate_cached_fields);
  lua_setglobal(f->main, "populate");
  submit(f, 0,
         "local input = {}; local row, target, proxy = populate(input); "
         "collectgarbage(); "
         "assert(row.before == input and row.after == 14 and row.bef == 16); "
         "assert(row['after\\0suffix'] == 13); "
         "assert(rawget(proxy, 'first') == nil); return target.first",
         0);
  require(collect(f, 0) == 15);
  finish(f);
}

static int edit_native_fields(lua_State *L) {
  static const char first[] = "first";
  static const char second[] = "second";
  lua_createtable(L, 0, 8);
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, first); /* warm the coroutine's C-string cache */
  lua_pushstring(L, second);
  lua_pop(L, 1);
  blocked_leaf(L);
  lua_pushvalue(L, 1);
  lua_setfield(L, -2, first);
  require(strcmp(lua_pushstring(L, second), second) == 0);
  lua_pushvalue(L, 1);
  lua_rawset(L, -3);
  /* Exercise the integer hash path while another task owns the slot. */
  lua_pushboolean(L, 0);
  lua_rawseti(L, 2, -7);
  lua_pushvalue(L, 1);
  lua_rawseti(L, -2, -7);
  lua_pushinteger(L, 42);
  lua_rawseti(L, 2, 0);
  lua_pushnil(L);
  lua_rawseti(L, -2, 0);
  native_operation_done();
  return 1;
}

static int construct_native_hash(lua_State *L) {
  struct {
    char text[512];
    char names[5][32];
  } input = {.names = {"count", "text", "original", "enabled", "nested"}};
  memset(input.text, 'a', sizeof(input.text) - 1);
  lua_createtable(L, 0, 5);
  lua_pop(L, 1); /* warm the reservation for the next native allocation */
  for (unsigned i = 0; i < 5; i++) {
    lua_pushstring(L, input.names[i]);
    lua_pop(L, 1);
  }
  require(strcmp(lua_pushstring(L, input.text), input.text) == 0);
  lua_pop(L, 1);
  input.text[0] = 'b';
  require(strcmp(lua_pushstring(L, input.text), input.text) == 0);
  lua_pop(L, 1);

  blocked_leaf(L);
  lua_createtable(L, 0, 5);
  lua_pushinteger(L, 51);
  lua_setfield(L, -2, input.names[0]);
  lua_pushstring(L, input.text);
  lua_setfield(L, -2, input.names[1]);
  input.text[0] = 'a';
  lua_pushstring(L, input.text);
  lua_setfield(L, -2, input.names[2]);
  lua_pushboolean(L, 1);
  lua_setfield(L, -2, input.names[3]);
  lua_pushvalue(L, 1);
  lua_setfield(L, -2, input.names[4]);
  native_operation_done();
  return 1;
}

static const char native_pointer_key;

static int read_native_pointer_keys(lua_State *L) {
  static const char keys[4], absent;
  lua_createtable(L, 0, 4);
  lua_newtable(L);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  lua_setmetatable(L, -2);
  lua_pushvalue(L, 1);
  lua_rawsetp(L, -2, &keys[0]);
  lua_pushinteger(L, 27);
  lua_rawsetp(L, -2, &keys[3]);
  lua_pushinteger(L, 49);
  lua_rawsetp(L, LUA_REGISTRYINDEX, &keys[0]);
  lua_pushinteger(L, 51);
  lua_rawsetp(L, LUA_REGISTRYINDEX, NULL);
  lua_pushvalue(L, -1);
  lua_setglobal(L, "native_weak_table");
  lua_pushliteral(L, "pointer cache");
  lua_pop(L, 1);
  lua_newtable(L);
  lua_pushvalue(L, -1);
  lua_rawsetp(L, -3, &keys[1]);
  require(lua_rawgetp(L, -2, &keys[1]) == LUA_TTABLE);
  require(lua_rawequal(L, -1, -2));
  lua_pop(L, 2);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(lua_rawgetp(L, -1, &keys[1]) == LUA_TNIL);
  lua_pop(L, 1);
  lua_createtable(L, 0, 2);
  lua_pushinteger(L, 29);
  lua_rawsetp(L, -2, &native_pointer_key);
  lua_pushvalue(L, -1);
  lua_setglobal(L, "native_pointer_table");
  for (int i = 0; i < 2; ++i) {
    require(lua_rawgetp(L, -1, &native_pointer_key) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 29);
    lua_pop(L, 1);
  }
  lua_pushinteger(L, 37);
  lua_rawsetp(L, -2, &native_pointer_key);
  require(lua_rawgetp(L, -1, &native_pointer_key) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 37);
  lua_pop(L, 1);
  blocked_leaf(L);
  require(lua_rawgetp(L, -1, &native_pointer_key) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 51);
  lua_pop(L, 2);
  require(lua_rawgetp(L, -1, &keys[3]) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 27);
  lua_pop(L, 1);
  require(lua_rawgetp(L, LUA_REGISTRYINDEX, &keys[0]) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 49);
  lua_pop(L, 1);
  require(lua_rawgetp(L, LUA_REGISTRYINDEX, NULL) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == 51);
  lua_pop(L, 1);
  require(lua_rawgetp(L, LUA_REGISTRYINDEX, &absent) == LUA_TNIL);
  lua_pop(L, 1);
  require(lua_rawgetp(L, -1, &keys[0]) == LUA_TTABLE);
  require(lua_rawequal(L, 1, -1));
  require(lua_rawgetp(L, -2, &absent) == LUA_TNIL);
  lua_pop(L, 1);
  native_operation_done();
  return 1;
}

static const char task_userdata_metatable[] = "luthr.test.task_userdata";
static unsigned task_userdata_finalized;

static int finalize_edited_userdata(lua_State *L) {
  const unsigned char *payload = lua_touserdata(L, 1);
  require(payload && *payload == 42);
  __atomic_fetch_add(&fixture->finalized, 1, __ATOMIC_RELAXED);
  return 0;
}

static void set_edited_finalizer(lua_State *L, int enabled) {
  if (enabled)
    lua_pushcfunction(L, finalize_edited_userdata);
  else
    lua_pushnil(L);
  lua_setfield(L, -2, "__gc");
}

static int create_edited_userdata(lua_State *L) {
  unsigned char *payload = lua_newuserdatauv(L, 1024, 0);
  *payload = 42;
  luaL_setmetatable(L, task_userdata_metatable);
  require(luaL_testudata(L, -1, task_userdata_metatable) == payload);
  return 1;
}

static void edit_userdata_finalizer(struct fixture *f, int add) {
  init(f, 1);
  lua_gc(f->main, LUA_GCINC);
  lua_gc(f->main, LUA_GCPARAM, LUA_GCPPAUSE, 5000);
  require(luaL_newmetatable(f->main, task_userdata_metatable));
  set_edited_finalizer(f->main, 1);
  set_edited_finalizer(f->main, !add);
  lua_pushcfunction(f->main, create_edited_userdata);
  lua_setglobal(f->main, "create_edited_userdata");
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  __atomic_store_n(&f->metatable_under_edit, lua_topointer(f->main, -1),
                   __ATOMIC_RELEASE);
  submit(f, 0, "held_userdata = create_edited_userdata(); return 51", 0);

  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->finalizer_sampled)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  set_edited_finalizer(f->main, add);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->finalizer_resume = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);

  require(collect(f, 0) == 51);
  /* An object bound while the method was absent must stay unregistered
   * after the method returns. */
  set_edited_finalizer(f->main, 1);
  lua_pushnil(f->main);
  lua_setglobal(f->main, "held_userdata");
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(__atomic_load_n(&f->finalized, __ATOMIC_RELAXED) == (unsigned)add);
  finish(f);
}

static int change_warm_metatable(lua_State *L) {
  /* Keep every receiver live until the final method has been restored.
   * Only the one bound during the deletion must escape registration. */
  for (int i = 0; i < 5; i++) {
    if (i == 2 || i == 3) {
      luaL_getmetatable(L, task_userdata_metatable);
      set_edited_finalizer(L, i == 3);
      lua_pop(L, 1);
    }
    create_edited_userdata(L);
  }
  return 0;
}

static void warm_userdata_finalizer(struct fixture *f) {
  init(f, 1);
  require(luaL_newmetatable(f->main, task_userdata_metatable));
  set_edited_finalizer(f->main, 1);
  lua_pop(f->main, 1);
  lua_pushcfunction(f->main, change_warm_metatable);
  lua_setglobal(f->main, "change_warm_metatable");
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  submit(f, 0, "change_warm_metatable(); return 51", 0);
  require(collect(f, 0) == 51);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(__atomic_load_n(&f->finalized, __ATOMIC_RELAXED) == 4);
  finish(f);
}

static void count_finalizer_warning(void *context, const char *part,
                                    int continued) {
  unsigned *warnings = context;
  (void)continued;
  if (strstr(part, "batch error"))
    ++*warnings;
}

enum { FINALIZER_OBJECTS = 48 };

static int finish_batch(lua_State *L) {
  const unsigned char *payload = lua_touserdata(L, 1);
  require(lua_gettop(L) == 1 && payload && *payload <= 3);
  require(*payload == FINALIZER_OBJECTS - fixture->finalized++);
  if (*payload == 2)
    return luaL_error(L, "batch error");
  return 0;
}

static int start_batch(lua_State *L) {
  const unsigned char *payload = lua_touserdata(L, 1);
  require(lua_gettop(L) == 1 && payload && *payload >= 4);
  require(*payload == FINALIZER_OBJECTS - fixture->finalized++);
  require(!lua_isyieldable(L));
  if (*payload == 44)
    require(lua_checkstack(L, 1000));
  if (*payload == 43) {
    lua_pushinteger(L, 42);
    return 1; /* discarded */
  }
  if (*payload == 42) {
    require(lua_getglobal(L, "closing") == LUA_TTABLE);
    lua_toclose(L, -1);
  }
  if (*payload == 5)
    return luaL_error(L, "batch error");
  if (*payload == 4) {
    require(lua_getmetatable(L, 1));
    lua_pushcfunction(L, finish_batch);
    lua_setfield(L, -2, "__gc");
  }
  return 0;
}

static int create_batch(lua_State *L) {
  require(lua_checkstack(L, FINALIZER_OBJECTS + 2));
  for (unsigned i = 1; i <= FINALIZER_OBJECTS; i++) {
    unsigned char *payload = lua_newuserdatauv(L, 1024, 0);
    *payload = (unsigned char)i;
    luaL_setmetatable(L, task_userdata_metatable);
  }
  return 0;
}

static void finalizer_batch(struct fixture *f, int generational) {
  unsigned warnings = 0;
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  require(luaL_dostring(f->main,
                        "closed = 0; closing = setmetatable({}, "
                        "{__close=function() closed=closed+1 end})") == LUA_OK);
  require(luaL_newmetatable(f->main, task_userdata_metatable));
  lua_pushcfunction(f->main, start_batch);
  lua_setfield(f->main, -2, "__gc");
  lua_pop(f->main, 1);
  lua_pushcfunction(f->main, create_batch);
  lua_setglobal(f->main, "create_batch");
  lua_setwarnf(f->main, count_finalizer_warning, &warnings);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  submit(f, 0, "create_batch(); return 51", 0);
  require(collect(f, 0) == 51);
  require(f->finalized == FINALIZER_OBJECTS && warnings == 2);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(f->finalized == FINALIZER_OBJECTS && warnings == 2);
  require(lua_getglobal(f->main, "closed") == LUA_TNUMBER);
  require(lua_tointeger(f->main, -1) == 1);
  lua_pop(f->main, 1);
  lua_setwarnf(f->main, NULL, NULL);
  finish(f);
}

static int create_finalizable_kib(lua_State *L) {
  lua_newuserdatauv(L, 1024 - sizeudata(0, 0), 0);
  luaL_setmetatable(L, task_userdata_metatable);
  return 0;
}

static int check_finalizer_turnover(lua_State *L) {
  LuaSlotAllocPages *slot = luaQ_current()->allocation_cache->slot_pages;
  /* Two equal intervals have elapsed. The second scan reclaimed the
   * previous batch and retained the new one. Both cost one interval. */
  require(fixture->finalized == 256);
  require(slot->nursery_spend == 2 * (128 * 1024 / 16 + 1));
  lua_pushinteger(L, fixture->finalized);
  return 1;
}

static void finalizer_turnover(struct fixture *f, int generational) {
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  require(luaL_newmetatable(f->main, task_userdata_metatable));
  lua_pushcfunction(f->main, finalize);
  lua_setfield(f->main, -2, "__gc");
  lua_pop(f->main, 1);
  lua_pushcfunction(f->main, create_finalizable_kib);
  lua_setglobal(f->main, "allocate");
  managed(f->main, "turnover", check_finalizer_turnover);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  submit(f, 0, "for i=1,300 do allocate() end; return turnover()", 0);
  require(collect(f, 0) == 256);
  require(f->finalized == 300);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(f->finalized == 300);
  finish(f);
}

static int finalize_task_userdata(lua_State *L) {
  const unsigned char *value = lua_touserdata(L, 1);
  unsigned count =
      __atomic_fetch_add(&task_userdata_finalized, 1, __ATOMIC_RELAXED);
  require(value && value[0] == 23 && value[1023] == 28);
  require(count < 2 && value[1] == 2 - count);
  return 0;
}

static int finalize_callback_owner(lua_State *L) {
  require(lua_getiuservalue(L, 1, 1) == LUA_TTHREAD);
  require(lua_tothread(L, -1) == L);
  return finalize(L);
}

static int deliver_chunks(lua_State *L) {
  char chunk[96] = {0};
  unsigned immutable = 0;
  lua_pushliteral(L, "warm native string cache");
  lua_pop(L, 1);
  lua_pushvalue(L, 1);
  int callback = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_newuserdatauv(L, 1, 1);
  luaL_setmetatable(L, task_userdata_metatable);
  lua_pushthread(L);
  require(lua_setiuservalue(L, -2, 1));
  for (int i = 1; i <= 512; i++) {
    chunk[95] = i <= 256 ? 'a' : 'b';
    lua_rawgeti(L, LUA_REGISTRYINDEX, callback);
    lua_pushlstring(L, chunk, sizeof(chunk));
    if (i <= 2 || i == 257 || i == 258) {
      lua_lock(L);
      if (L->strcache != NULL && L->strcache->native_string_epoch == G(L)->strcache_epoch &&
          L->strcache->native_string == tsvalue(s2v(L->top.p - 1)) &&
          !(L->strcache->native_string->extra & LSTR_RECYCLE))
        immutable++;
      lua_unlock(L);
    }
    require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  }
  require((immutable != 0) == LUA_IMMUTABLE_NATIVE_STRING_HINT);
  luaL_unref(L, LUA_REGISTRYINDEX, callback);
  return 0;
}

static void callback_owner(struct fixture *f, int generational) {
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  require(luaL_newmetatable(f->main, task_userdata_metatable));
  lua_pushcfunction(f->main, finalize_callback_owner);
  lua_setfield(f->main, -2, "__gc");
  lua_pop(f->main, 1);
  lua_pushcfunction(f->main, deliver_chunks);
  lua_setglobal(f->main, "deliver_chunks");
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  submit(f, 0,
         "local first, last, bytes = nil, nil, 0; "
         "deliver_chunks(function(s) bytes=bytes+#s; last=s; "
         "if first==nil then first=s end end); "
         "local prefix=string.rep(string.char(0),95); "
         "assert(first==prefix..'a' and last==prefix..'b'); "
         "return bytes",
         0);
  require(collect(f, 0) == 512 * 96);
  require(__atomic_load_n(&f->finalized, __ATOMIC_RELAXED) == 1);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(__atomic_load_n(&f->finalized, __ATOMIC_RELAXED) == 1);
  finish(f);
}

static int rebind_finalizer(lua_State *L) {
  require(luaL_getmetatable(L, task_userdata_metatable) == LUA_TTABLE);
  lua_newuserdatauv(L, 1024, 0);
  luaL_setmetatable(L, task_userdata_metatable);
  lua_pushnil(L);
  lua_setfield(L, 1, "__gc");
  lua_newuserdatauv(L, 1024, 0);
  luaL_setmetatable(L, task_userdata_metatable);
  lua_pushcfunction(L, finalize);
  lua_setfield(L, 1, "__gc");
  lua_newuserdatauv(L, 1024, 0);
  luaL_setmetatable(L, task_userdata_metatable);
  return 0;
}

static void finalizer_rebinding(struct fixture *f, int generational) {
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  require(luaL_newmetatable(f->main, task_userdata_metatable));
  lua_pushcfunction(f->main, finalize);
  lua_setfield(f->main, -2, "__gc");
  lua_pop(f->main, 1);
  lua_pushcfunction(f->main, rebind_finalizer);
  lua_setglobal(f->main, "rebind_finalizer");
  submit(f, 0, "rebind_finalizer(); return 51", 0);
  require(collect(f, 0) == 51);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  require(f->finalized == 2);
  finish(f);
}

static int allocate_userdata_without_managed_slot(lua_State *L) {
  unsigned char *first = lua_newuserdatauv(L, 1024, 0);
  first[0] = 23;
  first[1] = 1;
  first[1023] = 28;
  blocked_leaf(L);
  luaL_setmetatable(L, task_userdata_metatable);
  require(luaL_testudata(L, -1, task_userdata_metatable) == first);
  unsigned char *second = lua_newuserdatauv(L, 1024, 1);
  require(first != second && lua_rawlen(L, -1) == 1024);
  require(lua_getiuservalue(L, -1, 1) == LUA_TNIL);
  lua_pop(L, 1);
  require(lua_touserdata(L, 1) == first && lua_touserdata(L, 2) == second);
  second[0] = first[0];
  second[1] = 2;
  second[1023] = first[1023];
  luaL_setmetatable(L, task_userdata_metatable);
  luaL_setmetatable(L, task_userdata_metatable);
  require(luaL_testudata(L, -1, task_userdata_metatable) == second);
  lua_pushinteger(L, second[0] + second[1023]);
  native_operation_done();
  return 1;
}

static int call_without_managed_slot(lua_State *L) {
  int fields = lua_gettop(L) == 3;
  for (int i = 1; i <= 130; i++) {
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 1);
    lua_call(L, 1, 1);
    require(lua_tointeger(L, -1) == i);
    lua_pop(L, 1);
    if (fields) {
      lua_pushvalue(L, 2);
      lua_pushvalue(L, 3);
      lua_call(L, 1, 1);
      require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == 51);
      lua_pop(L, 1);
    }
  }
  blocked_leaf(L);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, -79);
  lua_call(L, 1, 1);
  require(lua_tointeger(L, -1) == 51);
  if (fields) {
    /* A peer now owns the slot. Change from a writing callback to a
     * read-only body that needs table storage, including a protected call. */
    for (int protected_call = 0; protected_call < 2; protected_call++) {
      lua_pushvalue(L, 2);
      lua_pushvalue(L, 3);
      if (protected_call)
        require(lua_pcall(L, 1, 1, 0) == LUA_OK);
      else
        lua_call(L, 1, 1);
      require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == 51);
      lua_pop(L, 1);
    }
  }
  native_operation_done();
  return 1;
}

static int identity_without_slot(lua_State *L) {
  const lua_Integer values[] = {51, LUA_MININTEGER, LUA_MAXINTEGER};
  for (int i = 0; i < 3; i++) {
    if (i == 1)
      blocked_leaf(L);
    lua_pushvalue(L, 1);
    lua_pushinteger(L, values[i]);
    lua_call(L, 1, 1);
    require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == values[i]);
    lua_pop(L, 1);
    lua_pushvalue(L, 1);
    lua_pushinteger(L, values[i]);
    require(lua_pcall(L, 1, 1, 0) == LUA_OK);
    require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == values[i]);
    lua_pop(L, 1);
  }
  /* Reentry must leave the integer path for a different argument type. */
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  lua_call(L, 1, 1);
  require(lua_rawequal(L, 2, -1));
  native_operation_done();
  return 1;
}

static int integer_loop_without_slot(lua_State *L) {
  lua_Integer value = luaL_checkinteger(L, 1);
  if (value == LUA_MAXINTEGER - 100)
    blocked_leaf(L);
  else if (value == LUA_MAXINTEGER - 99)
    native_operation_done();
  lua_pushinteger(L, value - LUA_MAXINTEGER);
  return 1;
}

static int protected_capture_without_slot(lua_State *L) {
  for (int i = 1; i <= 132; i++) {
    if (i == 132)
      blocked_leaf(L);
    lua_pushvalue(L, 1);
    if (i == 130) {
      /* A guard exits after the first capture write. The interpreter
       * must neither repeat that write nor unwind past the pcall. */
      lua_pushvalue(L, 2);
      require(lua_pcall(L, 1, 1, 0) == LUA_ERRRUN);
      require(lua_gettop(L) == 4 && lua_rawequal(L, -1, 3));
    } else {
      lua_pushliteral(L, "x");
      require(lua_pcall(L, 1, 1, 0) == LUA_OK);
      require(lua_tointeger(L, -1) == i - (i > 130));
    }
    lua_pop(L, 1);
  }
  native_operation_done();
  return 0;
}

static int protected_branch_without_managed_slot(lua_State *L) {
  for (int i = 0; i < 4; i++) {
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 41);
    require(lua_pcall(L, 1, 1, 0) == LUA_OK);
    require(lua_tointeger(L, -1) == 42);
    lua_pop(L, 1);
  }
  blocked_leaf(L);
  lua_pushvalue(L, 1);
  lua_pushinteger(L, 50);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 51);
  native_operation_done();
  return 1;
}

static int protected_trampoline(lua_State *L) {
  lua_pushinteger(L, 50);
  lua_call(L, 1, 1);
  return 1;
}

static void call_protected_trampoline(lua_State *L) {
  lua_pushcfunction(L, protected_trampoline);
  lua_pushvalue(L, 1);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 51);
}

static int protected_trampoline_without_managed_slot(lua_State *L) {
  for (int i = 0; i < 4; i++) {
    call_protected_trampoline(L);
    lua_pop(L, 1);
  }
  require(lua_gettop(L) == 3);
  lua_pushcfunction(L, protected_trampoline);
  lua_pushvalue(L, 2);
  require(lua_pcall(L, 1, 1, 0) == LUA_ERRRUN);
  require(lua_gettop(L) == 4 && lua_rawequal(L, -1, 3));
  lua_pop(L, 1);
  blocked_leaf(L);
  call_protected_trampoline(L);
  native_operation_done();
  return 1;
}

static int field_without_managed_slot(lua_State *L) {
  unsigned *calls;
  if (lua_gettop(L) == 0) {
    calls = lua_newuserdatauv(L, sizeof(*calls), 0);
    *calls = 0;
    lua_createtable(L, 0, 1);
    lua_pushcfunction(L, field_without_managed_slot);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    return 1;
  }
  calls = lua_touserdata(L, 1);
  require(calls && strcmp(lua_tostring(L, 2), "amount") == 0);
  ++*calls;
  if (*calls == 100)
    blocked_leaf(L);
  else if (*calls == 101)
    native_operation_done();
  lua_pushinteger(L, 1);
  return 1;
}

static int replacement_guard(lua_State *L) {
  lua_Integer value = luaL_checkinteger(L, 1);
  require(value > 100 && value <= 150);
  require((luaQ_current()->managed_depth != 0) == (value > 125));
  lua_pushinteger(L, value + 1000);
  return 1;
}

static int change_guard(lua_State *L) {
  lua_Integer value = luaL_checkinteger(L, 1);
  if (value == 100 || value == 125 || value == 150) {
    if (value == 100)
      lua_pushcfunction(L, replacement_guard);
    else if (value == 125)
      luaQ_pushmanaged(L, replacement_guard, 0);
    else
      lua_getglobal(L, "assert");
    lua_setglobal(L, "guard");
  }
  return 1;
}

static int replacement_binding(lua_State *L) {
  lua_pushinteger(L, 10);
  return 1;
}

static int rebind_index(lua_State *L) {
  unsigned *calls = lua_touserdata(L, 1);
  require(calls && strcmp(luaL_checkstring(L, 2), "value") == 0);
  if (++*calls == 301)
    blocked_leaf(L);
  lua_pushinteger(L, 1);
  return 1;
}

static int rebind_global(lua_State *L) {
  if (luaL_checkinteger(L, 1) == 301)
    blocked_leaf(L);
  lua_pushinteger(L, 1);
  return 1;
}

static void replace_loop_binding(struct fixture *f, const char *name) {
  wait_native(f, 1);
  require(lua_getglobal(f->main, "bindings") == LUA_TTABLE);
  lua_pushcfunction(f->main, replacement_binding);
  lua_setfield(f->main, -2, name);
  lua_pop(f->main, 1);
  release_native(f);
}

static void native_loop_rebind(struct fixture *f) {
  init(f, 1);
  lua_pushcfunction(f->main, change_guard);
  lua_setglobal(f->main, "change_guard");
  /* The current callee was loaded before the argument changed its binding.
   * Only the next iteration should see the new function and its call kind. */
  submit(f, 0,
         "guard=assert; local step=change_guard; local sum=0; "
         "for i=1,200 do sum=sum+guard(step(i)) end; "
         "return sum",
         0);
  require(collect(f, 0) == 70100);

  /* Both replacements retain the light C function tag. A cached binding
   * must stop matching before the next read, even in the same iteration. */
  unsigned *calls = lua_newuserdatauv(f->main, sizeof(*calls), 0);
  *calls = 0;
  lua_createtable(f->main, 0, 4);
  lua_pushcfunction(f->main, rebind_index);
  lua_setfield(f->main, -2, "__index");
  lua_pushvalue(f->main, -1);
  lua_setglobal(f->main, "bindings");
  require(lua_setmetatable(f->main, -2));
  lua_setglobal(f->main, "target");
  submit(f, 1,
         "local u=target; local sum=0; "
         "for i=1,250 do sum=sum+u.value+u.value end; return sum",
         0);
  replace_loop_binding(f, "__index");
  require(collect(f, 1) == 301 + 199 * 10);
  f->native_entered = f->native_release = 0;
  lua_createtable(f->main, 0, 4);
  lua_pushcfunction(f->main, rebind_global);
  lua_setfield(f->main, -2, "step");
  lua_setglobal(f->main, "bindings");
  submit(f, 2,
         "local _ENV=bindings; local function run() "
         "local sum=0; for i=1,500 do sum=sum+step(i) end; return sum end; "
         "return run()",
         0);
  replace_loop_binding(f, "step");
  require(collect(f, 2) == 301 + 199 * 10);
  finish(f);
}

static int native_loop_identity(lua_State *L) {
  require(lua_gettop(L) == 1);
  return 1;
}

static int unary_loop_without_slot(lua_State *L) {
  lua_Integer index = luaL_checkinteger(L, 1);
  require(lua_gettop(L) == 1 && lua_type(L, 2) == LUA_TNONE);
  if (index == 100) {
    blocked_leaf(L);
    require(lua_gettop(L) == 1 && lua_tointeger(L, 1) == index);
  } else if (index == 101)
    native_operation_done();
  if (index == 99)
    return 0;
  lua_pushinteger(L, -index);
  return 2;
}

static int call_loop_without_managed_slot(lua_State *L) {
  lua_Integer index = luaL_checkinteger(L, 1);
  require(lua_isboolean(L, 2) && lua_toboolean(L, 2));
  require(lua_gettop(L) == 2 && lua_checkstack(L, 2));
  lua_pushinteger(L, index);
  lua_pushcfunction(L, native_loop_identity);
  lua_rotate(L, -2, 1);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK);
  require(lua_gettop(L) == 3 && lua_tointeger(L, -1) == index);
  lua_settop(L, 2);
  if (index == 100) {
    blocked_leaf(L);
    require(lua_gettop(L) == 2 && lua_tointeger(L, 1) == index);
  } else if (index == 101)
    native_operation_done();
  lua_settop(L, 1);
  return 1;
}

static unsigned loop_events;

static void loop_count_hook(lua_State *L, lua_Debug *ar) {
  (void)L;
  require(ar->event == LUA_HOOKCOUNT);
  ++loop_events;
}

static int counted_loop_without_slot(lua_State *L) {
  /* Switch after warmup. No count event is due while the peer holds
   * the only slot across calls 100 and 101. */
  if (lua_tointeger(L, 1) == 80)
    lua_sethook(L, loop_count_hook, LUA_MASKCOUNT, 409);
  return call_loop_without_managed_slot(L);
}

static int sequence_without_slot(lua_State *L) {
  if (lua_gettop(L) == 0) {
    lua_sethook(L, loop_count_hook, LUA_MASKCOUNT, 100);
    return 0;
  }
  if (lua_istable(L, 1)) {
    blocked_leaf(L);
    require(lua_rawgeti(L, 1, 0) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == 51);
    return 1;
  }
  lua_Integer value = luaL_checkinteger(L, 1);
  if (value == 51)
    native_operation_done();
  lua_pushinteger(L, value + 1);
  return 1;
}

static int collect_after_native_operation(lua_State *L) {
  wait_for_native_operation(L);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  return 0;
}

static int inspect_native_stack(lua_State *L) {
  if (lua_gettop(L) == 0) {
    require(lua_checkstack(L, 80));
    return 0;
  }
  require(lua_isnil(L, 1) && lua_isboolean(L, 2) && lua_toboolean(L, 2));
  require(lua_isinteger(L, 3) && lua_tointeger(L, 3) == 2);
  require(lua_type(L, 4) == LUA_TSTRING &&
          strcmp(lua_tostring(L, 4), "key") == 0);
  require(lua_type(L, 5) == LUA_TTABLE && lua_type(L, 6) == LUA_TFUNCTION);
  require(lua_type(L, 7) == LUA_TTHREAD && lua_isuserdata(L, 8));
  require(lua_isinteger(L, 9) && lua_tointeger(L, 9) == 9 &&
          lua_type(L, 10) == LUA_TNONE);
  blocked_leaf(L);
  require(lua_checkstack(L, 48));
  for (int i = 0; i < 47; i++)
    lua_pushinteger(L, i);
  require(lua_gettop(L) == 56);
  for (int i = 0; i < 47; i++)
    require(lua_isinteger(L, 10 + i) && lua_tointeger(L, 10 + i) == i);
  require(lua_type(L, 1) == LUA_TNIL && lua_isuserdata(L, 8));
  lua_pushinteger(L, 51);
  native_operation_done();
  return 1;
}

static void native_operation_without_slot(struct fixture *f, lua_CFunction fn,
                                          const char *source, int gc_after) {
  init(f, 1);
  if (fn == allocate_userdata_without_managed_slot) {
    require(luaL_newmetatable(f->main, task_userdata_metatable));
    lua_pushcfunction(f->main, finalize_task_userdata);
    lua_setfield(f->main, -2, "__gc");
    lua_pop(f->main, 1);
  }
  lua_pushcfunction(f->main, fn);
  lua_setglobal(f->main, "native_table_operation");
  managed(f->main, "wait_for_native_operation",
          gc_after ? collect_after_native_operation
                   : wait_for_native_operation);
  if (gc_after) {
    lua_gc(f->main, LUA_GCINC);
    lua_gc(f->main, LUA_GCPARAM, LUA_GCPPAUSE, 5000);
  }
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  submit(f, 0, source, 0);
  wait_native(f, 1);
  if (fn == call_loop_without_managed_slot || fn == counted_loop_without_slot ||
      fn == unary_loop_without_slot) {
    int nargs = fn == unary_loop_without_slot ? 1 : 2;
    const char message[] =
        "foreign stack value retained across a full collection";
    lua_State *target = f->tasks[0].root.thread;
#if defined(__x86_64__) || defined(__aarch64__)
    require(__atomic_load_n(&G(f->main)->native_loop_bytes, __ATOMIC_RELAXED) >
            0);
#endif
    require(lua_gettop(target) == nargs && lua_tointeger(target, 1) == 100);
    lua_pushlstring(target, message, sizeof(message) - 1);
    require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
    require(lua_gettop(target) == nargs + 1 &&
            strcmp(lua_tostring(target, -1), message) == 0);
    lua_pop(target, 1);
  }
  if (!gc_after)
    require(lua_gc(f->main, LUA_GCSTOP) == 0);
  if (fn == read_native_pointer_keys) {
    require(lua_getglobal(f->main, "native_pointer_table") == LUA_TTABLE);
    lua_pushlightuserdata(f->main, (void *)&native_pointer_key);
    lua_pushinteger(f->main, 51);
    lua_settable(f->main, -3);
    lua_pop(f->main, 1);
  }
  /* The peer holds the only managed slot until the native operation ends. */
  submit(f, 1, "wait_for_native_operation(); return 52", 0);
  release_after_peer_starts(f);
  require(collect(f, 0) == 51);
  require(collect(f, 1) == 52);
  finish(f);
}

static void voluntary(struct fixture *f) {
  init(f, 1);
  submit(f, 0, "for i=1,5 do coroutine.yield(i) end; return 42", 0);
  require(collect(f, 0) == 42);
  require(f->tasks[0].dispatches >= 6);
  finish(f);
}

static int retained_yield(lua_State *L, int status, lua_KContext context) {
  require(status == LUA_YIELD && context == 17);
  require(lua_gettop(L) == 2 && lua_isinteger(L, 1) && lua_istable(L, 2));
  lua_getfield(L, 2, "closed");
  require(!lua_toboolean(L, -1));
  lua_pushvalue(L, 1);
  return 1;
}

static int yield_with_arguments(lua_State *L) {
  lua_toclose(L, 2);
  if (lua_tointeger(L, 1) == 41)
    return lua_yieldk(L, 0, 17, retained_yield);
  lua_pushinteger(L, 100);
  lua_pushinteger(L, 200);
  return lua_yieldk(L, 2, 17, retained_yield);
}

static void native_yield_arguments(struct fixture *f) {
  init(f, 1);
  lua_pushcfunction(f->main, yield_with_arguments);
  lua_setglobal(f->main, "yield_with_arguments");
  for (unsigned i = 0; i < 2; ++i)
    submit(f, i,
           "local value = ...; "
           "local handle = setmetatable({}, {__close=function(h) h.closed=true "
           "end}); "
           "assert(yield_with_arguments(value, handle) == value); "
           "assert(handle.closed); return value",
           41 + (int)i);
  require(collect(f, 0) == 41);
  require(collect(f, 1) == 42);
  finish(f);
}

static void warning_tail(void *context, const char *part, int continued) {
  struct fixture *f = context;
  unsigned value;
  require(!continued);
  if (strcmp(part, "last") == 0)
    value = 2;
  else {
    require(strcmp(part, "peer") == 0);
    value = 3;
  }
  require(pthread_mutex_lock(&f->mutex) == 0);
  require(f->started < 3);
  f->seen[f->started++] = value;
  require(pthread_mutex_unlock(&f->mutex) == 0);
}

static void warning_head(void *context, const char *part, int continued) {
  struct fixture *f = context;
  require(continued && strcmp(part, "first") == 0);
  lua_setwarnf(f->main, warning_tail, f);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->seen[f->started++] = 1;
  f->native_entered = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->native_release)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
}

static void warning_fragments(struct fixture *f) {
  LuaScheduler *s = &f->scheduler;
  initlimits(f, 2, 2);
  lua_setwarnf(f->main, warning_head, f);
  submit(f, 0, "warn('first', 'last'); return 41", 0);
  wait_native(f, 1);
  submit(f, 1, "warn('peer'); return 42", 0);
  require(pthread_mutex_lock(&s->mutex) == 0);
  while (!f->tasks[1].published &&
         !__atomic_load_n(&f->tasks[1].complete, __ATOMIC_ACQUIRE))
    require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  release_native(f);
  require(collect(f, 0) == 41);
  require(collect(f, 1) == 42);
  require(f->started == 3 && f->seen[0] == 1 && f->seen[1] == 2 &&
          f->seen[2] == 3);
  lua_setwarnf(f->main, NULL, NULL);
  finish(f);
}

static void shutdown_parked(struct fixture *f) {
  LuaScheduler *s = &f->scheduler;
  unsigned i;
  init(f, 2);
  managed(f->main, "event_wait", event_wait);
  for (i = 0; i < TASKS; i++)
    submit(f, i, "return event_wait()", 0);
  require(pthread_mutex_lock(&s->mutex) == 0);
  for (i = 0; i < TASKS; i++)
    while (!f->tasks[i].published)
      require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  require(luaSC_shutdown(s) == LUA_TK_PENDING);
  require(luaSC_shutdown(s) == LUA_TK_PENDING);
  for (i = 0; i < TASKS; i++) {
    collect_stopped(f, i);
    require(f->tasks[i].root.stop_wait == NULL && f->tasks[i].waiter == NULL);
  }
  require(f->waiters == NULL && luaSC_shutdown(s) == LUA_OK);
  finish(f);
}

static void parked_wait(struct fixture *f, int cancel) {
  LuaScheduler *s;
  init(f, 1);
  s = &f->scheduler;
  managed(f->main, "event_wait", event_wait);
  submit(f, 0, "return event_wait()", 0);
  require(pthread_mutex_lock(&s->mutex) == 0);
  while (!f->tasks[0].published)
    require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  require(f->tasks[0].slot == NULL && f->tasks[0].waiter != NULL);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  submit(f, 1, "return 42", 0);
  require(collect(f, 1) == 42);
  lua_gc(f->main, LUA_GCCOLLECT);
  if (cancel)
    require(luaTK_requeststop(&f->tasks[0].root) == LUA_OK);
  else {
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->native_release = 1;
    luaQ_wake(&f->changed, &f->waiters);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  if (cancel)
    collect_stopped(f, 0);
  else
    require(collect(f, 0) == 77);
  /* Cancellation may park again while its notifier borrow retires. */
  require(f->tasks[0].parks >= 1 && (cancel || f->tasks[0].parks == 1));
  require(f->tasks[0].root.stop_wait == NULL && f->tasks[0].waiter == NULL);
  require(f->waiters == NULL);
  finish(f);
}

static void native_saturation(struct fixture *f, int cancel, int early_return) {
  LuaScheduler *s;
  int status = -1, results = -1;
  f->admission_pause = early_return;
  /* A paused admission still has its managed slot until it parks. The
   * first task needs another slot to leave its native activation. */
  initlimits(f, early_return ? 2 : 1, 1);
  s = &f->scheduler;
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  submit(f, 0, "return block_binding()", 0);
  wait_native(f, 1);
  submit(f, 1, "return block_binding()", 0);
  if (early_return) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    while (!f->admission_paused)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
    require(pthread_mutex_lock(&s->native_mutex) == 0);
    require(s->native_waiters.head == NULL);
    require(pthread_mutex_unlock(&s->native_mutex) == 0);
  } else {
    require(pthread_mutex_lock(&s->native_mutex) == 0);
    while (s->native_waiters.head == NULL) {
      require(pthread_mutex_unlock(&s->native_mutex) == 0);
      sched_yield();
      require(pthread_mutex_lock(&s->native_mutex) == 0);
    }
    require(luaSC_nativeactive(s) == 1);
    require(f->native_entered == 1);
    require(pthread_mutex_unlock(&s->native_mutex) == 0);
    submit(f, 2, "return 42", 0);
    require(collect(f, 2) == 42);
  }
  if (cancel) {
    require(luaTK_requeststop(&f->tasks[1].root) == LUA_OK);
    collect_stopped(f, 1);
    require(pthread_mutex_lock(&s->native_mutex) == 0);
    require(s->native_waiters.head == NULL);
    require(pthread_mutex_unlock(&s->native_mutex) == 0);
    require(!luaSC_complete(&f->tasks[0]) && f->native_entered == 1);
  }
  require(luaSC_collect(f->main, &f->tasks[0], &status, &results) ==
          LUA_TK_PENDING);
  require(status == -1 && results == -1);
  release_native(f);
  require(collect(f, 0) == 500500);
  if (early_return) {
    /* The only release happened before this entrant could publish interest. */
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->admission_release = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  if (!cancel)
    require(collect(f, 1) == 500500);
  require(f->native_entered == (cancel ? 1u : 2u));
  require(s->native_waiters.head == NULL && (uint32_t)s->native == 0);
  finish(f);
}

static void wait_for_permit(struct fixture *f, unsigned id) {
  LuaScheduler *s = &f->scheduler;
  LuaExecution *execution = &f->tasks[id].fiber.execution;
  for (;;) {
    LuaWaiter *waiter;
    int found;
    require(pthread_mutex_lock(&s->native_mutex) == 0);
    for (waiter = s->native_waiters.head; waiter != NULL; waiter = waiter->next)
      if (waiter->execution == execution)
        break;
    found = waiter != NULL;
    require(pthread_mutex_unlock(&s->native_mutex) == 0);
    if (found)
      return;
    sched_yield();
  }
}

enum { FIFO_ADMISSION, CANCEL_GRANT, COMPETITIVE_ADMISSION };

static int release_native_permit(lua_State *L) {
  LuaScheduledTask *task = luaQ_current()->context;
  /* A managed C poll ends reuse without yielding the task's slice. */
  task->polls = 2;
  luaQ_poll(L);
  return 0;
}

static void native_grant_stopped_world(struct fixture *f) {
  LuaScheduler *s = &f->scheduler;
  f->hold_grant_attach = 1;
  initlimits(f, 2, 1);
  lua_gc(f->main, LUA_GCSTOP);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  managed(f->main, "release_native_permit", release_native_permit);
  submit(f, 0, "local n=block_binding(); release_native_permit(); return n", 0);
  wait_native(f, 1);
  submit(f, 1, "return block_binding()", 0);
  wait_for_permit(f, 1);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->grant_attach_seen)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 500500);

  /* Stop the world after admission grants the permit, before the binding
   * starts. The entrant must keep its grant while attachment parks. */
  lua_lock(f->main);
  luaW_stop(f->main);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->grant_attach_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_mutex_lock(&s->mutex) == 0);
  while (!f->tasks[1].published)
    require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  require(luaSC_nativeactive(s) == 1);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  luaW_start(f->main);
  lua_unlock(f->main);

  require(collect(f, 1) == 500500);
  require(f->native_entered == 2 && luaSC_nativeactive(s) == 0);
  finish(f);
}

static void native_fifo(struct fixture *f, int mode) {
  LuaScheduler *s = &f->scheduler;
  int cancel_grant = mode == CANCEL_GRANT;
  int competitive = mode == COMPETITIVE_ADMISSION;
  f->admission_fifo = 1;
  f->cancel_grant = cancel_grant;
  f->pause_hold = competitive;
  initlimits(f, 2, competitive ? 2 : 1);
  if (competitive)
    occupy_second_permit(f);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  managed(f->main, "release_native_permit", release_native_permit);
  submit(f, 0,
         competitive ? "return block_binding(...)"
                     : "local result=block_binding(...); "
                       "release_native_permit(); return result",
         0);
  wait_native(f, 1);
  for (unsigned i = 1; i <= 3; i++) {
    submit(f, i, "return block_binding(...)", (int)i);
    wait_for_permit(f, i);
  }
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (competitive && !f->pause_seen)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  f->native_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  if (cancel_grant) {
    while (!f->admission_paused)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
    /* Cancel after selection and before the scheduler wake. The request
     * must finish even while the notifier is held at that boundary. */
    require(luaTK_requeststop(&f->tasks[1].root) == LUA_OK);
    require(pthread_mutex_lock(&f->mutex) == 0);
    require(f->seen[1] == 0);
    f->admission_release = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
  }
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 500500);
  if (competitive) {
    /* Task 1 was notified before saving its context. A running task can
     * claim that free permit, and returning it needs no second notice. */
    require(luaSC_nativeactive(s) == 1);
    submit(f, 4, "return block_binding(...)", 4);
    require(collect(f, 4) == 500500 && f->seen[4] == 2);
    wait_for_permit(f, 2);
    wait_for_permit(f, 3);
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->pause_release = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  if (cancel_grant)
    collect_stopped(f, 1);
  else
    require(collect(f, 1) == 500500);
  require(collect(f, 2) == 500500);
  require(collect(f, 3) == 500500);
  if (competitive)
    release_second_permit(f);
  require(f->seen[0] == 1 &&
          f->seen[1] == (cancel_grant ? 0u : 2u + (unsigned)competitive));
  require(f->seen[2] == 3u + (unsigned)competitive - (unsigned)cancel_grant &&
          f->seen[3] == 4u + (unsigned)competitive - (unsigned)cancel_grant);
  require((uint32_t)s->native == 0 && s->native_waiters.head == NULL &&
          s->native_notices == 0 && s->native_peak == (competitive ? 2u : 1u));
  finish(f);
}

static int short_native_call(lua_State *L) {
  struct fixture *f = fixture;
  lua_Integer id = lua_tointeger(L, 1);
  require(id >= 0 && id < TASKS);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->seen[id] = ++f->native_entered;
  luaQ_wake(&f->changed, &f->waiters);
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->native_release)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  return 1;
}

static int wait_for_native_peer(lua_State *L) {
  struct fixture *f = fixture;
  LuaWorldScope depth = luaW_suspendapi();
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->seen[1])
    luaQ_wait(L, &f->mutex, &f->changed, &f->waiters);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  luaW_restoreapi(depth);
  lua_pushinteger(L, 77);
  return 1;
}

static int poll_for_native_peer(lua_State *L) {
  struct fixture *f = fixture;
  release_native_permit(L);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->seen[1])
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  lua_pushinteger(L, 77);
  return 1;
}

static void native_burst(struct fixture *f, int polling, unsigned slots) {
  LuaScheduler *s = &f->scheduler;
  initlimits(f, slots, 1);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "wait_for_native_peer",
          polling ? poll_for_native_peer : wait_for_native_peer);
  lua_pushcfunction(f->main, short_native_call);
  lua_setglobal(f->main, "short_native_call");
  submit(f, 0,
         "local f=short_native_call; f(0); f(4); return wait_for_native_peer()",
         0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->seen[0])
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  submit(f, 1, "return short_native_call(...)", 1);
  wait_for_permit(f, 1);
  release_native(f);
  require(collect(f, 0) == 77 && f->tasks[0].parks == !polling);
  require(collect(f, 1) == 1);
  require(f->seen[0] == 1 && f->seen[4] == 2 && f->seen[1] == 3);
  require((uint32_t)s->native == 0 && s->native_waiters.head == NULL &&
          s->native_peak == 1);
  finish(f);
}

static void native_lease(struct fixture *f, int continuous, unsigned permits) {
  LuaScheduler *s = &f->scheduler;
  f->native_lease_test = continuous ? 1 : 2;
  f->poll_time_ns = 1;
  initlimits(f, 2, permits);
  lua_gc(f->main, LUA_GCSTOP);
  if (permits == 2)
    occupy_second_permit(f);
  lua_pushcfunction(f->main, short_native_call);
  lua_setglobal(f->main, "short_native_call");
  submit(f, 0,
         continuous ? "local f=short_native_call; for i=1,1500 do f(0) end; "
                      "return 42"
                    : "short_native_call(0); local n=0; for i=1,1500 do "
                      "n=n+i end; return n>0 and 42",
         0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->seen[0])
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  submit(f, 1, "return short_native_call(...)", 1);
  wait_for_permit(f, 1);
  release_native(f);
  require(collect(f, 0) == 42 && f->native_lease_polls == 2);
  require(collect(f, 1) == 1);
  if (permits == 2)
    release_second_permit(f);
  require((uint32_t)s->native == 0 && s->native_waiters.head == NULL &&
          s->native_peak == permits);
  finish(f);
}

static int native_yield_value(lua_State *L) {
  lua_pushinteger(L, 43);
  return lua_yield(L, 1);
}

static int native_permit_cached(lua_State *L) {
  lua_pushboolean(L, luaSC_nativeactive(&fixture->scheduler) == 1);
  return 1;
}

static void native_lease_yield(struct fixture *f) {
  init(f, 1);
  lua_gc(f->main, LUA_GCSTOP);
  lua_pushcfunction(f->main, warm_native_permit);
  lua_setglobal(f->main, "native_noop");
  lua_pushcfunction(f->main, native_yield_value);
  lua_setglobal(f->main, "native_yield_value");
  managed(f->main, "native_permit_cached", native_permit_cached);
  submit(f, 0,
         "local co=coroutine.wrap(function() native_noop(); "
         "coroutine.yield(42) end); local result=co(); "
         "assert(native_permit_cached(), 'managed yield released permit'); "
         "local native=coroutine.wrap(native_yield_value); "
         "assert(native()==43 and not native_permit_cached()); return result",
         0);
  require(collect(f, 0) == 42);
  require(luaSC_nativeactive(&f->scheduler) == 0);
  finish(f);
}

static int hold_managed_slot(lua_State *L) {
  struct fixture *f = fixture;
  (void)L;
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->waiting = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->pause_release)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  return 0;
}

static int poll_after_native_waiter(lua_State *L) {
  hold_managed_slot(L);
  return poll_for_native_peer(L);
}

static void late_native_waiter(struct fixture *f) {
  initlimits(f, 2, 2);
  lua_gc(f->main, LUA_GCSTOP);
  f->native_release = 1;
  managed(f->main, "poll_after_native_waiter", poll_after_native_waiter);
  lua_pushcfunction(f->main, short_native_call);
  lua_setglobal(f->main, "short_native_call");
  occupy_second_permit(f);
  submit(f, 0, "short_native_call(0); return poll_after_native_waiter()", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->waiting)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);

  /* The first call returned before the new request. The other permit is
   * still occupied by a blocked call, so only the polling task can help. */
  require(luaSC_nativeactive(&f->scheduler) == 2);
  submit(f, 1, "return short_native_call(...)", 1);
  wait_for_permit(f, 1);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->pause_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 77);
  require(collect(f, 1) == 1);
  require(luaSC_nativeactive(&f->scheduler) == 1);

  release_second_permit(f);
  require(luaSC_nativeactive(&f->scheduler) == 0);
  finish(f);
}

static int callback_done(lua_State *L) {
  lua_pushboolean(
      L, __atomic_load_n(&fixture->native_callback_done, __ATOMIC_ACQUIRE));
  return 1;
}

static void callback_progress(struct fixture *f, int timed) {
  if (timed)
    f->poll_time_ns = 1; /* native return must progress with a frozen slice */
  init(f, 1);
  if (timed)
    f->scheduler.config.quantum_polls = 0;
  managed(f->main, "mark_running", mark_running);
  managed(f->main, "callback_done", callback_done);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  submit(f, 0, "return block_binding()", 0);
  wait_native(f, 1);
  submit(f, 1,
         "mark_running(); repeat local n=0; for i=1,100 do n=n+i end "
         "until callback_done(); return 42",
         0);
  release_after_peer_starts(f);
  require(collect(f, 1) == 42);
  require(collect(f, 0) == 500500);
  require(f->scheduler.reentry_waiting == 0);
  finish(f);
}

static int invoke_callback(lua_State *L) {
  struct fixture *f = fixture;
  int wait = lua_toboolean(L, 2);
  lua_settop(L, 1);
  if (wait) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->native_entered++;
    require(pthread_cond_broadcast(&f->changed) == 0);
    while (!f->native_release)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  lua_call(L, 0, 1);
  return 1;
}

static int inspect_waiting_callback(lua_State *L) {
  struct fixture *f = fixture;
  lua_State *target = f->tasks[1].root.thread;
  int reservation;
  mark_running(L);
  while (__atomic_load_n(&f->scheduler.reentry_waiting, __ATOMIC_ACQUIRE) != 1)
    sched_yield();
  /* The only slot is occupied. A callback waiting for it must leave its
   * stack available for root scanning. */
  reservation = luaX_tryreserve(target);
  require(reservation == 1);
  luaX_endreserve(target, reservation);
  return 0;
}

static void synchronous_callback(struct fixture *f) {
  init(f, 1);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "inspect_waiting_callback", inspect_waiting_callback);
  lua_pushcfunction(f->main, invoke_callback);
  lua_setglobal(f->main, "invoke_callback");
  const char *source = "local function scalar() return 4 end; "
                       "for i = 1, 8 do "
                       "  assert(invoke_callback(scalar, false) == 4) "
                       "end; return invoke_callback(function() "
                       "  local t = {}; for i = 1, 40 do t[i] = {i} end; "
                       "  collectgarbage('collect'); return t[40][1] + #t "
                       "end, ... ~= 0)";
  submit(f, 0, source, 0);
  require(collect(f, 0) == 80);
  submit(f, 1, source, 1);
  wait_native(f, 1);
  submit(f, 2, "inspect_waiting_callback(); return 42", 0);
  release_after_peer_starts(f);
  require(collect(f, 2) == 42);
  require(collect(f, 1) == 80);
  finish(f);
}

static int hold_for_native_returns(lua_State *L) {
  mark_running(L);
  while (__atomic_load_n(&fixture->scheduler.reentry_waiting,
                         __ATOMIC_ACQUIRE) != 2)
    sched_yield();
  return 0;
}

static void simultaneous_reentry(struct fixture *f) {
  initlimits(f, 1, 2);
  managed(f->main, "hold_for_native_returns", hold_for_native_returns);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  submit(f, 0, "return block_binding()", 0);
  submit(f, 1, "return block_binding()", 0);
  wait_native(f, 2);

  submit(f, 2, "hold_for_native_returns(); return 42", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->waiting)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  submit(f, 3, "return 43", 0);
  release_native(f);

  require(collect(f, 0) == 500500);
  require(collect(f, 1) == 500500);
  require(collect(f, 2) == 42);
  require(collect(f, 3) == 43);
  require(f->scheduler.native_peak == 2 && f->scheduler.reentry_waiting == 0);
  finish(f);
}

static void *backing(void *context, void *block, size_t old, size_t size) {
  struct fixture *f = context;
  void *replacement;
  if (block == NULL)
    old = 0;
  if (size == 0) {
    free(block);
    f->live -= old;
    return NULL;
  }
  if (f->deny)
    return NULL;
  replacement = realloc(block, size);
  if (replacement != NULL)
    f->live = f->live - old + size;
  return replacement;
}

static void idle_notifications(struct fixture *f) {
  unsigned i;
  observe_idle = 1;
  init(f, 4);
  require(pthread_mutex_lock(&f->idle_mutex) == 0);
  while (f->idle_entries < f->scheduler.created)
    require(pthread_cond_wait(&f->idle_changed, &f->idle_mutex) == 0);
  fprintf(stderr, "idle carriers on host notification channel: %u\n",
          f->host_channel_entries);
  require(f->host_channel_entries == 0);
  require(pthread_mutex_unlock(&f->idle_mutex) == 0);
  for (i = 0; i < TASKS; i++)
    submit(f, i, "local t={}; for i=1,300 do t[i]=i end; return t[300]", 0);
  for (i = 0; i < TASKS; i++)
    require(collect(f, i) == 300);
  finish(f);
  observe_idle = 0;
}

static int managed_then_native(lua_State *L) {
  hold_managed_slot(L);
  lua_getglobal(L, "block_binding");
  lua_call(L, 0, 1);
  return 1;
}

static int spawn_record(lua_State *L) {
  LuaScheduledTask *task = luaQ_current()->context;
  require(task->root.detached && task->root.thread == L);
  require(!luaSC_complete(task));
  lua_pushlightuserdata(L, task);
  return 1;
}

static int join_children(lua_State *L) {
  LuaWorker children[2] = {0};
  for (int i = 0; i < 2; i++) {
    children[i].thread = lua_newthread(L);
    LuaWorldScope scope = luaW_suspendapi();
    lua_pushinteger(children[i].thread, i + 1);
    luaW_restoreapi(scope);
  }
  for (int i = 0; i < 2; i++) {
    lua_State *child = children[i].thread;
    LuaWorldScope scope = luaW_suspendapi();
    require(lua_checkstack(child, 256));
    require(lua_gettop(child) == 1 && lua_tointeger(child, 1) == i + 1);
    require(lua_closethread(child, L) == LUA_OK && lua_gettop(child) == 0);
    require(luaL_loadstring(child, i == 0 ? "order = order*10+1; return 1"
                                         : "order = order*10+2; return 1") == LUA_OK);
    luaW_restoreapi(scope);
  }
  luaSC_runworkers(L, &fixture->scheduler, children, 2, NULL);
  return 0;
}

static void local_children(struct fixture *f) {
  init(f, 1);
  f->scheduler.config.quantum_polls = 0;
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "join_children", join_children);
  /* The host task holds the only processor until the join. The two newer
   * children get the same local order as the earlier detached child. */
  submit(f, 0,
         "order=0; local done=coroutine.channel(1); "
         "coroutine.spawn(function() order=order*10+3; done:send(true) end); "
         "join_children(); done:recv(); return order",
         0);
  require(collect(f, 0) == 213);
  require(luaSC_submitted(&f->scheduler) == 4 &&
          luaSC_spawns(&f->scheduler) == 0);
  finish(f);
}

/* Only this internal probe can observe an otherwise private stack address.
 * The same probe installed as an opaque extension must prohibit reuse. */
static int stack_identity(lua_State *L) {
  lua_pushlightuserdata(L, L);
  return 1;
}

static int swap_hook_count(lua_State *L) {
  int previous = lua_gethookcount(L);
  require(lua_gethook(L) == NULL && lua_gethookmask(L) == 0);
  lua_sethook(L, NULL, 0, (int)luaL_checkinteger(L, 1));
  lua_pushinteger(L, previous);
  return 1;
}

static void private_spawn_cache(struct fixture *f) {
  init(f, 1);
  f->scheduler.config.quantum_polls = 0;
  lua_gc(f->main, LUA_GCSTOP); /* exclude address recycling by the allocator */
  managed(f->main, "private_key", stack_identity);
  managed(f->main, "swap_count", swap_hook_count);
  lua_pushcfunction(f->main, stack_identity);
  lua_setglobal(f->main, "native_key");
  submit(f, 0,
         "local c = coroutine.channel() "
         "local function child(key) c:send(key()) end "
         "local function run(key) "
         "  local seen, count = {}, 0 "
         "  for i=1,64 do "
         "    coroutine.spawn(child, key) "
         "    seen[assert(c:recv())] = true "
         "  end "
         "  for _ in pairs(seen) do count = count + 1 end "
         "  return count "
         "end "
         "local private = run(private_key) "
         /* A cached child inherits the new parent's disabled hook count.
          * Its own changes must not affect its parent or its next use. */
         "local function change() c:send(swap_count(37)) end "
         "for i=1,64 do "
         "  local count = i%2 == 0 and 37 or i "
         "  swap_count(count) "
         "  coroutine.spawn(change) "
         "  assert(c:recv() == count and swap_count(0) == count) "
         "end "
         /* Exercise cached admission with both a shared argument and
          * a newly published graph, including a cycle between them. */
         "local shared = {} "
         "local function publish(old, new, i) "
         "  assert(new.owner == old and new.i == i) "
         "  old.current = new "
         "  c:send(i) "
         "end "
         "for i=1,64 do "
         "  local new = {owner=shared, i=i} "
         "  coroutine.spawn(publish, shared, new, i) "
         "  assert(c:recv() == i and shared.current == new) "
         "end "
         "assert(run(native_key) == 64) "
         "return private",
         0);
  lua_Integer stacks = collect(f, 0);
  require(stacks > 0 &&
          (f->scheduler.local_spawn_limit ? stacks < 64 : stacks == 64));
  require(luaSC_submitted(&f->scheduler) == 1 + 4 * 64);
  lua_gc(f->main, LUA_GCRESTART);
  lua_gc(f->main, LUA_GCCOLLECT);
  finish(f);
}

static void await_spawn_retirement(struct fixture *f) {
  for (int i = 0; luaSC_spawns(&f->scheduler) != 0; i++) {
    require(i < 5000);
    nanosleep(&(struct timespec){0, 1000000}, NULL);
  }
  require(luaSC_runnable(&f->scheduler) == 0);
}

static void spawn_handoff(struct fixture *f) {
  init(f, 1);
  f->scheduler.config.quantum_polls = 1000000;
  lua_gc(f->main, LUA_GCSTOP);
  /* Keep the producer at the head behind a burst of local dispatches.
   * Its children must get service before it finishes submitting the burst.
   * Use a buffered channel so a send never forces the handoff itself. */
  submit(f, 0,
         "local done, results = coroutine.channel(1), coroutine.channel(128) "
         "local rest, peers, children = coroutine.channel(1), 0, 0 "
         "local function peer() peers=peers+1; "
         "  if peers==384 then rest:send(true) end end "
         "local function child(i) children=children+1; results:send(i) end "
         "coroutine.spawn(function() "
         "  local started=peers "
         "  for i=1,128 do coroutine.spawn(child,i) end "
         "  done:send(started<=256 and children>0) "
         "end) "
         "for i=1,384 do coroutine.spawn(peer) end "
         "local ok=done:recv(); local seen={} "
         "for i=1,128 do local k=results:recv(); "
         "  assert(k>=1 and k<=128 and not seen[k]); seen[k]=true end "
         "assert(rest:recv()); return ok and children or 0",
         0);
  require(collect(f, 0) == 128);
  require(luaSC_submitted(&f->scheduler) == 514);
  await_spawn_retirement(f);
  finish(f);
}

static size_t retained_spawn_bytes(LuaScheduler *s) {
  require(pthread_mutex_lock(&s->mutex) == 0);
  require(pthread_mutex_lock(&s->stack_mutex) == 0);
  size_t bytes = s->stack_reserve.remaining * s->stack_reserve.stride;
  for (unsigned i = 0; i < s->idle_stack_count; i++)
    bytes += s->idle_stacks[i].mapping_size;
  for (unsigned i = 0; i <= s->config.slots; i++) {
    LuaScheduledTask *task = i == s->config.slots ? s->spare
                                                  : s->slots[i].idle_spawns;
    for (; task != NULL; task = task->next) {
      bytes += sizeof(*task) + task->fiber.stack.mapping_size;
      if (task->root.thread != NULL)
        bytes += (size_t)luaE_threadsize(task->root.thread);
    }
  }
  require(pthread_mutex_unlock(&s->stack_mutex) == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  return bytes;
}

static int warm_spawn_backing(lua_State *L) {
  lua_pushstring(L, "retired child string cache");
  lua_pop(L, 1);
  lua_lock(L);
  require(luaD_reallocstack(L, LUA_SPAWN_STACK_LIMIT - 10, 0));
  if (L->call_bytes == 0)
    require(luaE_extendCI(L, 0) != NULL);
  if (L->call_bytes <= LUA_ALLOC_MAX / 2)
    require(luaE_extendCI(L, 0) != NULL);
  require(L->call_bytes <= LUA_ALLOC_MAX && L->strcache != NULL);
  fixture->warm_spawn_bytes = luaCT_stackstride() + sizeof(LuaScheduledTask) +
    (size_t)luaE_threadsize(L) - luaC_taskrootbytes(L);
  lua_unlock(L);
  return 0;
}

static void spawn_backing_budget(struct fixture *f) {
  init(f, 1);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "warm_spawn_backing", warm_spawn_backing);
  submit(f, 0,
         "local done=coroutine.channel(1); coroutine.spawn(function() "
         "  warm_spawn_backing(); done:send(42) end); return (done:recv())",
         0);
  require(collect(f, 0) == 42);
  await_spawn_retirement(f);
  require(retained_spawn_bytes(&f->scheduler) <= LUA_SPAWN_SPARE_LIMIT);
  require(f->warm_spawn_bytes != 0);
  if (f->warm_spawn_bytes > LUA_SPAWN_SPARE_LIMIT)
    require(!f->scheduler.local_spawn_limit && !f->scheduler.shared_spawn_limit);
  finish(f);
}

static void spawn_bursts(struct fixture *f) {
  init(f, 1);
  f->scheduler.config.quantum_polls = 0;
  submit(f, 0,
         /* Hold every eighth stack across the retirement of its neighbours.
          * The first group alone overflows both single-slot caches. */
         "local function child(c, n, gate) "
         "  gate:recv() "
         "  c:send(n) "
         "end "
         "local function burst(n) "
         "  local c, seen = coroutine.channel(n), {} "
         "  local first, last = coroutine.channel(), coroutine.channel() "
         "  local cutoff = n-n//8 "
         "  for i=1,n do "
         "    coroutine.spawn(child, c, i, i%8==0 and last or first) "
         "  end "
         "  first:close() "
         "  for i=1,n do "
         "    if i==cutoff+1 then collectgarbage('collect'); last:close() end "
         "    local k = c:recv() "
         "    assert((k%8==0) == (i>cutoff)) "
         "    assert(k>=1 and k<=n and not seen[k]); seen[k]=true "
         "  end "
         "end "
         "burst(768); collectgarbage('collect'); burst(768); return 42",
         0);
  require(collect(f, 0) == 42);
  require(luaSC_submitted(&f->scheduler) == 1537);
  await_spawn_retirement(f);
  lua_gc(f->main, LUA_GCSTOP);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(pthread_mutex_lock(&f->scheduler.mutex) == 0);
  require(pthread_mutex_lock(&f->scheduler.stack_mutex) == 0);
  require(f->scheduler.spare_count <= f->scheduler.shared_spawn_limit);
  require(f->scheduler.slots[0].idle_spawn_count <= f->scheduler.local_spawn_limit);
  require(f->scheduler.idle_stack_count <= f->scheduler.idle_stack_limit);
  if (f->scheduler.shared_spawn_limit && f->scheduler.local_spawn_limit)
    require(f->scheduler.spare_count > 0);
  if (LUA_SPAWN_SPARE_LIMIT == 0)
    require(f->scheduler.local_spawn_limit == 0 &&
            f->scheduler.shared_spawn_limit == 0 &&
            f->scheduler.idle_stack_limit == 0 &&
            f->scheduler.stack_reserve.remaining == 0);
  require(pthread_mutex_unlock(&f->scheduler.stack_mutex) == 0);
  require(pthread_mutex_unlock(&f->scheduler.mutex) == 0);
  require(retained_spawn_bytes(&f->scheduler) <= LUA_SPAWN_SPARE_LIMIT);
  finish(f);
  require(f->scheduler.spare == NULL && f->scheduler.spare_count == 0 &&
          f->scheduler.idle_stack_count == 0 &&
          f->scheduler.stack_reserve.remaining == 0);
}

static void await_unmapped(void *address) {
  unsigned char resident;
  for (int i = 0; mincore(address, 1, &resident) == 0; i++) {
    require(i < 5000);
    nanosleep(&(struct timespec){0, 1000000}, NULL);
  }
  require(errno == ENOMEM);
}

static void set_spawn_idle_expiry(struct fixture *f, int expired) {
  LuaScheduler *s = &f->scheduler;
  require(pthread_mutex_lock(&s->mutex) == 0);
  f->expire_spawn_idle = expired;
  if (expired && s->spawn_watcher != NULL)
    require(pthread_cond_signal(&s->spawn_watcher->changed) == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
}

static uint64_t spawn_idle_deadline(LuaScheduler *s) {
  for (int i = 0;; i++) {
    require(pthread_mutex_lock(&s->mutex) == 0);
    struct timespec until = s->spawn_deadline;
    require(pthread_mutex_unlock(&s->mutex) == 0);
    if (until.tv_sec != 0)
      return (uint64_t)until.tv_sec * 1000000000 + until.tv_nsec;
    require(i < 5000);
    nanosleep(&(struct timespec){0, 1000000}, NULL);
  }
}

static void check_callback_cancels_idle(lua_State *L, void *context) {
  LuaScheduler *s = context;
  require(luaSC_callbacks(s) == 1);
  require(pthread_mutex_lock(&s->mutex) == 0);
  require(s->spawn_deadline.tv_sec == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  lua_call(L, 0, 0);
}

static void check_spawn_idle_restart(struct fixture *f) {
  LuaScheduler *s = &f->scheduler;
  uint64_t old = spawn_idle_deadline(s);
  struct timespec released, now;
  LuaCallback callback;
  require(luaL_loadstring(f->main, "return") == LUA_OK);
  require(luaCB_init(f->main, &callback, 1) == LUA_OK);
  lua_pop(f->main, 1);
  require(luaSC_callback(s, &callback, check_callback_cancels_idle, s,
                         NULL, 0, NULL) == LUA_OK);
  luaCB_revoke(&callback);
  require(luaCB_destroy(f->main, &callback) == LUA_OK);
  uint64_t after_callback = spawn_idle_deadline(s);
  require(after_callback > old);
  managed(f->main, "hold_spawn_peer", hold_managed_slot);
  submit(f, 3, "hold_spawn_peer(); return 43", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->waiting)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_mutex_lock(&s->mutex) == 0);
  require(s->spawn_deadline.tv_sec == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  require(__real_clock_gettime(CLOCK_MONOTONIC, &released) == 0);
  f->pause_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 3) == 43);
  uint64_t next = spawn_idle_deadline(s);
  require(__real_clock_gettime(CLOCK_MONOTONIC, &now) == 0);
  require(next > after_callback);
  uint64_t idle_ns = UINT64_C(900) * 1000000000;
  require(next >= (uint64_t)released.tv_sec * 1000000000 + released.tv_nsec + idle_ns);
  require(next <= (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec + idle_ns);
}

static void spawn_idle_reclaim(struct fixture *f, unsigned slots) {
  const char *burst =
    "local gate, done = coroutine.channel(), coroutine.channel(769) "
    "for i=1,769 do coroutine.spawn(function() "
    "  gate:recv(); done:send(1) end) end "
    "gate:close() "
    "local sum = 0 "
    "for i=1,769 do sum = sum + assert(done:recv()) end "
    "return sum";
  LuaScheduler *s = &f->scheduler;
  void *spare[3] = {0};
  simulate_spawn_idle = 1;
  init(f, slots);
  submit(f, 0, burst, 0);
  require(collect(f, 0) == 769);
  await_spawn_retirement(f);
  require(pthread_mutex_lock(&s->mutex) == 0);
  require(pthread_mutex_lock(&s->stack_mutex) == 0);
  if (s->spare != NULL) spare[0] = s->spare->fiber.stack.mapping;
  if (s->stack_reserve.remaining != 0) spare[1] = s->stack_reserve.next;
  for (unsigned i = 0; i < slots; i++) {
    LuaScheduledTask *local = s->slots[i].idle_spawns;
    if (local != NULL) spare[2] = local->fiber.stack.mapping;
  }
  if (s->batch_stacks)
    require(spare[0] != NULL && spare[1] != NULL && spare[2] != NULL);
  require(pthread_mutex_unlock(&s->stack_mutex) == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  if (s->batch_stacks) check_spawn_idle_restart(f);
  set_spawn_idle_expiry(f, 1);
  for (unsigned i = 0; i < sizeof(spare) / sizeof(*spare); i++)
    if (spare[i] != NULL) await_unmapped(spare[i]);
  set_spawn_idle_expiry(f, 0);

  /* Submit again after expiry. Its host-owned stack enters the reserve
   * only after every carrier has gone back to sleep. */
  submit(f, 1, "return 42", 0);
  luaSC_wait(&f->tasks[1]);
  void *mapping = f->tasks[1].fiber.stack.mapping;
  for (int i = 0;; i++) {
    unsigned asleep = 0;
    require(pthread_mutex_lock(&s->mutex) == 0);
    for (LuaCarrier *carrier = s->idle; carrier != NULL; carrier = carrier->idle_next)
      asleep++;
    require(pthread_mutex_unlock(&s->mutex) == 0);
    if (asleep == luaSC_workercount(s)) break;
    require(i < 5000);
    nanosleep(&(struct timespec){0, 1000000}, NULL);
  }
  require(collect(f, 1) == 42);
  if (s->idle_stack_limit != 0) {
    unsigned char resident;
    require(mincore(mapping, 1, &resident) == 0);
  }
  set_spawn_idle_expiry(f, 1);
  await_unmapped(mapping);
  set_spawn_idle_expiry(f, 0);
  submit(f, 2, burst, 0);
  require(collect(f, 2) == 769);
  await_spawn_retirement(f);
  finish(f);
  simulate_spawn_idle = 0;
}

static void local_spawn_cache(struct fixture *f) {
  init(f, 1);
  f->scheduler.config.quantum_polls = 0;
  managed(f->main, "spawn_record", spawn_record);
  submit(f, 0,
         "local c, threads, records = coroutine.channel(), {}, {} "
         "local function child(i) "
         "  threads[i] = coroutine.running(); c:send(spawn_record()) "
         "end "
         "for i=1,64 do "
         "  coroutine.spawn(child, i); records[c:recv()] = true "
         "end "
         "collectgarbage('collect') "
         "local seen, count = {}, 0 "
         "for i=1,64 do "
         "  local t = threads[i]; assert(not seen[t]); seen[t] = true "
         "  assert(coroutine.status(t) == 'dead') "
         "end "
         "for _ in pairs(records) do count = count + 1 end "
         "return count",
         0);
  lua_Integer records = collect(f, 0);
  require(records > 0 && records <= 64);
  if (f->scheduler.local_spawn_limit) {
    require(records < 64);
    require(__atomic_load_n(&f->scheduler.slots[0].idle_spawn_count,
                            __ATOMIC_RELAXED) > 0);
  }
  require(luaSC_spawns(&f->scheduler) == 0);
  require(luaSC_submitted(&f->scheduler) == 65);
  finish(f);
}

static void spawn_recursive_generational(struct fixture *f) {
  init(f, 3);
  lua_gc(f->main, LUA_GCGEN);
  submit(f, 0,
         "local spawn, channel = coroutine.spawn, coroutine.channel "
         "local function branch(parent, first, size) "
         "  if size == 1 then parent:send(first); return end "
         "  local replies, sum, step = channel(), 0, size//10 "
         "  for i=0,9 do spawn(branch, replies, first+i*step, step) end "
         "  for i=1,10 do sum=sum+replies:recv() end "
         "  parent:send(sum) "
         "end "
         "for i=1,3 do "
         "  local replies = channel() "
         "  spawn(branch, replies, 0, 10000) "
         "  assert(replies:recv() == 49995000) "
         "end "
         "return 42", 0);
  require(collect(f, 0) == 42);
  await_spawn_retirement(f);
  require(luaSC_submitted(&f->scheduler) == 1 + 3 * 11111);
  lua_gc(f->main, LUA_GCCOLLECT);
  finish(f);
}

static void native_recall_after_idle(struct fixture *f, int timed) {
  unsigned idle_entries;
  observe_idle = 1;
  observe_recall = timed;
  init(f, 1);
  if (timed)
    f->scheduler.config.quantum_polls = 0;
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "managed_then_native", managed_then_native);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  require(pthread_mutex_lock(&f->idle_mutex) == 0);
  while (f->idle_entries < f->scheduler.created)
    require(pthread_cond_wait(&f->idle_changed, &f->idle_mutex) == 0);
  require(pthread_mutex_unlock(&f->idle_mutex) == 0);
  submit(f, 0, "return managed_then_native()", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->waiting)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_mutex_lock(&f->idle_mutex) == 0);
  idle_entries = f->idle_entries;
  require(pthread_mutex_unlock(&f->idle_mutex) == 0);
  submit(f, 1, "return 42", 0);
  /* The spare parks again with a task queued and the sole slot still held. */
  require(pthread_mutex_lock(&f->idle_mutex) == 0);
  while (f->idle_entries == idle_entries)
    require(pthread_cond_wait(&f->idle_changed, &f->idle_mutex) == 0);
  require(pthread_mutex_unlock(&f->idle_mutex) == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->pause_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  while (!f->native_entered)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 1) == 42);
  require(!luaSC_complete(&f->tasks[0]));
  release_native(f);
  require(collect(f, 0) == 500500);
  finish(f);
  observe_idle = 0;
}

/* The first job offers its slot before any peer needs it. A full wait
 * with no renewal must be enough to run the peer on the spare worker. */
static void native_recall_late_peer(struct fixture *f, unsigned slots) {
  observe_recall = 1;
  initlimits(f, slots, 2);
  f->scheduler.config.quantum_polls = 0;
  lua_gc(f->main, LUA_GCSTOP);
  lua_pushcfunction(f->main, warm_native_permit);
  lua_setglobal(f->main, "warm");
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block");
  if (slots == 2) {
    /* Only the native slot can run the arriving peer. */
    managed(f->main, "hold", hold_managed_slot);
    submit(f, 2, "hold(); return 43", 0);
    require(pthread_mutex_lock(&f->mutex) == 0);
    while (!f->waiting)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
  }
  submit(f, 0, "warm(); return block()", 0);
  wait_native(f, 1);
  submit(f, 1, "return 42", 0);
  require(collect(f, 1) == 42);
  require(!luaSC_complete(&f->tasks[0]));
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->pause_release = 1;
  f->native_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 500500);
  if (slots == 2)
    require(collect(f, 2) == 43);
  finish(f);
  require(recall_timeouts == 1);
}

static int current_carrier(lua_State *L) {
  LuaScheduledTask *task = luaQ_current()->context;
  lua_pushinteger(L, task->carrier->index);
  return 1;
}

static void standby_carriers(struct fixture *f) {
  initlimits(f, 1, 3);
  lua_gc(f->main, LUA_GCSTOP);
  managed(f->main, "current_carrier", current_carrier);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");

  submit(f, 0, "return current_carrier()", 0);
  require(collect(f, 0) <= 1);
  for (unsigned i = 1; i <= 3; i++)
    submit(f, i, "return block_binding()", 0);
  wait_native(f, 3);
  require(luaSC_nativeactive(&f->scheduler) == 3);
  require(luaSC_workercount(&f->scheduler) == 4);

  /* Only one of the four carrier threads can execute this task. */
  submit(f, 4, "current_carrier(); return 42", 0);
  require(collect(f, 4) == 42);
  release_native(f);
  for (unsigned i = 1; i <= 3; i++)
    require(collect(f, i) == 500500);
  require(luaSC_nativeactive(&f->scheduler) == 0);
  require(luaSC_workercount(&f->scheduler) == 4);
  submit(f, 5, "return current_carrier()", 0);
  require(collect(f, 5) <= 1);
  finish(f);
}

static void native_worker_creation(struct fixture *f, int shutdown,
                                   unsigned block_failure) {
  LuaScheduler *s = &f->scheduler;
  unsigned initial = block_failure ? block_failure : 3;
  initlimits(f, initial - 1, 2);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  submit(f, 0, "return block_binding()", 0);
  wait_native(f, 1);

  if (shutdown)
    f->hold_creation = 1;
  else if (block_failure)
    __atomic_store_n(&fail_carrier_block, 1, __ATOMIC_RELAXED);
  else
    fail_carrier = 0;
  submit(f, 1, "return block_binding()", 0);
  if (shutdown) {
    require(pthread_mutex_lock(&f->mutex) == 0);
    while (!f->creation_entered)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    f->shutting_down = 1;
    require(pthread_mutex_unlock(&f->mutex) == 0);
    require(luaSC_workercount(s) == initial && luaSC_nativeactive(s) == 1);
    submit(f, 2, "return 42", 0);
    require(collect(f, 2) == 42);
    require(luaSC_shutdown(s) == LUA_TK_PENDING);
    require(luaSC_destroy(f->main, s) == EBUSY);
    require(pthread_mutex_lock(&f->mutex) == 0);
    f->release_creation = 1;
    require(pthread_cond_broadcast(&f->changed) == 0);
    require(pthread_mutex_unlock(&f->mutex) == 0);
    collect_stopped(f, 1);
    require(luaSC_workercount(s) == initial + 1 && luaSC_nativeactive(s) == 1);
  } else {
    collect_one(f, 1, LUA_ERRMEM);
    require(lua_type(f->main, -1) == LUA_TSTRING &&
            strcmp(lua_tostring(f->main, -1), "not enough memory") == 0);
    lua_pop(f->main, 1);
    require(luaSC_workercount(s) == initial && luaSC_nativeactive(s) == 1);
    submit(f, 2, "return block_binding()", 0);
  }

  require(pthread_mutex_lock(&f->mutex) == 0);
  if (shutdown)
    require(f->native_entered == 1);
  else {
    while (f->native_entered != 2)
      require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
    require(luaSC_workercount(s) == initial + 1 && luaSC_nativeactive(s) == 2);
  }
  f->native_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  if (shutdown)
    collect_stopped(f, 0);
  else
    require(collect(f, 0) == 500500);
  if (!shutdown)
    require(collect(f, 2) == 500500);
  require(luaSC_nativeactive(s) == 0);
  finish(f);
}

static void idle_affinity(struct fixture *f) {
  LuaScheduler *s = &f->scheduler;
  unsigned observed, i;
  observe_idle = 1;
  init(f, 4);
  managed(f->main, "pinned_wait", pinned_wait);
  submit(f, 0, "return pinned_wait()", 0);
  require(pthread_mutex_lock(&s->mutex) == 0);
  while (!f->tasks[0].published)
    require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  for (;;) {
    require(pthread_mutex_lock(&f->idle_mutex) == 0);
    observed = f->idle_entries;
    require(pthread_mutex_unlock(&f->idle_mutex) == 0);
    require(pthread_mutex_lock(&s->mutex) == 0);
    for (i = 0; i < s->config.carriers; i++)
      if (luaSC_carrier(s, i)->idle_link == NULL)
        break;
    if (i == s->config.carriers) {
      LuaCarrier *required = f->tasks[0].carrier;
      LuaCarrier **link = &s->idle;
      /* Put every ineligible sleeper ahead of the required carrier. */
      while (*link != required)
        link = &(*link)->idle_next;
      *link = required->idle_next;
      if (*link != NULL)
        (*link)->idle_link = link;
      required->idle_next = NULL;
      for (; *link != NULL; link = &(*link)->idle_next) {
      }
      *link = required;
      required->idle_link = link;
      require(s->idle != required && f->tasks[0].affinity == required);
      require(pthread_mutex_unlock(&s->mutex) == 0);
      break;
    }
    require(pthread_mutex_unlock(&s->mutex) == 0);
    require(pthread_mutex_lock(&f->idle_mutex) == 0);
    while (observed == f->idle_entries)
      require(pthread_cond_wait(&f->idle_changed, &f->idle_mutex) == 0);
    require(pthread_mutex_unlock(&f->idle_mutex) == 0);
  }
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->native_release = 1;
  luaQ_wake(&f->changed, &f->waiters);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 77);
  finish(f);
  observe_idle = 0;
}

static void destroy_while_reaping(struct fixture *f) {
  LuaScheduler *s = &f->scheduler;
  initlimits(f, 1, 2);
  lua_pushcfunction(f->main, block_binding);
  lua_setglobal(f->main, "block_binding");
  submit(f, 0, "return block_binding()", 0);
  submit(f, 1, "return block_binding()", 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (f->native_entered < 2)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  f->native_release = 1;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 500500);
  require(collect(f, 1) == 500500);

  require(luaSC_workercount(s) == 3);
  f->destroyer = pthread_self();
  f->retired_worker = luaSC_carrier(s, 2)->thread;
  __atomic_store_n(&f->observe_reap, 1, __ATOMIC_RELEASE);
  require(luaSC_setcarrierlimit(s, 2, 0) == 0);
  /* Hold the reaper until destruction begins joining its live workers. */
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (f->retired_joins == 0)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  finish(f);
  require(f->retired_joins == 1 && f->teardown_joins == 2);
}

static void startup_failures(struct fixture *f) {
  LuaSchedulerConfig config = {.slots = 2,
                               .carriers = 3,
                               .native_limit = 1,
                               .quantum_polls = 1,
                               .callback_limit = 1};
  LuaScheduler other = {0};
  fixture = f;
  f->main = lua_newstate(backing, f, 42);
  require(f->main != NULL);
  /* Fail successive calls until a complete startup no longer reaches
   * the injection point. Reuse the same state after each rollback. */
  int *failures[] = {&fail_mutex, &fail_condition, &fail_carrier};
  for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
    int *counter = failures[i];
    for (int n = 0;; ++n) {
      *counter = n;
      int status = luaSC_init(f->main, &f->scheduler, &config);
      if (status == 0) {
        require(n > 0 && *counter == 0);
        *counter = -1;
        require(luaSC_destroy(f->main, &f->scheduler) == 0);
        break;
      }
      require(status == EAGAIN && *counter == -1);
      require(!f->scheduler.ready && G(f->main)->scheduler == NULL &&
              G(f->main)->slot_caches == NULL);
    }
  }
  f->deny = 1;
  config.slots = 16;
  config.carriers = 17;
  require(luaSC_init(f->main, &f->scheduler, &config) == ENOMEM);
  require(f->main->l_G->scheduler == NULL && f->main->l_G->slot_caches == NULL);
  f->deny = 0;
  config.slots = 1;
  config.carriers = 2;
  require(luaSC_init(f->main, &f->scheduler, &config) == 0);
  require(luaSC_init(f->main, &other, &config) == EBUSY);
  require(f->main->l_G->scheduler == &f->scheduler);
  {
    lua_State *L = lua_newthread(f->main);
    require(luaL_loadstring(L, "return 42") == LUA_OK);
    fail_mapping = 1;
    require(luaSC_submit(&f->scheduler, &f->tasks[0], L, 0) == ENOMEM);
    require(live_mapping_bytes == 0 &&
            f->tasks[0].root.phase == LUA_TASK_UNUSED);
    fail_protection = 1;
    require(luaSC_submit(&f->scheduler, &f->tasks[0], L, 0) == ENOMEM);
    require(live_mapping_bytes == 0 &&
            f->tasks[0].root.phase == LUA_TASK_UNUSED);
    lua_pop(f->main, 1);
  }
  {
    LuaStackReserve reserve = {0};
    LuaFiber fiber;
    LuaFiberStack stack;
    /* Failure after the first stack must discard the entire reservation
     * and still allow a single guarded stack to be allocated. */
    fail_protection = 2;
    stack = luaCT_takestack(&reserve);
    require(!fail_protection && !stack.mapping && !reserve.remaining &&
            live_mapping_bytes == 0);
    require(luaCT_create(&fiber, stack, NULL, NULL) == 0);
    luaCT_unmap(luaCT_release(&fiber));
    luaCT_freereserve(&reserve);
    require(live_mapping_bytes == 0);
  }
  submit(f, 0, "return 42", 0);
  require(collect(f, 0) == 42);
  require(luaSC_destroy(f->main, &f->scheduler) == 0);
  lua_close(f->main);
  require(f->live == 0);
}

static void nursery_wait(lua_State *L, const char *name) {
  for (;;) {
    int ready;
    lua_getglobal(L, name);
    ready = lua_toboolean(L, -1);
    lua_pop(L, 1);
    if (ready)
      return;
    sched_yield();
  }
}

static int nursery_native(lua_State *L) {
  lua_pushvalue(L, 1);
  lua_setglobal(L, "nursery_native_root");
  return lua_getfield(L, 1, "answer") == LUA_TNUMBER;
}

static int nursery_inspect(lua_State *L) {
  const TValue *value = s2v(L->ci->func.p + 1);
  require(ttistable(value));
  lua_pushboolean(L, luaC_tasktable(hvalue(value)));
  lua_pushinteger(L, luaC_taskrootcount(L));
  return 2;
}

static int nursery_marking(lua_State *L) {
  lua_pushboolean(L, L->task_mark_scan != 0);
  return 1;
}

static int nursery_layout_count(lua_State *L) {
  const TValue *value = s2v(L->ci->func.p + 1);
  unsigned count = 0;
  require(ttistable(value) && luaC_tasktable(hvalue(value)));
  require(luaH_recordshape(hvalue(value)->node) != 0);
  const LuaTaskHeap *heap = &L->task_owner->heap;
  for (unsigned i = 0; i < heap->root_count; i++)
    count += (heap->roots[i] & LUA_TASK_ROOT_LAYOUT) != 0;
  lua_pushinteger(L, count);
  return 1;
}

static int resize_task_table(lua_State *L, int trace) {
  Table *table;
  lua_lock(L);
  if (trace) {
    /* Start a shared trace with the task still owning both table parts.
     * Generational collection drives its own minor cycles. */
    luaW_stop(L);
    if (luaC_kind(G(L)) == KGC_INC) {
      if (!luaC_tracing(L))
        luaC_runtilstate(L, GCSpropagate, 1);
      require(luaC_tracing(L));
    }
    luaW_start(L);
  }
  table = hvalue(s2v(L->ci->func.p + 1));
  require(luaC_tasktable(table));
  luaH_resize(L, table, table->asize * 2, 8);
  lua_unlock(L);
  return 0;
}

static int nursery_resize(lua_State *L) { return resize_task_table(L, 0); }

static int resize_retained_rows(lua_State *L) {
  return resize_task_table(L, 1);
}

static int nursery_roundtrip(lua_State *L) {
  struct fixture *f = fixture;
  size_t length;
  const char *bytes;
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  require(lua_pcall(L, 1, 2, 0) == LUA_OK);
  require(lua_toboolean(L, -2) && lua_tointeger(L, -1) == 42);
  require(lua_getfield(L, 2, "payload") == LUA_TSTRING);
  bytes = lua_tolstring(L, -1, &length);
  require(bytes != NULL && length == 168);
  /* The task reserves a shared page slot until collection seals its heap. */
  char *data = lua_newuserdatauv(L, 32, 0);
  LuaAllocBlock *block = (LuaAllocBlock *)(data - udatamemoffset(0)) - 1;
  require(luaMP_page(block) != NULL && !luaMP_taskprivate(luaMP_page(block)));
  require(!(luaMP_header(block) & LUA_BLOCK_COLLECTABLE));
  data[0] = 37;
  data[31] = 42;
  blocked_leaf(L);
  require(luaMP_header(block) & LUA_BLOCK_COLLECTABLE);
  require(lua_touserdata(L, -1) == data && data[0] == 37 && data[31] == 42);
  lua_pop(L, 1);
  require(memcmp(bytes + length - 14, "private record", 14) == 0);
  lua_pushvalue(L, -1);
  lua_xmove(L, f->main, 1);
  lua_pushvalue(L, 2);
  lua_xmove(L, f->main, 1);
  lua_pushinteger(L, 42);
  return 1;
}

static int native_array(lua_State *L) {
  lua_Integer first = luaL_checkinteger(L, 1);
  int nested = lua_istable(L, 2);
  lua_newtable(L);
  for (int i = 1; i <= 6; i++) {
    if (nested && i == 1)
      lua_pushvalue(L, 2);
    else
      lua_pushinteger(L, first + i - 1);
    lua_rawseti(L, -2, i);
    if (nested) {
      require(lua_rawlen(L, -1) == (lua_Unsigned)i);
      if (i == 1) {
        require(lua_rawgeti(L, -1, i) == LUA_TTABLE);
        require(lua_rawequal(L, -1, 2));
      } else {
        require(lua_rawgeti(L, -1, i) == LUA_TNUMBER);
        require(lua_tointeger(L, -1) == first + i - 1);
      }
      lua_pop(L, 1);
    }
  }
  if (nested) {
    lua_pushnil(L);
    lua_rawseti(L, -2, 3);
    require(lua_rawgeti(L, -1, 3) == LUA_TNIL);
    lua_pop(L, 1);
    lua_pushinteger(L, first + 2);
    lua_rawseti(L, -2, 3);
  }
  return 1;
}

static void nursery_native_call(struct fixture *f, int generational) {
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  managed(f->main, "nursery_inspect", nursery_inspect);
  lua_pushcfunction(f->main, nursery_roundtrip);
  lua_setglobal(f->main, "nursery_roundtrip");
  lua_pushcfunction(f->main, native_array);
  lua_setglobal(f->main, "native_array");
  submit(
      f, 0,
      "local array=native_array(41); assert(nursery_inspect(array)); "
      "local sample={('private record'):rep(12)}; "
      "local private,edges=nursery_inspect(sample); "
      "local row={child={answer=42,note=('child only'):rep(16)},"
      "           payload=('private record'):rep(12)}; "
      "assert(nursery_inspect(row)); "
      "local result=nursery_roundtrip(function(value) "
      "  return nursery_inspect(value),value.child.answer "
      "end,row); assert(private and edges==0 and array[2]==42); return result",
      0);
  wait_native(f, 1);
  for (unsigned i = 0; i < 4; i++)
    require(lua_gc(f->main, LUA_GCSTEP, (size_t)0) >= 0);
  require(lua_gc(f->main, LUA_GCCOLLECT) == 0);
  release_native(f);
  require(collect(f, 0) == 42);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(lua_getfield(f->main, -1, "payload") == LUA_TSTRING);
  require(lua_rawlen(f->main, -1) == 168);
  require(lua_tostring(f->main, -1) == lua_tostring(f->main, -3));
  lua_pop(f->main, 1);
  require(lua_getfield(f->main, -1, "child") == LUA_TTABLE);
  require(lua_getfield(f->main, -1, "note") == LUA_TSTRING);
  require(lua_rawlen(f->main, -1) == 160);
  lua_pop(f->main, 1);
  require(lua_getfield(f->main, -1, "answer") == LUA_TNUMBER);
  require(lua_tointeger(f->main, -1) == 42);
  lua_pop(f->main, 4);
  finish(f);
}

static void nursery_native_allocation(struct fixture *f, int generational) {
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  managed(f->main, "nursery_inspect", nursery_inspect);
  lua_pushcfunction(f->main, native_array);
  lua_setglobal(f->main, "native_array");
  submit(f, 0,
         "local first=native_array(41,{41}); assert(nursery_inspect(first)); "
         "for i=1,30000 do "
         "  local row=native_array(i); "
         "  if i%100==0 then assert(nursery_inspect(row) and row[6]==i+5) end "
         "end; "
         "assert(nursery_inspect(first)); return first",
         0);
  collect_one(f, 0, LUA_OK);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(lua_rawlen(f->main, -1) == 6);
  require(lua_rawgeti(f->main, -1, 1) == LUA_TTABLE);
  require(lua_rawgeti(f->main, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(f->main, -1) == 41);
  lua_pop(f->main, 2);
  for (int i = 2; i <= 6; ++i) {
    lua_rawgeti(f->main, -1, i);
    require(lua_isinteger(f->main, -1) && lua_tointeger(f->main, -1) == 40 + i);
    lua_pop(f->main, 1);
  }
  lua_pop(f->main, 1);
  finish(f);
}

static int native_string_callback(lua_State *L) {
  char input[80];
  unsigned byte = (unsigned)luaL_checkinteger(L, 2) % 128;
  const char *copy;
  memset(input, 'x', sizeof(input));
  input[8] = '\0';
  input[9] = (char)byte;
  copy = lua_pushlstring(L, input, sizeof(input));
  memset(input, 'y', sizeof(input));
  lua_pushvalue(L, 1);
  lua_pushvalue(L, -2);
  lua_call(L, 1, 0);
  require(copy[0] == 'x' && copy[8] == '\0' && (unsigned char)copy[9] == byte &&
          copy[79] == 'x' && copy[80] == '\0');
  return 1;
}

static int native_publish_strings(lua_State *L) {
  enum { count = 2048 };
  char bytes[80];
  memset(bytes, 'z', sizeof(bytes));
  luaL_checkstack(L, count, "native strings");
  for (int i = 0; i < count - 1; i++) {
    bytes[9] = (char)(i % 128);
    lua_pushlstring(L, bytes, sizeof(bytes));
  }
  bytes[9] = 'z';
  lua_pushlstring(L, bytes, sizeof(bytes));
  lua_setglobal(L, "published_string");
  return 0;
}

static void nursery_native_strings(struct fixture *f, int generational) {
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  lua_pushcfunction(f->main, native_string_callback);
  lua_setglobal(f->main, "copy_string");
  lua_pushcfunction(f->main, native_publish_strings);
  lua_setglobal(f->main, "publish_strings");
  submit(f, 0,
         "local saved_rows={}; "
         "for i=1,4096 do "
         "  local k=i%32; local s=string.rep('a\\0',k+20,'-'); "
         "  saved_rows[k]={s,i}; "
         "end; "
         "for k=0,31 do "
         "  local row=saved_rows[k]; "
         "  assert(row[2]%32==k and #row[1]==3*(k+20)-1); "
         "  assert(row[1]:sub(-5)=='a\\0-a\\0') "
         "end; "
         "local function check(s) assert(#s==80 and s:byte(9)==0) end; "
         "local before=collectgarbage('count'); "
         "local saved=copy_string(function(s) check(s); "
         "collectgarbage('collect') end,42); "
         "for i=1,9000 do "
         "  assert(copy_string(check,i):byte(10)==i%128); "
         "  assert(copy_string(check,i):byte(10)==i%128) "
         "end; "
         "assert(collectgarbage('count') < before+1024); "
         "publish_strings(); collectgarbage('collect'); "
         "local after=collectgarbage('count'); "
         "assert(after>0 and after<before+1024); "
         "assert(saved:byte(10)==42 and published_string==('z'):rep(80)); "
         "return 42",
         0);
  require(collect(f, 0) == 42);
  finish(f);
}

static int nursery_recycled_page(lua_State *L) {
  const struct fixture *f = fixture;
  const TValue *value = s2v(L->ci->func.p + 1);
  require(ttistable(value) && luaC_tasktable(hvalue(value)));
  require(L->task_owner->heap.page_list != NULL);
  for (const LuaAllocPage *page = L->task_owner->heap.page_list; page != NULL;
       page = page->next) {
    require(luaMP_taskprivate(page));
    for (size_t j = 0; j < sizeof(f->spare_pages) / sizeof(f->spare_pages[0]);
         j++) {
      if ((uintptr_t)page == f->spare_pages[j]) {
        lua_pushboolean(L, 1);
        return 1;
      }
    }
  }
  lua_pushboolean(L, f->spare_pages[0] == 0);
  return 1;
}

static void remember_spare_pages(struct fixture *f) {
  global_State *g = G(f->main);
  const LuaAllocPage *page;
  memset(f->spare_pages, 0, sizeof(f->spare_pages));
  require(pthread_mutex_lock(&g->allocation_spare_mutex) == 0);
  page = g->allocation_spare;
  require((page != NULL) ==
          (luaM_sparelimit(g) >= LUA_ALLOC_PAGE_MAX + LUA_ALLOC_PAGE_BACKING_EXTRA));
  for (size_t i = 0;
       page != NULL && i < sizeof(f->spare_pages) / sizeof(f->spare_pages[0]);
       i++, page = page->next)
    f->spare_pages[i] = (uintptr_t)page;
  require(pthread_mutex_unlock(&g->allocation_spare_mutex) == 0);
}

static int nursery_array_storage(lua_State *L) {
  Table *array = hvalue(s2v(L->ci->func.p + 1));
  require(luaC_tasktable(array) && array->asize >= 5000);
  LuaAllocBlock *block =
      (LuaAllocBlock *)(luaH_array(array) - array->asize) - 1;
  require(fixture->scheduler.slots[0].stack_pages.backing == NULL);
  if (fixture->array_storage)
    require(fixture->array_storage == (uintptr_t)block);
  fixture->array_storage = (uintptr_t)block;
  fixture->array_storage_bytes = luaH_arraybytes(array->asize) + sizeof(*block);
  return 0;
}

static void nursery_array_reuse(struct fixture *f, int custom) {
  LuaSlotAllocPages *slot = &f->scheduler.slots[0].stack_pages;
  managed(f->main, "array_storage", nursery_array_storage);
  size_t limit = luaM_sparelimit(G(f->main));
  for (unsigned i = 3; i < 5; i++) {
    if (slot->backing == NULL)
      f->array_storage = 0;
    submit(f, i,
           "local a={}; for i=1,5000 do a[i]=i end; "
           "array_storage(a); assert(a[5001]==nil and #a==5000); "
           "return a[4999]",
           0);
    require(collect(f, i) == 4999);
    require(f->array_storage != 0);
    if (custom || f->array_storage_bytes > limit)
      require(slot->backing == NULL && !slot->backing_bytes);
    else
      require((uintptr_t)slot->backing == f->array_storage &&
              slot->backing_bytes <= G(f->main)->allocation_spare_bytes);
  }
  if (!custom) {
    void *context;
    lua_Alloc alloc = lua_getallocf(f->main, &context);
    size_t previous = slot->backing_bytes;
    /* A larger array must receive fresh storage, including empty tags. */
    submit(f, 5,
           "local a=table.create(10000); assert(next(a)==nil); "
           "a[10000]=42; return a[10000]",
           0);
    require(collect(f, 5) == 42);
    if (luaH_arraybytes(10000) + sizeof(LuaAllocBlock) <= limit) {
      require(slot->backing_bytes > previous);
      require((uintptr_t)slot->backing != f->array_storage);
    } else
      require(slot->backing == NULL && !slot->backing_bytes);
    lua_setallocf(f->main, alloc, context);
    require(slot->backing == NULL && !slot->backing_bytes);
  }
}

static void nursery_recycled_pages(struct fixture *f, int generational,
                                   int custom) {
  if (custom)
    initwithstate(f, 1, 1, lua_newstate(backing, f, 42));
  else
    init(f, 1);
  managed(f->main, "recycled_page", nursery_recycled_page);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  nursery_array_reuse(f, custom);
  if (custom)
    lua_gc(f->main, LUA_GCCOLLECT);
  /* A task returning only a scalar can give its private backing directly
   * to the next task without waiting for a shared collection. */
  submit(f, 0, "local rows={}; for i=1,4096 do rows[i]={} end; return #rows",
         0);
  require(collect(f, 0) == 4096);
  remember_spare_pages(f);
  submit(f, 1,
         "local rows={}; for i=1,4096 do rows[i]={} end; "
         "assert(recycled_page(rows)); "
         "for i=1,#rows do assert(next(rows[i])==nil) end; return #rows",
         0);
  require(collect(f, 1) == 4096);
  if (custom) {
    global_State *g = G(f->main);
    require(g->allocation_spare_bytes <= luaM_sparelimit(g));
    lua_gc(f->main, LUA_GCCOLLECT);
    require(g->allocation_spare_bytes == 0);
    finish(f);
    require(f->live == 0);
    return;
  }
  lua_gc(f->main, LUA_GCSTOP);
  require(luaL_dostring(f->main, "local rows={}; "
                                 "for i=1,50000 do rows[i]={} end; "
                                 "assert(#rows==50000)") == LUA_OK);
  lua_gc(f->main, LUA_GCCOLLECT);
  lua_gc(f->main, LUA_GCRESTART);
  remember_spare_pages(f);

  submit(f, 2,
         "local rows={}; for i=1,8192 do rows[i]={} end; "
         "assert(recycled_page(rows)); "
         "rows[512][1]=42; rows[512][2]=rows[513]; rows[513].answer=43; "
         "recycled_rows=rows; "
         "local function fill(t) for i=1,5 do t[i]=i end end; "
         "local own={}; fill(own); assert(#own==5 and own[6]==nil); "
         "local shared={}; recycled_array=shared; fill(shared); "
         "local edits=0; local special=setmetatable({}, "
         "  {__newindex=function() edits=edits+1 end}); "
         "fill(special); assert(edits==5 and next(special)==nil); "
         "return #rows",
         0);
  require(collect(f, 2) == 8192);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(luaL_dostring(
              f->main, "local rows=recycled_rows; assert(#rows==8192); "
                       "assert(rows[512][1]==42 and rows[513].answer==43); "
                       "assert(rows[512][2]==rows[513]); "
                       "local one=table.create(1); assert(next(one)==nil); "
                       "one[1]=rows[512]; one[2]=rows[513]; "
                       "assert(one[1]==rows[512] and one[2]==rows[513]); "
                       "local a=recycled_array; assert(#a==5 and a[6]==nil); "
                       "for i=1,5 do assert(a[i]==i) end; "
                       "local seen={}; for i=1,8192 do "
                       "  assert(not seen[rows[i]]); seen[rows[i]]=true; "
                       "  if i~=512 and i~=513 then assert(next(rows[i])==nil) "
                       "  end end") == LUA_OK);
  finish(f);
}

static void nursery_edges(struct fixture *f, int generational) {
  init(f, 2);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  managed(f->main, "nursery_inspect", nursery_inspect);
  require(luaL_dostring(f->main, "nursery_external={child={42}}; "
                                 "nursery_weak=setmetatable({nursery_external},"
                                 "{__mode='v'})") == LUA_OK);
  submit(f, 0,
         "local external=nursery_external; local root={external}; "
         "root[external]=42; nursery_external=nil; external=nil; "
         "local private,edges=nursery_inspect(root); "
         "nursery_ready=true; while not nursery_release do end; "
         "assert(private and edges==1); "
         "assert(root[1].child[1]==42 and root[root[1]]==42); "
         "private,edges=nursery_inspect(root); assert(private and edges==1); "
         "root[root[1]]=nil; root[1]=nil; "
         "for i=1,5000 do local row={i,i+1}; assert(row[1]==i) end; "
         "private,edges=nursery_inspect(root); assert(private and edges==0); "
         "for i=1,100 do "
         "  local row={('record '..i):rep(12)}; "
         "  assert(nursery_inspect(row) and #row[1]>=96) "
         "end; "
         "return 42",
         0);
  nursery_wait(f->main, "nursery_ready");
  for (unsigned i = 0; i < 4; i++)
    lua_gc(f->main, LUA_GCSTEP, (size_t)128 * 1024);
  require(luaL_dostring(f->main, "assert(nursery_weak[1].child[1]==42)") ==
          LUA_OK);
  lua_pushboolean(f->main, 1);
  lua_setglobal(f->main, "nursery_release");
  require(collect(f, 0) == 42 && f->nursery_finished == 1);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(luaL_dostring(f->main, "assert(nursery_weak[1]==nil)") == LUA_OK);

  require(luaL_dostring(f->main, "nursery_shared={}; "
                                 "for i=1,192 do "
                                 "  nursery_shared[i]=('record '..i):rep(12) "
                                 "end") == LUA_OK);
  submit(f, 1,
         "local retained={}; assert(nursery_inspect(retained)); "
         "for i=1,192 do retained[i]=nursery_shared[i] end; "
         "local private,edges=nursery_inspect(retained); "
         "assert(private and edges==192); "
         "for i=1,96 do retained[i]=nil end; "
         "local own=('private'):rep(12); "
         "retained[193]=own; "
         "retained[own]=own; "
         "for i=1,3200 do local text=own..own; assert(#text==168) end; "
         "private,edges=nursery_inspect(retained); "
         "assert(private and edges==96 and retained[own]==own); "
         "return retained",
         0);
  collect_one(f, 1, LUA_OK);
  lua_gc(f->main, LUA_GCCOLLECT);
  for (unsigned i = 1; i <= 96; i++) {
    require(lua_geti(f->main, -1, i) == LUA_TNIL);
    lua_pop(f->main, 1);
  }
  for (unsigned i = 97; i <= 192; i++) {
    char prefix[16];
    int length = snprintf(prefix, sizeof(prefix), "record %u", i);
    require(length > 0 && (size_t)length < sizeof(prefix));
    require(lua_geti(f->main, -1, i) == LUA_TSTRING);
    require(lua_rawlen(f->main, -1) == (size_t)length * 12);
    const char *data = lua_tostring(f->main, -1);
    for (int j = 0; j < 12; ++j)
      require(memcmp(data + j * length, prefix, (size_t)length) == 0);
    lua_pop(f->main, 1);
  }
  require(lua_geti(f->main, -1, 193) == LUA_TSTRING);
  require(lua_rawlen(f->main, -1) == 84);
  lua_pushvalue(f->main, -1);
  require(lua_rawget(f->main, -3) == LUA_TSTRING);
  require(lua_rawequal(f->main, -2, -1));
  lua_pop(f->main, 2);
  lua_pop(f->main, 1);
  finish(f);
}

/* Sample actual charged bytes while a batch and its predecessor's
 * retained records are live. Do not rely on allocator RSS or timings. */
static int nursery_charge(lua_State *L) {
  require(L->task_owner != NULL && luaC_hastaskheap(L));
  lua_pushinteger(L, (lua_Integer)L->task_owner->heap.nursery_bytes);
  return 1;
}

static void nursery_turnover(struct fixture *f, int generational) {
  init(f, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  managed(f->main, "nursery_charge", nursery_charge);
  submit(f, 0,
         "local keep,peak={},0 "
         "for batch=1,32 do "
         "  local rows={} "
         "  for i=1,1600 do rows[i]={id=i,batch=batch} end "
         "  keep[batch]=rows[batch] "
         "  if batch>1 then keep[batch-1].next=rows[batch] end "
         "  local bytes=nursery_charge() "
         "  if bytes>peak then peak=bytes end "
         "  assert(rows[1600].batch==batch) "
         "end "
         "for i=1,31 do "
         "  assert(keep[i].id==i and keep[i].next==keep[i+1]) "
         "end "
         "return peak",
         0);
  lua_Integer peak = collect(f, 0);
  require(peak > 0 && peak < 1024 * 1024);
  finish(f);
}

static void nursery_survivors(struct fixture *f, int generational) {
  init(f, 2);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  managed(f->main, "nursery_inspect", nursery_inspect);
  require(luaL_dostring(f->main, "nursery_external={42}") == LUA_OK);
  submit(f, 0,
         "local root={nursery_external}; nursery_external=nil; "
         "for i=2,3072 do root[i]={i} end; "
         "local private,edges=nursery_inspect(root); "
         "assert(private and edges==1); "
         "local function attach(t) "
         "  local child={42}; "
         "  t[1]=nil; t[2]=child; t[3]=('keep'):rep(33); t[child]=17 "
         "end; "
         "attach(root); "
         "for i=3073,5000 do root[i]=i end; "
         "for i=1,40000 do local scratch={i,i+1} end; "
         "private,edges=nursery_inspect(root); assert(private and edges==0); "
         "assert(root[2][1]==42 and #root[3]==132 and root[5000]==5000); "
         "local latest={43}; root[4]=latest; root[5]=latest; root[latest]=23; "
         "latest=nil; "
         "for i=1,16384 do local scratch={i}; scratch[1]=scratch end; "
         "assert(root[4]==root[5] and root[4][1]==43 and root[root[4]]==23); "
         "return root",
         0);
  collect_one(f, 0, LUA_OK);
  lua_setglobal(f->main, "nursery_result");
  require(
      luaL_dostring(f->main,
                    "local t=nursery_result; local dead=t[3072]; "
                    "t[3072]=nil; nursery_finalized=0; "
                    "nursery_weak=setmetatable({dead,t[1536]},{__mode='v'}); "
                    "setmetatable(dead,{__gc=function(o) "
                    "assert(o[1]==3072); nursery_finalized=nursery_finalized+1 "
                    "end})") == LUA_OK);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(luaL_dostring(f->main,
                        "local t=nursery_result; "
                        "assert(nursery_weak[1]==nil and "
                        "nursery_weak[2]==t[1536] and nursery_finalized==1); "
                        "assert(t[1]==nil and t[2][1]==42 and "
                        "t[3]==('keep'):rep(33) and t[5000]==5000); "
                        "assert(t[t[2]]==17 and t[4]==t[5] and "
                        "t[4][1]==43 and t[t[4]]==23)") == LUA_OK);
  finish(f);
}

/* Warm the name on a temporary table. Only the second table escapes,
 * with a different value under the same key. */
static int native_repeated_key(lua_State *L) {
  char key[32];
  int id = (int)luaL_checkinteger(L, 1);
  int len = snprintf(key, sizeof(key), "native-%d", id);
  require(len > 0 && (size_t)len < sizeof(key));
  lua_createtable(L, 0, 1);
  lua_pushinteger(L, id);
  lua_setfield(L, -2, key);
  lua_createtable(L, 0, 1);
  lua_pushvalue(L, 2);
  lua_setfield(L, -2, key);
  return 1;
}

static void nursery_root_pressure(struct fixture *f, int generational) {
  lua_State *L;
  init(f, 2);
  L = f->main;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  managed(L, "nursery_inspect", nursery_inspect);
  lua_pushcfunction(L, native_repeated_key);
  lua_setglobal(L, "native_repeated_key");
  submit(
      f, 0,
      "local id=...; local records={}; "
      "for i=1,1536 do records[i]={marker=i} end; "
      "local function make_record(n) "
      "  local child={n}; "
      "  return {{[child]={['key-'..n]=n}}, ('data-'..n):rep(24), child} "
      "end; "
      "records[1]=make_record(id); "
      "for i=1,38000 do local garbage={i,i+1} end; "
      "local private,edges=nursery_inspect(records); "
      "assert(private and edges>=2); "
      "for i=1,4096 do local garbage={['short-'..i]=i} end; "
      "private,edges=nursery_inspect(records); assert(private and edges<64); "
      "assert(records[1536].marker==1536); "
      "local row=records[1]; "
      "assert(row[1][row[3]]['key-'..id]==id and row[3][1]==id); "
      "assert(row[2]==('data-'..id):rep(24)); "
      /* Mix interned keys with array growth, tombstones and keys that
       * must stay in the hash. Only the result keeps the new graph live. */
      "local map,names={},{}; row[4]=map; "
      "map[false]=row; map[1.5]=map; map[row]=('long'):rep(32); "
      "for i=1,2048 do names[i]=next({['slot-'..i]=true}) end; "
      "for i=1,2048 do "
      "  map[names[i]]={value=i}; map[i]=i; "
      "  if i%7==0 then map[names[i]]=nil end "
      "end; "
      "for i=7,2048,7 do map[names[i]]=names[i-1] end; "
      "row[5]={}; for i=1,256 do "
      "  row[5][i]=native_repeated_key(i, i%2==0 and {i} or -i) end; "
      "names=nil; for i=1,8192 do local garbage={i,i+1} end; "
      "assert(nursery_inspect(map)); return row",
      42);
  collect_one(f, 0, LUA_OK);
  lua_setglobal(L, "nursery_result");
  lua_gc(L, LUA_GCCOLLECT);
  require(luaL_dostring(L, "local r=nursery_result; "
                           "assert(r[1][r[3]]['key-42']==42 and r[3][1]==42); "
                           "assert(r[2]==('data-42'):rep(24)); "
                           "for i=1,256 do "
                           "  local v=r[5][i]['native-'..i]; "
                           "  if i%2==0 then assert(v[1]==i) "
                           "  else assert(v==-i) end "
                           "end; "
                           "local t=r[4]; assert(t[false]==r and t[1.5]==t); "
                           "assert(t[r]==('long'):rep(32)); "
                           "for i=1,2048 do local v=t['slot-'..i]; "
                           "  assert(t[i]==i); "
                           "  if i%7==0 then assert(v=='slot-'..(i-1)) "
                           "  else assert(v.value==i) end "
                           "end") == LUA_OK);
  finish(f);
}

static void nursery_retained_roots(struct fixture *f, int generational) {
  lua_State *L;
  init(f, 2);
  L = f->main;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  managed(L, "nursery_inspect", nursery_inspect);
  require(luaL_dostring(L, "nursery_labels={}; for i=1,24000 do "
                           "nursery_labels[i]=('label-%05d'):format(i) end") ==
          LUA_OK);
  submit(f, 0,
         "local labels=nursery_labels; nursery_labels=nil; "
         "local rows={}; for i=1,24000 do "
         "  rows[i]={sequence=i,label=labels[i]} end; labels=nil; "
         "nursery_ready=true; while not nursery_release do end; "
         "local private,edges=nursery_inspect(rows); "
         "assert(private and edges>=24000); "
         "for i=1,24000 do local row=rows[i]; "
         "  assert(row.sequence==i and row.label==('label-%05d'):format(i)) "
         "end; "
         "nursery_export=rows; nursery_export=nil; rows=nil; "
         "for i=1,20 do "
         "  for j=1,1024 do end; "
         /* Intern through table insertion before counting outgoing edges. */
         "  local text=('next-%d'):format(10000+i); "
         "  local label=next({[text]=true}); assert(label==text); "
         "  local suffix=next({[label..'x']=true}); local row={label,suffix}; "
         "  private,edges=nursery_inspect(row); assert(private and edges==2); "
         "  nursery_export=row; nursery_export=nil; "
         "  assert(row[1]==label and row[2]==label..'x') "
         "end; return 42",
         0);
  nursery_wait(L, "nursery_ready");
  for (unsigned i = 0; i < 4; i++)
    lua_gc(L, LUA_GCSTEP, (size_t)256 * 1024);
  lua_pushboolean(L, 1);
  lua_setglobal(L, "nursery_release");
  require(collect(f, 0) == 42);
  finish(f);
}

static void nursery_parked_roots(struct fixture *f, int generational) {
  lua_State *L;
  uint64_t epoch;
  init(f, 2);
  L = f->main;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  managed(L, "nursery_inspect", nursery_inspect);
  managed(L, "resize_retained_rows", resize_retained_rows);
  lua_pushcfunction(L, blocked_leaf);
  lua_setglobal(L, "nursery_block");
  require(luaL_dostring(L, "nursery_labels={}; "
                           "nursery_weak=setmetatable({},{__mode='v'}); "
                           "for i=1,4098 do local value={i}; "
                           "nursery_weak[i]=value; nursery_labels[i]=value "
                           "end") == LUA_OK);
  submit(f, 0,
         "local labels=nursery_labels; nursery_labels=nil; "
         "local rows={}; for i=1,4096 do "
         "  rows[i]={id=i,label=labels[i]} end; "
         "rows.extra=labels[4098]; rows[4097]=labels[4097]; labels=nil; "
         "resize_retained_rows(rows); "
         "local sum=0; for i=1,4096 do sum=sum+rows[i].id end; "
         "assert(sum==4096*4097//2); nursery_block(); "
         "assert(rows.extra[1]==4098 and rows[4097][1]==4097); "
         "local private,edges=nursery_inspect(rows); "
         "assert(private and edges>=4098); "
         "for i=1,4096 do assert(rows[i].label[1]==i) end; return 42",
         0);
  wait_native(f, 1);
  epoch = luaC_traceepoch(G(L));
  /* Charge explicit work so the idle-heap shortcut cannot skip the cycle. */
  for (unsigned i = 0; i < 512 && luaC_traceepoch(G(L)) == epoch; i++)
    require(lua_gc(L, LUA_GCSTEP, (size_t)64 * 1024 * 1024) >= 0);
  require(luaC_traceepoch(G(L)) != epoch);
  /* Counting joins the trace without sealing the parked task heap. */
  require(lua_gc(L, LUA_GCCOUNT) >= 0);
  require(!luaC_tracing(L));
  require(
      luaL_dostring(L, "for i=1,4098 do assert(nursery_weak[i][1]==i) end") ==
      LUA_OK);
  release_native(f);
  require(collect(f, 0) == 42);
  lua_gc(L, LUA_GCCOLLECT);
  require(luaL_dostring(L, "assert(next(nursery_weak)==nil)") == LUA_OK);
  finish(f);
}

static void nursery_shared_store(struct fixture *f, int generational) {
  lua_State *L;
  init(f, 2);
  L = f->main;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  managed(L, "nursery_inspect", nursery_inspect);
  require(luaL_dostring(L, "sink={}; redirects={}; "
                           "proxy=setmetatable({}, {__newindex=redirects})") ==
          LUA_OK);
  submit(f, 0,
         "local receiver, target = sink, proxy; "
         "local keep = {answer=42}; assert(nursery_inspect(keep)); "
         "for i=1,8 do "
         "  receiver.named={number=i}; "
         "  receiver[1]={i}; "
         "  receiver[i+1]={number=i, spare=false}; "
         "  keep.child={number=i}; assert(nursery_inspect(keep.child)); "
         "end; "
         "local answer=keep.answer; target.changed={answer=answer}; "
         "assert(target.changed==nil and nursery_inspect(keep)); "
         "return keep.child.number",
         0);
  require(collect(f, 0) == 8);
  lua_gc(L, LUA_GCCOLLECT);
  require(luaL_dostring(L,
                        "assert(sink.named.number==8 and sink[1][1]==8); "
                        "for i=1,8 do "
                        "  assert(sink[i+1].number==i and "
                        "         sink[i+1].spare==false) "
                        "end; assert(redirects.changed.answer==42)") == LUA_OK);
  finish(f);
}

/* A published graph can still be aliased by the writer. Its successor
 * should start private even when construction resumes immediately. */
static void nursery_republish(struct fixture *f, int generational) {
  lua_State *L;
  init(f, 1);
  L = f->main;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  managed(L, "nursery_inspect", nursery_inspect);
  require(luaL_dostring(L, "published={}") == LUA_OK);
  submit(f, 0,
         "local sink, rows = published, {}; "
         "for batch=1,4 do "
         "  for i=1,2400 do rows[i]={id=i, batch=batch} end "
         "  local alias=rows[1]; sink[batch]=rows; rows={}; "
         "  assert(nursery_inspect(rows)); "
         "  alias.id=-batch; assert(sink[batch][1]==alias) "
         "end; rows[1]=42; sink.tail=rows; return #sink",
         0);
  require(collect(f, 0) == 4);
  /* The last task page has a live prefix. Fill its unused slots from the
   * host, then collect with both the original and new rows still rooted. */
  lua_gc(L, LUA_GCSTOP);
  require(luaL_dostring(L, "local fresh={}; for i=1,4096 do "
                           "local t={}; t[1]=-i; fresh[i]=t end; "
                           "return published.tail, fresh") == LUA_OK);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_istable(L, -2) && lua_istable(L, -1));
  const LuaAllocBlock *tail = lua_topointer(L, -2);
  LuaAllocPage *page = luaMP_page(tail - 1);
  require(page != NULL && !luaMP_taskprivate(page));
  require(lua_rawgeti(L, -2, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
  int reused = 0;
  for (int i = 1; i <= 4096; ++i) {
    require(lua_rawgeti(L, -1, i) == LUA_TTABLE);
    const LuaAllocBlock *row = lua_topointer(L, -1);
    if (luaMP_page(row - 1) == page)
      reused = 1;
    require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == -i);
    lua_pop(L, 2);
  }
  require(reused);
  lua_pop(L, 2);
  require(luaL_dostring(
              L,
              "for i=1,4 do local rows=published[i]; "
              "for j=1,2400 do local row=rows[j]; "
              "assert(row.id==(j==1 and -i or j) and row.batch==i) end end") ==
          LUA_OK);
  finish(f);
}

static void nursery_layout_roots(struct fixture *f, int generational) {
  lua_State *L;
  init(f, 2);
  L = f->main;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  managed(L, "nursery_layout_count", nursery_layout_count);
  managed(L, "nursery_marking", nursery_marking);
  require(luaL_dostring(
              L, "layout_keep=assert(load('return {answer=42,spare=17}')); "
                 "layout_makers={}; for i=1,64 do "
                 "  layout_makers[i]=assert(load('return {field' "
                 "    ..i..'=1,spare=17}')) end") == LUA_OK);
  submit(f, 0,
         "local record=layout_keep(); layout_keep=nil; "
         "assert(nursery_layout_count(record)==1); "
         "local rows={}; for i=1,24000 do rows[i]={i} end; "
         "for i=1,64 do layout_makers[i](); "
         "  for j=1,1024 do end; while nursery_marking() do end "
         "end; layout_makers=nil; "
         "local count=nursery_layout_count(record); "
         "assert(count>=1 and count<32 and record.answer==42); "
         "assert(rows[24000][1]==24000); layout_ready=true; "
         "while not layout_release do end; "
         "assert(record.answer==42 and record.spare==17); "
         "record.answer={51}; return record",
         0);
  nursery_wait(L, "layout_ready");
  for (unsigned i = 0; i < 4; i++)
    lua_gc(L, LUA_GCSTEP, (size_t)256 * 1024);
  lua_pushboolean(L, 1);
  lua_setglobal(L, "layout_release");
  collect_one(f, 0, LUA_OK);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_getfield(L, -1, "answer") == LUA_TTABLE);
  require(lua_geti(L, -1, 1) == LUA_TNUMBER && lua_tointeger(L, -1) == 51);
  finish(f);
}

static void nursery_mark(struct fixture *f, int generational, int publish) {
  init(f, 2);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  managed(f->main, "nursery_inspect", nursery_inspect);
  managed(f->main, "nursery_marking", nursery_marking);
  managed(f->main, "nursery_resize", nursery_resize);
  require(luaL_dostring(f->main, "nursery_external={answer=42}") == LUA_OK);
  submit(f, 0,
         "local publish=...; local graph={}; local last; "
         "local rows={}; for i=1,4096 do rows[i]={} end; "
         "for i=1,131072 do graph[i]={i}; "
         "  if i%64==0 and nursery_marking() then last=i; break end end; "
         "assert(last and nursery_inspect(graph)); "
         "local stackonly={89}; "
         "graph[1][2]={57}; graph[1][3]=nursery_external; "
         "rows[2070].child={59}; rows[2144]=nil; "
         "nursery_external=nil; graph[2]=nil; nursery_resize(graph); "
         "assert(nursery_marking()); "
         "if publish==1 then collectgarbage('collect'); "
         "  assert(not nursery_marking() and not nursery_inspect(graph)); "
         "else for j=1,128 do "
         "    if not nursery_marking() then break end; "
         "    local n=0; for i=1,1024 do n=n+i end; "
         "  end; assert(not nursery_marking() and nursery_inspect(graph)); "
         "end; "
         "for i=1,12000 do local row={i,i+1}; assert(row[2]==i+1) end; "
         "assert(graph[2]==nil and graph[last][1]==last); "
         "assert(graph[1][3].answer==42 and stackonly[1]==89); "
         "assert(rows[2070].child[1]==59 and rows[2144]==nil); "
         "assert(#rows[4096]==0 and rows[4095]~=rows[4096]); "
         "return graph[1][2][1]",
         publish);
  require(collect(f, 0) == 57);
  finish(f);
}

static void nursery_full(struct fixture *f, int generational) {
  lua_State *L;
  init(f, 3);
  L = f->main;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  managed(L, "nursery_inspect", nursery_inspect);
  require(luaL_dostring(L, "ready, done = {}, {}") == LUA_OK);
  submit(f, 0,
         "local graph={}; graph.self=graph; "
         "for i=1,65536 do graph[i]={key=i} end; "
         "graph.label=('local root'):rep(16); "
         "assert(nursery_inspect(graph)); ready[0]=true; "
         "while not (done[1] and done[2]) do end; "
         "assert(not nursery_inspect(graph)); "
         "assert(graph.self==graph and graph.label==('local root'):rep(16)); "
         "assert(graph[1].key==1 and graph[32768].key==32768); "
         "return graph[65536].key",
         0);
  for (unsigned id = 1; id <= 2; id++)
    submit(f, id,
           "local id=...; local graph={answer=42}; "
           "assert(nursery_inspect(graph)); ready[id]=true; "
           "while not start_full do end; collectgarbage('collect'); "
           "assert(not nursery_inspect(graph)); done[id]=true; "
           "return graph.answer",
           (int)id);
  require(luaL_dostring(L, "while not (ready[0] and ready[1] and ready[2]) "
                           "do end; start_full=true") == LUA_OK);
  require(collect(f, 0) == 65536);
  require(collect(f, 1) == 42);
  require(collect(f, 2) == 42);
  finish(f);
}

static int full_stage(lua_State *L) {
  struct fixture *f = fixture;
  unsigned next = (unsigned)lua_tointeger(L, 1);
  unsigned stage;
  require(pthread_mutex_lock(&f->mutex) == 0);
  if (next != 0) {
    require(next == f->full_stage + 1);
    f->full_stage = next;
    require(pthread_cond_broadcast(&f->changed) == 0);
  }
  stage = f->full_stage;
  require(pthread_mutex_unlock(&f->mutex) == 0);
  lua_pushinteger(L, stage);
  return 1;
}

static void *collect_full(void *arg) {
  require(lua_gc(arg, LUA_GCCOLLECT) == 0);
  return NULL;
}

static void *collect_during_admission(void *arg) {
  pause_seal = arg;
  return collect_full(fixture->main);
}

static void retract_during_collection(struct fixture *f, int generational) {
  pthread_t collector;
  LuaScheduledTask *task = &f->tasks[0];
  init(f, 2);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  lua_State *child = lua_newthread(f->main);
  require(luaL_loadstring(child, "return 42") == LUA_OK);
  require(luaTK_admit(child, 0, &task->root, &task->fiber.execution) == LUA_OK);
  require(pthread_create(&collector, NULL, collect_during_admission, child) ==
          0);
  meet_peer();
  luaTK_unadmit(&task->root);
  meet_peer();
  require(pthread_join(collector, NULL) == 0);
  require(luaSC_submit(&f->scheduler, &f->tasks[1], child, 0) == 0);
  require(collect(f, 1) == 42);
  finish(f);
}

static void nursery_full_cutoff(struct fixture *f, int generational) {
  pthread_t first, second;
  lua_State *L;
  init(f, 1);
  L = f->main;
  lua_gc(L, generational ? LUA_GCGEN : LUA_GCINC);
  f->metadata_peer = lua_newthread(L);
  managed(L, "nursery_inspect", nursery_inspect);
  managed(L, "full_stage", full_stage);
  f->hold_full = 1;
  submit(
      f, 0,
      "local old={answer=40}; assert(nursery_inspect(old)); full_stage(1); "
      "while full_stage()<2 do end; assert(not nursery_inspect(old)); "
      "for i=1,4096 do end; "
      "local young={answer=2}; assert(nursery_inspect(young)); full_stage(3); "
      "while full_stage()<5 do end; assert(not nursery_inspect(young)); "
      "return old.answer+young.answer",
      0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (f->full_stage < FULL_OLD_READY)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_create(&first, NULL, collect_full, L) == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (f->full_stage < FULL_NEW_READY)
    require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_create(&second, NULL, collect_full, f->metadata_peer) == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  while (!f->metadata_queued)
    luaQ_wait(L, &f->mutex, &f->changed, &f->waiters);
  f->full_stage = FULL_RESUME;
  require(pthread_cond_broadcast(&f->changed) == 0);
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(pthread_join(first, NULL) == 0);
  require(pthread_join(second, NULL) == 0);
  require(pthread_mutex_lock(&f->mutex) == 0);
  f->full_stage = FULL_COMPLETE;
  require(pthread_mutex_unlock(&f->mutex) == 0);
  require(collect(f, 0) == 42);
  lua_pop(L, 1);
  finish(f);
}

static void nursery(struct fixture *f, int generational) {
  init(f, 2);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  lua_pushcfunction(f->main, nursery_native);
  lua_setglobal(f->main, "nursery_native");
  submit(f, 0,
         "local n=...; local name='nursery field '..n; "
         "local root={[name]=42}; root.self=root; name=nil; "
         "local function read(k) return root.self[k] end; "
         "rawset(root,'values',{42}); "
         "for _,v in ipairs(rawget(root,'values')) do assert(v==42) end; "
         "for i=1,50000 do local row={i,i+1,kind='row'}; "
         "if i%4096==0 then "
         "  local wide={}; for j=1,512 do wide[j]=j end; "
         "  assert(wide[512]==512); collectgarbage('step',0) "
         "end; "
         "assert(row[2]==i+1) end; "
         "nursery_ready=true; while not nursery_release do end; "
         "local result=read('nursery field '..n); root=nil; "
         "assert(nursery_native({answer=result})==42); "
         "for i=1,5000 do local row={i,i+1}; assert(row[2]==i+1) end; "
         "return result",
         17);
  nursery_wait(f->main, "nursery_ready");
  for (unsigned i = 0; i < 4; i++)
    lua_gc(f->main, LUA_GCSTEP, (size_t)0);
  lua_pushboolean(f->main, 1);
  lua_setglobal(f->main, "nursery_release");
  require(collect(f, 0) == 42 && f->nursery_finished == 1);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(luaL_dostring(f->main, "assert(nursery_native_root.answer == 42)") ==
          LUA_OK);

  submit(f, 1,
         "local result={}; result.self=result; "
         "result.child={answer=42}; return result",
         0);
  collect_one(f, 1, LUA_OK);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(lua_getfield(f->main, -1, "self") == LUA_TTABLE);
  require(lua_rawequal(f->main, -1, -2));
  require(lua_getfield(f->main, -1, "child") == LUA_TTABLE);
  require(lua_getfield(f->main, -1, "answer") == LUA_TNUMBER);
  require(lua_tointeger(f->main, -1) == 42);
  lua_pop(f->main, 4);

  submit(f, 2,
         "local root={child={answer=42}}; rawset(_G,'nursery_export',root); "
         "nursery_second_ready=true; while not nursery_second_release do end; "
         "return root.child.answer",
         0);
  nursery_wait(f->main, "nursery_second_ready");
  lua_gc(f->main, LUA_GCCOLLECT);
  require(lua_getglobal(f->main, "nursery_export") == LUA_TTABLE);
  require(lua_getfield(f->main, -1, "child") == LUA_TTABLE);
  require(lua_getfield(f->main, -1, "answer") == LUA_TNUMBER);
  require(lua_tointeger(f->main, -1) == 42);
  lua_pop(f->main, 3);
  lua_pushboolean(f->main, 1);
  lua_setglobal(f->main, "nursery_second_release");
  require(collect(f, 2) == 42);

  submit(f, 3,
         "local root={answer=42}; "
         "nursery_third_ready=true; while not nursery_third_release do end; "
         "return root.answer",
         0);
  nursery_wait(f->main, "nursery_third_ready");
  lua_gc(f->main, LUA_GCCOLLECT);
  lua_pushboolean(f->main, 1);
  lua_setglobal(f->main, "nursery_third_release");
  require(collect(f, 3) == 42);

  submit(f, 4,
         "local root={answer=42}; local ok,value=pcall(nursery_native,root); "
         "assert(ok); return value",
         0);
  require(collect(f, 4) == 42);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(lua_getglobal(f->main, "nursery_native_root") == LUA_TTABLE);
  require(lua_getfield(f->main, -1, "answer") == LUA_TNUMBER);
  require(lua_tointeger(f->main, -1) == 42);
  lua_pop(f->main, 2);

  submit(f, 5,
         "local root={child={answer=42}}; "
         "nursery_reader=function() return root.child.answer end; "
         "nursery_capture_ready=true; "
         "while not nursery_capture_release do end; "
         "return root.child.answer",
         0);
  nursery_wait(f->main, "nursery_capture_ready");
  lua_gc(f->main, LUA_GCCOLLECT);
  require(lua_getglobal(f->main, "nursery_reader") == LUA_TFUNCTION);
  require(lua_pcall(f->main, 0, 1, 0) == LUA_OK);
  require(lua_tointeger(f->main, -1) == 42);
  lua_pop(f->main, 1);
  lua_pushboolean(f->main, 1);
  lua_setglobal(f->main, "nursery_capture_release");
  require(collect(f, 5) == 42);

  submit(f, 6,
         "local root={child={answer=42}}; "
         "return function() return root.child.answer end",
         0);
  collect_one(f, 6, LUA_OK);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(lua_pcall(f->main, 0, 1, 0) == LUA_OK);
  require(lua_tointeger(f->main, -1) == 42);
  lua_pop(f->main, 1);
  finish(f);
}

static l_mem nursery_bytes(lua_State *L) {
  l_mem bytes;
  lua_lock(L);
  luaW_stop(L);
  bytes = gettotalbytes(G(L)) - getgcbytes(G(L)) -
          __atomic_load_n(&G(L)->GCretired, __ATOMIC_RELAXED);
  luaW_start(L);
  lua_unlock(L);
  return bytes;
}

static void nursery_pacing(struct fixture *f) {
  lua_State *L;
  init(f, 1);
  L = f->main;
  lua_gc(L, LUA_GCINC);
  require(luaL_dostring(L, "nursery_pending={}; "
                           "nursery_weak=setmetatable({nursery_pending}, "
                           "{__mode='v'})") == LUA_OK);
  lua_gc(L, LUA_GCCOLLECT);
  lua_lock(L);
  luaE_setdebt(G(L), 768 * 1024);
  __atomic_store_n(&G(L)->pacer.hard, getgcbytes(G(L)) + 1536 * 1024,
                   __ATOMIC_RELAXED);
  lua_unlock(L);
  lua_pushnil(L);
  lua_setglobal(L, "nursery_pending");

  submit(f, 0,
         "local row={}; for i=1,32768 do row[i]=i end; "
         "nursery_ready=true; while not nursery_release do end; "
         "for i=1,250000 do local scratch={i,i+1,kind='row'} end; "
         "if nursery_weak[1] ~= nil then return -1 end; "
         "return row[32768]",
         0);
  nursery_wait(L, "nursery_ready");
  require(nursery_bytes(L) >= 256 * 1024);
  require(lua_getglobal(L, "nursery_weak") == LUA_TTABLE);
  require(lua_rawgeti(L, -1, 1) == LUA_TTABLE);
  lua_pop(L, 2);
  lua_pushboolean(L, 1);
  lua_setglobal(L, "nursery_release");
  require(collect(f, 0) == 32768);
  require(nursery_bytes(L) == 0 && f->nursery_finished == 1);
  finish(f);
}

int main(int argc, char **argv) {
  struct fixture *f = test_aligned_calloc(_Alignof(struct fixture), sizeof(*f));
  require(f != NULL && argc == 2);
  if (strcmp(argv[1], "fairness") == 0)
    fairness(f, 1, 0);
  else if (strcmp(argv[1], "parallel") == 0)
    fairness(f, 2, 1);
  else if (strcmp(argv[1], "retained_fairness") == 0)
    retained_fairness(f);
  else if (strcmp(argv[1], "no_requests") == 0)
    no_requests(f);
  else if (strcmp(argv[1], "metadata_progress") == 0)
    metadata_progress(f, 1000000);
  else if (strcmp(argv[1], "timed_metadata_progress") == 0)
    metadata_progress(f, 0);
  else if (strcmp(argv[1], "timed_slice") == 0)
    timed_slice(f, 0, NORMAL);
  else if (strcmp(argv[1], "timed_native_slice") == 0)
    timed_slice(f, 0, NATIVE);
  else if (strcmp(argv[1], "timed_native_overlap") == 0)
    timed_slice(f, 0, NATIVE_OVERLAP);
  else if (strcmp(argv[1], "timed_large_peer") == 0)
    timed_slice(f, 0, LARGE_PEER);
  else if (strcmp(argv[1], "timed_continuation_slice") == 0)
    timed_slice(f, 1, NORMAL);
  else if (strcmp(argv[1], "timed_retained_slice") == 0)
    timed_slice(f, 1, RETAINED);
  else if (strcmp(argv[1], "timed_retained_start") == 0)
    timed_slice(f, 0, RETAINED);
  else if (strcmp(argv[1], "early_incremental") == 0)
    wake_before_publication(f, 0);
  else if (strcmp(argv[1], "early_generational") == 0)
    wake_before_publication(f, 1);
  else if (strcmp(argv[1], "wake_waiters") == 0)
    wake_waiters(f);
  else if (strcmp(argv[1], "detached_early_wake") == 0)
    detached_wake(f, 1);
  else if (strcmp(argv[1], "detached_saved_wake") == 0)
    detached_wake(f, 0);
  else if (strcmp(argv[1], "broadcast_fairness") == 0)
    broadcast_fairness(f);
  else if (strcmp(argv[1], "stopped_dispatch") == 0)
    stopped_dispatch(f);
  else if (strcmp(argv[1], "trace_pause_retains_collector") == 0)
    trace_pause(f, 0);
  else if (strcmp(argv[1], "trace_pause_retains_mutators") == 0)
    trace_pause(f, 1);
  else if (strcmp(argv[1], "native") == 0)
    native_progress(f, 0, 0);
  else if (strcmp(argv[1], "native_reentry") == 0)
    native_reentry(f);
  else if (strcmp(argv[1], "native_callback_incremental") == 0)
    native_callback(f, 0);
  else if (strcmp(argv[1], "native_callback_generational") == 0)
    native_callback(f, 1);
  else if (strcmp(argv[1], "native_coroutine_progress") == 0)
    native_progress(f, 0, 1);
  else if (strcmp(argv[1], "shutdown") == 0)
    native_progress(f, 1, 0);
  else if (strcmp(argv[1], "parallel_native_compensation") == 0)
    parallel_native_compensation(f);
  else if (strcmp(argv[1], "hash_placement") == 0)
    hash_placement(f, 0);
  else if (strcmp(argv[1], "hash_placement_native") == 0)
    hash_placement(f, 1);
  else if (strcmp(argv[1], "hash_placement_expiry") == 0)
    hash_placement(f, 2);
  else if (strcmp(argv[1], "native_overlapping_stops") == 0)
    native_overlapping_stops(f);
  else if (strcmp(argv[1], "native_return_compensation") == 0)
    native_return_compensation(f, 0);
  else if (strcmp(argv[1], "native_return_handoff") == 0)
    native_return_compensation(f, 1);
  else if (strcmp(argv[1], "timed_return_burst") == 0)
    return_burst(f, 1);
  else if (strcmp(argv[1], "fixed_return_burst") == 0)
    return_burst(f, 0);
  else if (strcmp(argv[1], "timed_queued_return") == 0)
    queued_native_return(f, 1);
  else if (strcmp(argv[1], "fixed_queued_return") == 0)
    queued_native_return(f, 0);
  else if (strcmp(argv[1], "native_leaf_return") == 0)
    native_leaf_return(f);
  else if (strcmp(argv[1], "native_argument_observation") == 0)
    native_argument_observation(f, 0);
  else if (strcmp(argv[1], "native_argument_types") == 0)
    native_argument_observation(f, 1);
  else if (strcmp(argv[1], "native_argument_addresses") == 0)
    native_argument_addresses(f);
  else if (strcmp(argv[1], "native_index_dispatch") == 0)
    native_index_dispatch(f);
  else if (strcmp(argv[1], "lua_hook_without_native_slot") == 0 ||
           strcmp(argv[1], "lua_hook_without_encoded_slot") == 0)
    lua_hook_without_native_slot(
        f, strcmp(argv[1], "lua_hook_without_encoded_slot") == 0);
  else if (strcmp(argv[1], "native_recall_during_stack_borrow") == 0)
    native_recall_during_stack_borrow(f, 1, 0);
  else if (strcmp(argv[1], "native_recall_without_stack_offer") == 0)
    native_recall_during_stack_borrow(f, 0, 0);
  else if (strcmp(argv[1], "native_recall_with_retirement") == 0)
    native_recall_during_stack_borrow(f, 1, 1);
  else if (strcmp(argv[1], "native_metadata_without_slot") == 0)
    native_metadata_without_slot(f);
  else if (strcmp(argv[1], "native_registry_without_slot") == 0)
    native_registry_without_slot(f);
  else if (strcmp(argv[1], "native_stack_without_slot") == 0)
    native_operation_without_slot(
        f, inspect_native_stack,
        "local noop = function() end; local co = coroutine.create(noop); "
        "native_table_operation(); "
        "return native_table_operation(nil, true, 2, 'key', {}, noop, co, "
        "io.stdout, 9)",
        0);
  else if (strcmp(argv[1], "native_array_without_slot") == 0)
    native_operation_without_slot(
        f, edit_native_array, "return native_table_operation({0}, {51})", 0);
  else if (strcmp(argv[1], "native_allocation_without_slot") == 0)
    native_operation_without_slot(
        f, create_native_array,
        "local row = native_table_operation({51, 1, 2, 3, 4, 5})[1]; "
        "assert(#row == 1 and row[2] == nil); return row[1][1]", 1);
  else if (strcmp(argv[1], "native_userdata_without_slot") == 0) {
    native_operation_without_slot(f, allocate_userdata_without_managed_slot,
                                  "return native_table_operation()", 1);
    require(__atomic_load_n(&task_userdata_finalized, __ATOMIC_RELAXED) == 2);
  } else if (strcmp(argv[1], "native_userdata_finalizer_warm") == 0)
    warm_userdata_finalizer(f);
  else if (strcmp(argv[1], "native_userdata_finalizer_batch_incremental") ==
               0 ||
           strcmp(argv[1], "native_userdata_finalizer_batch_generational") == 0)
    finalizer_batch(f, strstr(argv[1], "generational") != NULL);
  else if (strcmp(argv[1], "native_userdata_finalizer_added") == 0 ||
           strcmp(argv[1], "native_userdata_finalizer_removed") == 0)
    edit_userdata_finalizer(
        f, strcmp(argv[1], "native_userdata_finalizer_added") == 0);
  else if (strcmp(argv[1], "native_cached_fields") == 0)
    cached_fields(f);
  else if (strcmp(argv[1], "native_named_fields_without_slot") == 0)
    native_operation_without_slot(
        f, edit_native_fields,
        "local row = native_table_operation({51}); "
        "assert(rawequal(row.first, row.second)); "
        "assert(rawequal(row.first, row[-7]) and row[0] == nil); "
        "return row.first[1]",
        1);
  else if (strcmp(argv[1], "native_hash_constructor_without_slot") == 0)
    native_operation_without_slot(
        f, construct_native_hash,
        "local row = native_table_operation({51}); "
        "assert(row.text == 'b' .. ('a'):rep(510)); "
        "assert(row.original == ('a'):rep(511) and row.enabled); "
        "for i = 1, 32 do row[i] = i end; "
        "assert(row[32] == 32 and row.nested[1] == row.count); "
        "return row.count",
        1);
  else if (strcmp(argv[1], "native_pointer_lookup_without_slot") == 0)
    native_operation_without_slot(f, read_native_pointer_keys,
                                  "return native_table_operation({51})[1]", 0);
  else if (strcmp(argv[1], "native_sequence_without_slot") == 0)
    native_operation_without_slot(
        f, sequence_without_slot,
        "local step=native_table_operation; step(); local row={[0]=51}; "
        "local v=step(row); v=step(v); v=step(v); v=step(v); return v-3",
        0);
  else if (strcmp(argv[1], "native_identity_without_slot") == 0)
    native_operation_without_slot(
        f, identity_without_slot,
        "local t={}; local function id(x) return x end; "
        "return native_table_operation(id,t)==t and 51 or 0",
        0);
  else if (strcmp(argv[1], "native_integer_loop_without_slot") == 0)
    native_operation_without_slot(
        f, integer_loop_without_slot,
        "local call=native_table_operation; local sum=0; "
        "for i=math.maxinteger-199,math.maxinteger do sum=sum+call(i) end; "
        "return sum+19951",
        0);
  else if (strcmp(argv[1], "native_compiled_callback_without_slot") == 0)
    native_operation_without_slot(f, call_without_managed_slot,
                                  "local value=0; local function add(delta) "
                                  "value=value+delta; return value end; "
                                  "local result=native_table_operation(add); "
                                  "return result",
                                  0);
  else if (strcmp(argv[1], "callback_owner_incremental") == 0)
    callback_owner(f, 0);
  else if (strcmp(argv[1], "callback_owner_generational") == 0)
    callback_owner(f, 1);
  else if (strcmp(argv[1], "finalizer_rebinding_incremental") == 0)
    finalizer_rebinding(f, 0);
  else if (strcmp(argv[1], "finalizer_rebinding_generational") == 0)
    finalizer_rebinding(f, 1);
  else if (strcmp(argv[1], "native_protected_capture_without_slot") == 0)
    native_operation_without_slot(
        f, protected_capture_without_slot,
        "local calls,total,marker=0,0,{}; "
        "local bad=setmetatable({}, {__len=function() error(marker,0) end}); "
        "local function consume(s) calls=calls+1; total=total+#s; "
        "return total end; native_table_operation(consume,bad,marker); "
        "assert(calls==132 and total==131); return 51",
        0);
  else if (strcmp(argv[1], "native_protected_branch_without_slot") == 0)
    native_operation_without_slot(
        f, protected_branch_without_managed_slot,
        "local function add(value) if value%8==0 then error(value,0) end; "
        "return value+1 end; local result=native_table_operation(add); "
        "return result",
        0);
  else if (strcmp(argv[1], "native_protected_trampoline_without_slot") == 0)
    native_operation_without_slot(
        f, protected_trampoline_without_managed_slot,
        "local function add(value) return value+1 end; "
        "local marker, closed={},false; "
        "local function fail() "
        "  local guard <close> = setmetatable({}, {__close=function(_, why) "
        "    assert(why==marker); closed=true end}); error(marker,0) "
        "end; "
        "local result=native_table_operation(add,fail,marker); "
        "assert(closed); return result",
        0);
  else if (strcmp(argv[1], "native_compiled_table_callback_without_slot") == 0)
    native_operation_without_slot(
        f, call_without_managed_slot,
        "local value=0; local expected,actual=42,42; "
        "local function add(delta) assert(actual==expected); "
        "value=value+1; return value+delta-1 end; published_callback=add; "
        "local scale={factor=4}; "
        "local function read(t) return t.x*scale.factor-t.y end; "
        "local result=native_table_operation(add,read,{x=13,y=1}); return "
        "result",
        0);
  else if (strcmp(argv[1], "native_loop_fields_without_slot") == 0 ||
           strcmp(argv[1], "native_loop_fields_gc") == 0)
    native_operation_without_slot(
        f, field_without_managed_slot,
        "local row=native_table_operation(); local sum=0; "
        "for i=1,200 do sum=sum+row.amount end; return sum-149",
        strcmp(argv[1], "native_loop_fields_gc") == 0);
  else if (strcmp(argv[1], "native_loop_unary_without_slot") == 0)
    native_operation_without_slot(
        f, unary_loop_without_slot,
        "local function run(call,n) local last; "
        "for i=1,n do last=call(i) end; return last end; "
        "local function add(i) return i+1 end; "
        "assert(run(add,200)==201); "
        "assert(run(native_table_operation,99)==nil); "
        "assert(run(native_table_operation,200)==200); "
        "return run(add,50)",
        1);
  else if (strcmp(argv[1], "native_loop_rebind") == 0)
    native_loop_rebind(f);
  else if (strcmp(argv[1], "native_loop_result_without_slot") == 0 ||
           strcmp(argv[1], "native_loop_result_gc") == 0 ||
           strcmp(argv[1], "native_loop_result_counted") == 0) {
    int counted = strcmp(argv[1], "native_loop_result_counted") == 0;
    native_operation_without_slot(
        f, counted ? counted_loop_without_slot : call_loop_without_managed_slot,
        "local function run(call) local last; "
        "for i=1,200 do last=call(i,true) end; return last end; "
        "assert(run(function(i) return i+1 end) == 201); "
        "return run(native_table_operation) == 200 and 51 or 0",
        strcmp(argv[1], "native_loop_result_gc") == 0);
    if (counted)
      require(loop_events > 0);
  } else if (strcmp(argv[1], "native_loop_calls_without_slot") == 0 ||
             strcmp(argv[1], "native_loop_calls_gc") == 0) {
    int gc = strcmp(argv[1], "native_loop_calls_gc") == 0;
    const char *source =
        gc ? "local call = native_table_operation; local sum=0; "
             "for i=1,200 do sum=sum+assert(call(i,true)) end; "
             "return sum == 20100 and 51 or 0"
           : "local call = native_table_operation; "
             "for i=1,200 do call(i, true) end; return 51";
    native_operation_without_slot(f, call_loop_without_managed_slot, source,
                                  gc);
  } else if (strcmp(argv[1], "yield") == 0)
    voluntary(f);
  else if (strcmp(argv[1], "native_yield_arguments") == 0)
    native_yield_arguments(f);
  else if (strcmp(argv[1], "warning_fragments") == 0)
    warning_fragments(f);
  else if (strcmp(argv[1], "shutdown_parked") == 0)
    shutdown_parked(f);
  else if (strcmp(argv[1], "saturation") == 0)
    native_saturation(f, 0, 0);
  else if (strcmp(argv[1], "cancel_admission") == 0)
    native_saturation(f, 1, 0);
  else if (strcmp(argv[1], "early_native_return") == 0)
    native_saturation(f, 0, 1);
  else if (strcmp(argv[1], "native_grant_stopped_world") == 0)
    native_grant_stopped_world(f);
  else if (strcmp(argv[1], "native_fifo") == 0)
    native_fifo(f, FIFO_ADMISSION);
  else if (strcmp(argv[1], "cancel_granted_native") == 0)
    native_fifo(f, CANCEL_GRANT);
  else if (strcmp(argv[1], "native_competitive") == 0)
    native_fifo(f, COMPETITIVE_ADMISSION);
  else if (strcmp(argv[1], "native_burst_parking") == 0)
    native_burst(f, 0, 2);
  else if (strcmp(argv[1], "native_burst_poll") == 0)
    native_burst(f, 1, 2);
  else if (strcmp(argv[1], "native_burst_single") == 0)
    native_burst(f, 0, 1);
  else if (strcmp(argv[1], "native_lease_expiry") == 0)
    native_lease(f, 1, 1);
  else if (strcmp(argv[1], "native_lease_inactive") == 0)
    native_lease(f, 0, 1);
  else if (strcmp(argv[1], "native_lease_full") == 0)
    native_lease(f, 1, 2);
  else if (strcmp(argv[1], "native_lease_yield") == 0)
    native_lease_yield(f);
  else if (strcmp(argv[1], "late_native_waiter") == 0)
    late_native_waiter(f);
  else if (strcmp(argv[1], "startup_failures") == 0)
    startup_failures(f);
  else if (strcmp(argv[1], "idle_notifications") == 0)
    idle_notifications(f);
  else if (strcmp(argv[1], "private_spawn_cache") == 0)
    private_spawn_cache(f);
  else if (strcmp(argv[1], "spawn_bursts") == 0)
    spawn_bursts(f);
  else if (strcmp(argv[1], "spawn_recursive_generational") == 0)
    spawn_recursive_generational(f);
  else if (strcmp(argv[1], "spawn_backing_budget") == 0)
    spawn_backing_budget(f);
  else if (strcmp(argv[1], "spawn_idle_reclaim") == 0)
    spawn_idle_reclaim(f, 1);
  else if (strcmp(argv[1], "spawn_parallel_idle_reclaim") == 0)
    spawn_idle_reclaim(f, 2);
  else if (strcmp(argv[1], "spawn_handoff") == 0)
    spawn_handoff(f);
  else if (strcmp(argv[1], "local_spawn_cache") == 0)
    local_spawn_cache(f);
  else if (strcmp(argv[1], "local_children") == 0)
    local_children(f);
  else if (strcmp(argv[1], "native_recall_after_idle") == 0)
    native_recall_after_idle(f, 0);
  else if (strcmp(argv[1], "timed_native_recall") == 0) {
    native_recall_after_idle(f, 1);
    require(recall_waits > 0);
  } else if (strcmp(argv[1], "native_recall_late_peer") == 0)
    native_recall_late_peer(f, 1);
  else if (strcmp(argv[1], "parallel_native_recall_late_peer") == 0)
    native_recall_late_peer(f, 2);
  else if (strcmp(argv[1], "standby_carriers") == 0)
    standby_carriers(f);
  else if (strcmp(argv[1], "worker_creation_failure") == 0)
    native_worker_creation(f, 0, 0);
  else if (strcmp(argv[1], "worker_block_failure") == 0) {
    native_worker_creation(f, 0, LUA_CARRIER_SMALL);
    memset(f, 0, sizeof(*f));
    native_worker_creation(f, 0, LUA_CARRIER_BLOCK);
  } else if (strcmp(argv[1], "worker_creation_shutdown") == 0)
    native_worker_creation(f, 1, 0);
  else if (strcmp(argv[1], "idle_affinity") == 0)
    idle_affinity(f);
  else if (strcmp(argv[1], "destroy_while_reaping") == 0)
    destroy_while_reaping(f);
  else if (strcmp(argv[1], "callback_progress") == 0)
    callback_progress(f, 0);
  else if (strcmp(argv[1], "timed_callback_progress") == 0)
    callback_progress(f, 1);
  else if (strcmp(argv[1], "synchronous_callback") == 0)
    synchronous_callback(f);
  else if (strcmp(argv[1], "simultaneous_reentry") == 0)
    simultaneous_reentry(f);
  else if (strcmp(argv[1], "parked") == 0)
    parked_wait(f, 0);
  else if (strcmp(argv[1], "cancel_parked") == 0)
    parked_wait(f, 1);
  else if (strcmp(argv[1], "nursery_incremental") == 0)
    nursery(f, 0);
  else if (strcmp(argv[1], "nursery_generational") == 0)
    nursery(f, 1);
  else if (strcmp(argv[1], "nursery_pacing") == 0)
    nursery_pacing(f);
  else if (strcmp(argv[1], "nursery_edges_incremental") == 0)
    nursery_edges(f, 0);
  else if (strcmp(argv[1], "nursery_edges_generational") == 0)
    nursery_edges(f, 1);
  else if (strcmp(argv[1], "nursery_finalizer_turnover_incremental") == 0 ||
           strcmp(argv[1], "nursery_finalizer_turnover_generational") == 0)
    finalizer_turnover(f, strstr(argv[1], "generational") != NULL);
  else if (strcmp(argv[1], "nursery_turnover_incremental") == 0)
    nursery_turnover(f, 0);
  else if (strcmp(argv[1], "nursery_turnover_generational") == 0)
    nursery_turnover(f, 1);
  else if (strcmp(argv[1], "nursery_survivors_incremental") == 0)
    nursery_survivors(f, 0);
  else if (strcmp(argv[1], "nursery_survivors_generational") == 0)
    nursery_survivors(f, 1);
  else if (strcmp(argv[1], "nursery_root_pressure_incremental") == 0)
    nursery_root_pressure(f, 0);
  else if (strcmp(argv[1], "nursery_root_pressure_generational") == 0)
    nursery_root_pressure(f, 1);
  else if (strcmp(argv[1], "nursery_retained_roots_incremental") == 0)
    nursery_retained_roots(f, 0);
  else if (strcmp(argv[1], "nursery_retained_roots_generational") == 0)
    nursery_retained_roots(f, 1);
  else if (strcmp(argv[1], "nursery_parked_roots_incremental") == 0)
    nursery_parked_roots(f, 0);
  else if (strcmp(argv[1], "nursery_parked_roots_generational") == 0)
    nursery_parked_roots(f, 1);
  else if (strcmp(argv[1], "nursery_layout_roots_incremental") == 0)
    nursery_layout_roots(f, 0);
  else if (strcmp(argv[1], "nursery_layout_roots_generational") == 0)
    nursery_layout_roots(f, 1);
  else if (strcmp(argv[1], "nursery_shared_store_incremental") == 0)
    nursery_shared_store(f, 0);
  else if (strcmp(argv[1], "nursery_shared_store_generational") == 0)
    nursery_shared_store(f, 1);
  else if (strcmp(argv[1], "nursery_republish_incremental") == 0)
    nursery_republish(f, 0);
  else if (strcmp(argv[1], "nursery_republish_generational") == 0)
    nursery_republish(f, 1);
  else if (strcmp(argv[1], "nursery_native_incremental") == 0)
    nursery_native_call(f, 0);
  else if (strcmp(argv[1], "nursery_native_generational") == 0)
    nursery_native_call(f, 1);
  else if (strcmp(argv[1], "nursery_native_allocation_incremental") == 0)
    nursery_native_allocation(f, 0);
  else if (strcmp(argv[1], "nursery_native_allocation_generational") == 0)
    nursery_native_allocation(f, 1);
  else if (strcmp(argv[1], "nursery_native_strings_incremental") == 0)
    nursery_native_strings(f, 0);
  else if (strcmp(argv[1], "nursery_native_strings_generational") == 0)
    nursery_native_strings(f, 1);
  else if (strcmp(argv[1], "nursery_recycled_pages_incremental") == 0)
    nursery_recycled_pages(f, 0, 0);
  else if (strcmp(argv[1], "nursery_recycled_pages_generational") == 0)
    nursery_recycled_pages(f, 1, 0);
  else if (strcmp(argv[1], "nursery_custom_pages_incremental") == 0)
    nursery_recycled_pages(f, 0, 1);
  else if (strcmp(argv[1], "nursery_custom_pages_generational") == 0)
    nursery_recycled_pages(f, 1, 1);
  else if (strcmp(argv[1], "nursery_full_incremental") == 0)
    nursery_full(f, 0);
  else if (strcmp(argv[1], "nursery_mark_incremental") == 0)
    nursery_mark(f, 0, 0);
  else if (strcmp(argv[1], "nursery_mark_generational") == 0)
    nursery_mark(f, 1, 0);
  else if (strcmp(argv[1], "nursery_mark_publish_incremental") == 0)
    nursery_mark(f, 0, 1);
  else if (strcmp(argv[1], "nursery_mark_publish_generational") == 0)
    nursery_mark(f, 1, 1);
  else if (strcmp(argv[1], "nursery_full_generational") == 0)
    nursery_full(f, 1);
  else if (strcmp(argv[1], "retract_incremental") == 0)
    retract_during_collection(f, 0);
  else if (strcmp(argv[1], "retract_generational") == 0)
    retract_during_collection(f, 1);
  else if (strcmp(argv[1], "nursery_full_cutoff_incremental") == 0)
    nursery_full_cutoff(f, 0);
  else if (strcmp(argv[1], "nursery_full_cutoff_generational") == 0)
    nursery_full_cutoff(f, 1);
  else if (strcmp(argv[1], "native_accounting_count") == 0)
    native_accounting(f, 0);
  else if (strcmp(argv[1], "native_accounting_arm") == 0)
    native_accounting(f, 1);
  else
    abort();
  require(live_mapping_bytes == 0);
  free(f);
  return 0;
}
