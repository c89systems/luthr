#define _GNU_SOURCE
#include "cpu_capacity.h"
#include "policy.h"
#include <errno.h>
#include <lapi.h>
#include <lauxlib.h>
#include <lcli.h>
#include <limits.h>
#include <lmem.h>
#include <lpipe.h>
#include <lscheduler.h>
#include <lspawn.h>
#include <luthr/tasks.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <fcntl.h>
#else
#include <sys/eventfd.h>
#endif
#include <time.h>
#include <unistd.h>

struct luthr_lua_scheduler {
  LuaScheduler engine;
  lua_State *host;
  unsigned handles;
  unsigned registrations;
  int completion[2];
  int notice_pending;
  struct luthr_capacity capacity;
};
struct luthr_lua_task {
  LuaScheduledTask task;
  luthr_lua_scheduler *scheduler;
  int collected;
};
/* Fixed spacing keeps the first registration access independent of any
 * registration metadata. More than 16 providers can share the counters. */
enum { CALLBACK_STRIPES = 16 };
struct callback_stripe {
  unsigned count;
  char padding[64 - sizeof(unsigned)];
};
struct luthr_lua_callback {
  struct callback_stripe entries[CALLBACK_STRIPES];
  LuaCallback callback;
  luthr_lua_scheduler *scheduler;
  luthr_lua_task_options options;
};
struct luthr_lua_carrier_pin {
  LuaCarrierPin pin;
  global_State *global;
};

static void check(int status) {
  if (status != 0)
    abort();
}
static void *allocate(lua_State *L, size_t size) {
  void *block;
  lua_lock(L);
  block = luaM_allocscheduler(L, size);
  if (block != NULL)
    memset(block, 0, size);
  lua_unlock(L);
  return block;
}
static void release(lua_State *L, void *block, size_t size) {
  lua_lock(L);
  luaM_freescheduler(L, block, size);
  lua_unlock(L);
}
static int open_completion(int fd[2]) {
#if defined(__APPLE__)
  if (pipe(fd) != 0)
    return -1;
  for (unsigned i = 0; i < 2; i++) {
    if (fcntl(fd[i], F_SETFD, FD_CLOEXEC) == -1 ||
        fcntl(fd[i], F_SETFL, O_NONBLOCK) == -1) {
      close(fd[0]);
      close(fd[1]);
      return -1;
    }
  }
#else
  fd[0] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (fd[0] < 0)
    return -1;
  fd[1] = fd[0];
#endif
  return 0;
}
static void close_completion(int fd[2]) {
  close(fd[0]);
#if defined(__APPLE__)
  close(fd[1]);
#endif
}
static void completed(void *context) {
  luthr_lua_scheduler *scheduler = context;
#if defined(__APPLE__)
  unsigned char notice = 1;
#else
  uint64_t notice = 1;
#endif
  ssize_t count;
  /* A burst can share a descriptor write without exchanging the same word
   * on every carrier. Task completion, CLI failure and detached counts are
   * published before this check in the same sequential order as the drain
   * and the host's next poll. */
  if (__atomic_load_n(&scheduler->notice_pending, __ATOMIC_SEQ_CST) ||
      __atomic_exchange_n(&scheduler->notice_pending, 1, __ATOMIC_SEQ_CST))
    return;
  do {
    count = write(scheduler->completion[1], &notice, sizeof(notice));
  } while (count < 0 && errno == EINTR);
  if (count < 0 && errno != EAGAIN)
    abort();
}

static int default_policy(lua_State *L, const void *settings, void *owner,
                          LuaPolicy **policy) {
  const luthr_lua_task_options *options = settings;
  *policy = NULL;
  if (options == NULL || (options->instruction_limit == 0 &&
                          options->trace == NULL && options->context == NULL))
    return 1;
  *policy = luthr_policy_new(L, options, owner);
  return *policy != NULL;
}

luthr_lua_runtime_status
luthr_lua_scheduler_new(luthr_lua_state *state,
                        const luthr_lua_scheduler_config *config,
                        luthr_lua_scheduler **out) {
  luthr_lua_scheduler_config requested = {0};
  LuaSchedulerConfig selected = {0};
  luthr_lua_scheduler *scheduler;
  lua_State *L = (lua_State *)state;
  unsigned automatic, process_limit;
  int status;
  if (out == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  *out = NULL;
  if (L == NULL || luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  if (config != NULL)
    requested = *config;
  selected.quantum_polls = requested.quantum_instructions
                               ? (requested.quantum_instructions - 1) / 1024 + 1
                               : 0;
  L = mainthread(G(L));
  if (luaTK_admissionclosed(G(L)))
    return LUTHR_LUA_RUNTIME_ERR_STATE;
  {
    LuaScheduler *existing =
        __atomic_load_n(&G(L)->scheduler, __ATOMIC_ACQUIRE);
    if (existing != NULL && existing->vm_owned) {
      LuaSchedulerConfig *current = &existing->config;
      if ((!requested.parallelism || requested.parallelism == current->slots) &&
          (!requested.native_limit ||
           requested.native_limit == current->native_limit) &&
          (!requested.carrier_limit ||
           requested.carrier_limit == current->carriers) &&
          (!requested.callback_limit ||
           requested.callback_limit == current->callback_limit) &&
          (!selected.quantum_polls ||
           selected.quantum_polls == current->quantum_polls)) {
        existing->vm_owned = 0;
        *out = (luthr_lua_scheduler *)existing;
        return LUTHR_LUA_RUNTIME_OK;
      }
      if (luthr_lua_scheduler_free((luthr_lua_scheduler *)existing) !=
          LUTHR_LUA_RUNTIME_OK)
        return LUTHR_LUA_RUNTIME_BUSY;
    }
  }
  scheduler = allocate(L, sizeof(*scheduler));
  if (scheduler == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ALLOC;
  scheduler->host = L;
  if (luthr_capacity_read(&scheduler->capacity, "/proc/self/cgroup",
                          "/proc/self/mountinfo") != 0)
    scheduler->capacity.cpus = 1;
  process_limit = luaSC_threadlimit();
  check(pthread_mutex_lock(&G(L)->world.mutex));
  selected.startup_limit =
      __atomic_load_n(&G(L)->scheduler_thread_limit, __ATOMIC_ACQUIRE);
  check(pthread_mutex_unlock(&G(L)->world.mutex));
  selected.carriers =
      requested.carrier_limit ? requested.carrier_limit : process_limit;
  if (selected.carriers < 2 || selected.carriers > process_limit) {
    release(L, scheduler, sizeof(*scheduler));
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  }
  selected.carrier_target = selected.startup_limit;
  if (selected.carrier_target == 0 ||
      selected.carrier_target > selected.carriers)
    selected.carrier_target = selected.carriers;
  automatic = luthr_capacity_slots(&scheduler->capacity);
  if (automatic >= selected.carrier_target)
    automatic = selected.carrier_target - 1;
  selected.slots = requested.parallelism ? requested.parallelism : automatic;
  if (selected.slots >= selected.carrier_target ||
      requested.native_limit > selected.carriers - selected.slots) {
    release(L, scheduler, sizeof(*scheduler));
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  }
  selected.native_limit = requested.native_limit;
  if (selected.native_limit == 0)
    selected.native_limit = selected.carriers - selected.slots;
  else if (requested.carrier_limit == 0) {
    selected.carriers = selected.slots + selected.native_limit;
    if (selected.carrier_target > selected.carriers)
      selected.carrier_target = selected.carriers;
  }
  /* Providers retain admission while outside Lua. Allow another caller
   * per slot to make progress while they marshal or wait in native code.
   * Slots are strictly below the process thread limit (at most INT_MAX). */
  selected.callback_limit =
      requested.callback_limit ? requested.callback_limit : 2u * selected.slots;
  if (open_completion(scheduler->completion) != 0) {
    release(L, scheduler, sizeof(*scheduler));
    return LUTHR_LUA_RUNTIME_ERR_ALLOC;
  }
  status = luaSC_init(L, &scheduler->engine, &selected);
  if (status != 0) {
    close_completion(scheduler->completion);
    release(L, scheduler, sizeof(*scheduler));
    return status == EINVAL      ? LUTHR_LUA_RUNTIME_ERR_ARG
           : status == EBUSY     ? LUTHR_LUA_RUNTIME_BUSY
           : status == ECANCELED ? LUTHR_LUA_RUNTIME_ERR_STATE
                                 : LUTHR_LUA_RUNTIME_ERR_ALLOC;
  }
  scheduler->engine.completed = completed;
  scheduler->engine.completion_context = scheduler;
  if (G(L)->policy_factory == NULL)
    luthr_policy_set_factory(L, default_policy, NULL);
  *out = scheduler;
  return LUTHR_LUA_RUNTIME_OK;
}

int luaSP_scheduler(lua_State *L, LuaScheduler **out) {
  LuaScheduler *engine = __atomic_load_n(&G(L)->scheduler, __ATOMIC_ACQUIRE);
  if (engine == NULL) {
    luthr_lua_scheduler *scheduler;
    luthr_lua_runtime_status status =
        luthr_lua_scheduler_new(L, NULL, &scheduler);
    if (status != LUTHR_LUA_RUNTIME_OK)
      return status == LUTHR_LUA_RUNTIME_ERR_ALLOC ? ENOMEM : ESHUTDOWN;
    engine = &scheduler->engine;
    engine->vm_owned = 1;
  }
  *out = engine;
  return 0;
}

int luaSP_defaultpolicy(lua_State *L) {
  return G(L)->policy_factory == NULL || G(L)->policy_factory == default_policy;
}

int luaSP_spawn(lua_State *L, lua_State *child, int nargs, int linger) {
  LuaScheduler *engine;
  int status = luaSP_scheduler(L, &engine);
  if (status != 0)
    return status;
  return luaSC_spawn(L, engine, child, nargs, linger);
}

int luaSP_hostbusy(lua_State *L) {
  LuaScheduler *engine = __atomic_load_n(&G(L)->scheduler, __ATOMIC_ACQUIRE);
  LuaExecution *execution = luaQ_current();
  return engine != NULL &&
         (!engine->vm_owned ||
          (execution != NULL && execution->scheduler == engine));
}

void luaSP_close(lua_State *L) {
  LuaScheduler *engine = __atomic_load_n(&G(L)->scheduler, __ATOMIC_ACQUIRE);
  __atomic_store_n(&G(L)->task_vm_closing, 1, __ATOMIC_RELEASE);
  if (engine != NULL && engine->vm_owned) {
    luthr_lua_scheduler *scheduler = (luthr_lua_scheduler *)engine;
    luaSC_shutdown(engine);
    luaSC_drainspawned(engine);
    if (luthr_lua_scheduler_free(scheduler) != LUTHR_LUA_RUNTIME_OK)
      abort();
  }
}

int luthr_lua_scheduler_fd(const luthr_lua_scheduler *scheduler) {
  return scheduler != NULL ? scheduler->completion[0] : -1;
}
luthr_lua_runtime_status
luthr_lua_scheduler_drain(luthr_lua_scheduler *scheduler) {
#if defined(__APPLE__)
  unsigned char notices[256];
#else
  uint64_t notices;
#endif
  ssize_t count;
  if (scheduler == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  do {
    count = read(scheduler->completion[0], &notices, sizeof(notices));
#if defined(__APPLE__)
  } while (count > 0 || (count < 0 && errno == EINTR));
  if (count >= 0 || errno != EAGAIN)
    return LUTHR_LUA_RUNTIME_ERR_RUNTIME;
#else
  } while (count < 0 && errno == EINTR);
  if (count != sizeof(notices) && !(count < 0 && errno == EAGAIN))
    return LUTHR_LUA_RUNTIME_ERR_RUNTIME;
#endif
  /* Rearm after reading. A producer that sees the old pending bit has
   * already published task->complete. In the sequentially consistent
   * order that store precedes this reset and the host's next task poll.
   * A producer after the reset must arrange or share a new wakeup. */
  __atomic_store_n(&scheduler->notice_pending, 0, __ATOMIC_SEQ_CST);
  return LUTHR_LUA_RUNTIME_OK;
}
luthr_lua_runtime_status
luthr_lua_scheduler_shutdown(luthr_lua_scheduler *scheduler) {
  int status;
  if (scheduler == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  status = luaSC_shutdown(&scheduler->engine);
  return status == LUA_OK ? LUTHR_LUA_RUNTIME_OK : LUTHR_LUA_RUNTIME_PENDING;
}
luthr_lua_runtime_status
luthr_lua_scheduler_free(luthr_lua_scheduler *scheduler) {
  lua_State *L;
  if (scheduler == NULL)
    return LUTHR_LUA_RUNTIME_OK;
  if (luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  if (__atomic_load_n(&scheduler->handles, __ATOMIC_RELAXED) != 0 ||
      scheduler->registrations != 0)
    return LUTHR_LUA_RUNTIME_BUSY;
  L = scheduler->host;
  if (luaSC_destroy(L, &scheduler->engine) != 0)
    return LUTHR_LUA_RUNTIME_BUSY;
  close_completion(scheduler->completion);
  release(L, scheduler, sizeof(*scheduler));
  return LUTHR_LUA_RUNTIME_OK;
}

luthr_lua_runtime_status
luthr_lua_scheduler_release_to_vm(luthr_lua_scheduler *scheduler) {
  if (scheduler == NULL || luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  if (__atomic_load_n(&scheduler->handles, __ATOMIC_RELAXED) != 0 ||
      scheduler->registrations != 0)
    return LUTHR_LUA_RUNTIME_BUSY;
  scheduler->engine.vm_owned = 1;
  return LUTHR_LUA_RUNTIME_OK;
}
luthr_lua_runtime_status
luthr_lua_scheduler_snapshot(luthr_lua_scheduler *scheduler,
                             luthr_lua_scheduler_stats *out) {
  LuaScheduler *engine;
  luthr_lua_scheduler_stats snapshot = {0};
  LuaScheduledTask *task;
  if (scheduler == NULL || out == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  engine = &scheduler->engine;
  snapshot.parallelism = engine->config.slots;
  snapshot.carrier_limit = luaSC_carrierlimit(engine);
  snapshot.native_limit = snapshot.carrier_limit - snapshot.parallelism;
  if (snapshot.native_limit > engine->config.native_limit)
    snapshot.native_limit = engine->config.native_limit;
  snapshot.callback_limit = engine->config.callback_limit;
  snapshot.affinity_cpus = scheduler->capacity.cpus;
  snapshot.quota_milli_cpus =
      (unsigned long)scheduler->capacity.effective_milli;
  snapshot.runnable = luaSC_runnable(engine);
  snapshot.native_active = luaSC_nativeactive(engine);
  check(pthread_mutex_lock(&engine->mutex));
  snapshot.callbacks_active = luaSC_callbacks(engine);
  uint64_t spawns = luaSC_spawns(engine);
  snapshot.tasks =
      __atomic_load_n(&scheduler->handles, __ATOMIC_RELAXED) + (uint32_t)spawns;
  snapshot.finished = (unsigned)(spawns >> 32);
  for (task = engine->tasks; task != NULL; task = task->registered_next) {
    if (task->root.joined)
      snapshot.tasks++;
    else if (luaSC_complete(task))
      snapshot.finished++;
  }
  check(pthread_mutex_unlock(&engine->mutex));
  for (unsigned i = 0; i < engine->config.slots; i++)
    if (__atomic_load_n(&engine->slots[i].owner, __ATOMIC_ACQUIRE) != NULL)
      snapshot.running++;
  *out = snapshot;
  return LUTHR_LUA_RUNTIME_OK;
}

unsigned luthr_lua_process_thread_limit(void) { return luaSC_threadlimit(); }

luthr_lua_runtime_status luthr_lua_process_set_thread_limit(unsigned limit) {
  int status = luaSC_setthreadlimit(limit);
  return status == 0       ? LUTHR_LUA_RUNTIME_OK
         : status == EBUSY ? LUTHR_LUA_RUNTIME_BUSY
                           : LUTHR_LUA_RUNTIME_ERR_ARG;
}

luthr_lua_runtime_status
luthr_lua_scheduler_set_thread_limit(luthr_lua_scheduler *scheduler,
                                     unsigned limit) {
  int status;
  if (scheduler == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  status = luaSC_setcarrierlimit(&scheduler->engine, limit, 0);
  return status == 0           ? LUTHR_LUA_RUNTIME_OK
         : status == ECANCELED ? LUTHR_LUA_RUNTIME_ERR_CLOSED
                               : LUTHR_LUA_RUNTIME_ERR_ARG;
}

static void setcounter(lua_State *L, const char *name, lua_Integer value) {
  lua_pushinteger(L, value);
  lua_setfield(L, -2, name);
}

static int task_snapshot(lua_State *L) {
  luthr_lua_scheduler_stats stats;
  LuaScheduler *engine;
  unsigned workers;
  /* Hold a VM participation lease while sampling the published scheduler.
   * Destruction withdraws it with the world stopped. Build the Lua table
   * after releasing the lease so allocation can participate in collection. */
  lua_lock(L);
  engine = __atomic_load_n(&G(L)->scheduler, __ATOMIC_ACQUIRE);
  if (engine == NULL || !__atomic_load_n(&engine->ready, __ATOMIC_ACQUIRE)) {
    lua_unlock(L);
    lua_pushnil(L);
    return 1;
  }
  luthr_lua_scheduler_snapshot((luthr_lua_scheduler *)engine, &stats);
  workers = luaSC_workercount(engine);
  lua_unlock(L);
  lua_createtable(L, 0, 10);
  setcounter(L, "tasks", stats.tasks);
  setcounter(L, "runnable", stats.runnable);
  setcounter(L, "workers", workers);
  setcounter(L, "worker_limit", stats.carrier_limit);
  setcounter(L, "slots", stats.parallelism);
  setcounter(L, "running", stats.running);
  setcounter(L, "native_active", stats.native_active);
  setcounter(L, "native_limit", stats.native_limit);
  setcounter(L, "cpu_capacity_milli", stats.quota_milli_cpus);
#if defined(__linux__)
  setcounter(L, "affinity_cpus", stats.affinity_cpus);
#elif defined(__APPLE__)
  setcounter(L, "online_cpus", stats.affinity_cpus);
#endif
  return 1;
}

static int task_current(lua_State *L) {
  LuaExecution *execution = luaQ_current();
  unsigned worker = 0;
  int cpu = -1;
  if (execution != NULL && execution->scheduler != NULL &&
      execution->scheduler->global == G(L)) {
    LuaScheduledTask *task = execution->context;
    if (task != NULL && task->carrier != NULL)
      worker = task->carrier->index + 1;
  }
#if defined(__linux__)
  cpu = sched_getcpu();
#elif defined(__APPLE__) && defined(__aarch64__)
  /* macOS 15+ on Apple Silicon publishes the logical CPU in bits 0–11
   * of TPIDR_EL0. This is a sample, not a thread or affinity identifier. */
  uint64_t processor;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(processor));
  cpu = (int)(processor & UINT64_C(0xfff));
#endif
  lua_createtable(L, 0, 2);
  if (worker != 0)
    setcounter(L, "worker", worker);
  if (cpu >= 0)
    setcounter(L, "cpu", cpu);
  return 1;
}

static int task_thread_limit(lua_State *L) {
  int set = !lua_isnoneornil(L, 1);
  lua_Integer value = set ? luaL_checkinteger(L, 1) : 0;
  unsigned limit, process_limit;
  int status = 0;
  global_State *g = G(L);
  LuaScheduler *engine;
  luaL_argcheck(L, !set || (value >= 2 && value <= INT_MAX), 1,
                "expected a thread limit between 2 and INT_MAX");
  lua_lock(L);
  check(pthread_mutex_lock(&g->world.mutex));
  engine = __atomic_load_n(&g->scheduler, __ATOMIC_ACQUIRE);
  if (engine == NULL) {
    process_limit = luaSC_threadlimit();
    if (set) {
      if (value > process_limit)
        status = EINVAL;
      else
        __atomic_store_n(&g->scheduler_thread_limit, (unsigned)value,
                         __ATOMIC_RELEASE);
    }
    limit = __atomic_load_n(&g->scheduler_thread_limit, __ATOMIC_ACQUIRE);
    if (limit == 0 || limit > process_limit)
      limit = process_limit;
  } else if (!__atomic_load_n(&engine->ready, __ATOMIC_ACQUIRE)) {
    status = EBUSY;
    limit = 0;
  } else {
    limit = luaSC_carrierlimit(engine);
  }
  check(pthread_mutex_unlock(&g->world.mutex));
  if (engine != NULL && set && status == 0) {
    status = luaSC_setcarrierlimit(engine, (unsigned)value, 1);
    limit = (unsigned)value;
  }
  lua_unlock(L);
  if (status == EINVAL)
    return luaL_argerror(
        L, 1, "outside the configured thread limit or Lua slot budget");
  if (status != 0)
    return luaL_error(L, "luthr scheduler is unavailable");
  lua_pushinteger(L, limit);
  return 1;
}

int luaSP_opentasks(lua_State *L) {
  static const luaL_Reg functions[] = {{"snapshot", task_snapshot},
                                       {"current", task_current},
                                       {"thread_limit", task_thread_limit},
                                       {NULL, NULL}};
  luaL_newlibtable(L, functions);
  for (const luaL_Reg *entry = functions; entry->name != NULL; ++entry) {
    luaQ_pushmanaged(L, entry->func, 0);
    lua_setfield(L, -2, entry->name);
  }
  return 1;
}

luthr_lua_runtime_status
luthr_lua_task_submit(luthr_lua_scheduler *scheduler, luthr_lua_state *thread,
                      int nargs, const luthr_lua_task_options *options,
                      luthr_lua_task **out) {
  luthr_lua_task *task;
  LuaPolicy *policy;
  lua_State *L = (lua_State *)thread;
  int status;
  if (out == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  *out = NULL;
  if (scheduler == NULL || L == NULL || nargs < 0 || luaQ_current() != NULL ||
      G(L) != scheduler->engine.global)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  task = allocate(scheduler->host, sizeof(*task));
  if (task == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ALLOC;
  if (!G(L)->policy_factory(L, options, G(L)->policy_context, &policy)) {
    release(scheduler->host, task, sizeof(*task));
    return LUTHR_LUA_RUNTIME_ERR_ALLOC;
  }
  task->task.policy = policy;
  task->scheduler = scheduler;
  status = luaSC_submit(&scheduler->engine, &task->task, L, nargs);
  if (status != LUA_OK) {
    lua_lock(scheduler->host);
    luaCP_release(scheduler->host, policy);
    lua_unlock(scheduler->host);
    release(scheduler->host, task, sizeof(*task));
    if (status == ECANCELED)
      return LUTHR_LUA_RUNTIME_CANCELLED;
    return status == ESHUTDOWN ? LUTHR_LUA_RUNTIME_ERR_CLOSED
           : status == LUA_TK_INVALID || status == EINVAL
               ? LUTHR_LUA_RUNTIME_ERR_ARG
               : LUTHR_LUA_RUNTIME_ERR_ALLOC;
  }
  check(pthread_mutex_lock(&scheduler->engine.mutex));
  __atomic_fetch_add(&scheduler->handles, 1, __ATOMIC_RELAXED);
  check(pthread_mutex_unlock(&scheduler->engine.mutex));
  *out = task;
  return LUTHR_LUA_RUNTIME_OK;
}

struct preparation {
  const unsigned char *source;
  size_t size;
  const char *name;
  lua_State *thread;
  int status;
};
static int prepare(lua_State *L) {
  struct preparation *context = lua_touserdata(L, 1);
  lua_State *thread = lua_newthread(L);
  context->thread = thread;
  context->status =
      luaL_loadbufferx(thread, (const char *)context->source, context->size,
                       context->name != NULL ? context->name : "=task", NULL);
  if (context->status != LUA_OK) {
    lua_xmove(thread, L, 1);
    return lua_error(L);
  }
  return 1;
}
luthr_lua_runtime_status luthr_lua_task_submit_buffer(
    luthr_lua_scheduler *scheduler, const unsigned char *source, size_t size,
    const char *name, const luthr_lua_task_options *options,
    luthr_lua_task **out) {
  lua_State *L;
  int top, status;
  luthr_lua_runtime_status result;
  struct preparation context = {source, size, name, NULL, LUA_OK};
  if (out == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  *out = NULL;
  if (scheduler == NULL || source == NULL || luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  L = scheduler->host;
  if (!lua_checkstack(L, 2))
    return LUTHR_LUA_RUNTIME_ERR_ALLOC;
  top = lua_gettop(L);
  lua_pushcfunction(L, prepare);
  lua_pushlightuserdata(L, &context);
  status = lua_pcall(L, 1, 1, 0);
  if (status != LUA_OK)
    return context.status == LUA_ERRMEM || status == LUA_ERRMEM
               ? LUTHR_LUA_RUNTIME_ERR_ALLOC
               : LUTHR_LUA_RUNTIME_ERR_LOAD;
  result = luthr_lua_task_submit(scheduler, (luthr_lua_state *)context.thread,
                                 0, options, out);
  lua_settop(L, top);
  return result;
}

static luthr_lua_task_result outcome(luthr_lua_task *task) {
  LuaTaskRoot *root = &task->task.root;
  LuaWorld *world = &root->global->world;
  luthr_lua_task_result result;
  check(pthread_mutex_lock(&world->mutex));
  result.lua_status = root->status;
  result.result_count = root->results;
  if (task->task.policy != NULL &&
      __atomic_load_n(&task->task.policy->exhausted, __ATOMIC_ACQUIRE))
    result.status = LUTHR_LUA_RUNTIME_ERR_LIMIT;
  else if (__atomic_load_n(&root->stop_delivered, __ATOMIC_ACQUIRE))
    result.status = LUTHR_LUA_RUNTIME_CANCELLED;
  else
    result.status = root->status == LUA_OK ? LUTHR_LUA_RUNTIME_OK
                    : root->status == LUA_ERRMEM
                        ? LUTHR_LUA_RUNTIME_ERR_ALLOC
                        : LUTHR_LUA_RUNTIME_ERR_RUNTIME;
  check(pthread_mutex_unlock(&world->mutex));
  return result;
}
luthr_lua_task *luthr_cli_group_failure(luthr_lua_scheduler *scheduler) {
  return (luthr_lua_task *)__atomic_load_n(&scheduler->engine.cli_failure,
                                           __ATOMIC_SEQ_CST);
}

luthr_lua_runtime_status luthr_lua_task_poll(luthr_lua_task *task,
                                             luthr_lua_task_result *out) {
  if (task == NULL || out == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  if (__atomic_load_n(&task->collected, __ATOMIC_ACQUIRE))
    return LUTHR_LUA_RUNTIME_ERR_STATE;
  if (!luaSC_complete(&task->task))
    return LUTHR_LUA_RUNTIME_PENDING;
  *out = outcome(task);
  return LUTHR_LUA_RUNTIME_OK;
}
luthr_lua_runtime_status luthr_lua_task_wait(luthr_lua_task *task,
                                             long timeout_ms,
                                             luthr_lua_task_result *out) {
  struct timespec deadline;
  if (task == NULL || out == NULL || luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  if (timeout_ms == 0)
    return luthr_lua_task_poll(task, out);
  if (timeout_ms > 0) {
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0)
      return LUTHR_LUA_RUNTIME_ERR_RUNTIME;
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (timeout_ms % 1000) * 1000000;
    if (deadline.tv_nsec >= 1000000000) {
      deadline.tv_sec++;
      deadline.tv_nsec -= 1000000000;
    }
  }
  luaSC_waituntil(&task->task, timeout_ms < 0 ? NULL : &deadline);
  return luthr_lua_task_poll(task, out);
}
luthr_lua_runtime_status luthr_lua_task_cancel(luthr_lua_task *task) {
  if (task == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  return luaTK_requeststop(&task->task.root) == LUA_OK
             ? LUTHR_LUA_RUNTIME_OK
             : LUTHR_LUA_RUNTIME_ERR_STATE;
}
luthr_lua_runtime_status luthr_lua_task_collect(luthr_lua_task *task,
                                                luthr_lua_state *receiver,
                                                luthr_lua_task_result *out) {
  lua_State *L;
  luthr_lua_task_result result;
  luthr_lua_runtime_status status;
  int lua_status, count, collected;
  if (task == NULL || out == NULL || luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  status = luthr_lua_task_poll(task, &result);
  if (status != LUTHR_LUA_RUNTIME_OK)
    return status;
  L = (lua_State *)receiver;
  if (L != NULL && G(L) != task->scheduler->engine.global)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  collected = luaSC_collect(L, &task->task, &lua_status, &count);
  if (collected != LUA_OK)
    return collected == LUA_TK_STACK ? LUTHR_LUA_RUNTIME_ERR_ALLOC
                                     : LUTHR_LUA_RUNTIME_ERR_STATE;
  __atomic_store_n(&task->collected, 1, __ATOMIC_RELEASE);
  *out = result;
  return LUTHR_LUA_RUNTIME_OK;
}
luthr_lua_runtime_status luthr_lua_task_free(luthr_lua_task *task) {
  luthr_lua_scheduler *scheduler;
  if (task == NULL)
    return LUTHR_LUA_RUNTIME_OK;
  if (luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  if (!__atomic_load_n(&task->collected, __ATOMIC_ACQUIRE))
    return LUTHR_LUA_RUNTIME_BUSY;
  scheduler = task->scheduler;
  if (task->task.root.cli_group) {
    LuaScheduledTask *expected = &task->task;
    __atomic_compare_exchange_n(&scheduler->engine.cli_failure, &expected, NULL,
                                0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  lua_lock(scheduler->host);
  luaCP_release(scheduler->host, task->task.policy);
  luaM_freescheduler(scheduler->host, task, sizeof(*task));
  lua_unlock(scheduler->host);
  check(pthread_mutex_lock(&scheduler->engine.mutex));
  __atomic_fetch_sub(&scheduler->handles, 1, __ATOMIC_RELAXED);
  check(pthread_mutex_unlock(&scheduler->engine.mutex));
  return LUTHR_LUA_RUNTIME_OK;
}
const char *luthr_lua_task_error(luthr_lua_task *task) {
  luthr_lua_task_result result;
  lua_State *L;
  if (luthr_lua_task_poll(task, &result) != LUTHR_LUA_RUNTIME_OK ||
      result.lua_status == LUA_OK)
    return "";
  L = task->task.root.thread;
  return lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1)
                                        : "non-string Lua error";
}
void luthr_lua_pipe_new(luthr_lua_state *state, unsigned capacity) {
  luaP_newpipe((lua_State *)state, capacity);
}
void *luthr_lua_task_context(luthr_lua_state *state) {
  lua_State *L = (lua_State *)state;
  void *context = NULL;
  if (L == NULL)
    return NULL;
  lua_lock(L);
  if (L->policy != NULL &&
      __atomic_load_n(&L->policy->active, __ATOMIC_ACQUIRE))
    context = luthr_policy_get_context(L->policy);
  lua_unlock(L);
  return context;
}

luthr_lua_runtime_status
luthr_lua_callback_new(luthr_lua_scheduler *scheduler, luthr_lua_state *state,
                       unsigned entry_limit,
                       const luthr_lua_task_options *options,
                       luthr_lua_callback **out) {
  luthr_lua_callback *callback;
  lua_State *L = (lua_State *)state;
  int status;
  if (out == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  *out = NULL;
  if (scheduler == NULL || L == NULL || G(L) != scheduler->engine.global ||
      luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  check(pthread_mutex_lock(&scheduler->engine.mutex));
  status = scheduler->engine.closed;
  check(pthread_mutex_unlock(&scheduler->engine.mutex));
  if (status)
    return LUTHR_LUA_RUNTIME_ERR_CLOSED;
  callback = allocate(scheduler->host, sizeof(*callback));
  if (callback == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ALLOC;
  status = luaCB_init(L, &callback->callback, entry_limit);
  if (status != LUA_OK) {
    release(scheduler->host, callback, sizeof(*callback));
    return status == LUA_ERRMEM ? LUTHR_LUA_RUNTIME_ERR_ALLOC
                                : LUTHR_LUA_RUNTIME_ERR_ARG;
  }
  if (options != NULL) {
    callback->options = *options;
    callback->callback.policy_settings = &callback->options;
  }
  callback->scheduler = scheduler;
  check(pthread_mutex_lock(&scheduler->engine.mutex));
  scheduler->registrations++;
  check(pthread_mutex_unlock(&scheduler->engine.mutex));
  *out = callback;
  return LUTHR_LUA_RUNTIME_OK;
}

struct callback_call {
  luthr_lua_callback_invoke_fn invoke;
  void *context;
};
static void invoke_callback(lua_State *L, void *context) {
  struct callback_call *call = context;
  call->invoke((luthr_lua_state *)L, call->context);
}
/* Spread writes from persistent providers. The index is only a locality
 * hint. Collisions and nested calls share the same atomic count. */
static unsigned callback_stripe(void) {
  static unsigned next;
  static __thread unsigned stripe;
  if (!stripe)
    stripe =
        __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) % CALLBACK_STRIPES + 1;
  return stripe - 1;
}
luthr_lua_runtime_status
luthr_lua_callback_call(luthr_lua_callback *callback,
                        luthr_lua_callback_invoke_fn invoke, void *context,
                        int *lua_status, char *error, size_t error_size) {
  LuaCallbackOutcome outcome = {0};
  struct callback_call call = {invoke, context};
  luthr_lua_scheduler *scheduler;
  unsigned *entered;
  int status;
  if (callback == NULL || invoke == NULL || (error_size != 0 && error == NULL))
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  /* Protect admission itself, before reading the registration. A provider
   * probing for a free stack has neither a lease nor a growth reservation. */
  entered = &callback->entries[callback_stripe()].count;
  __atomic_fetch_add(entered, 1, __ATOMIC_ACQ_REL);
  scheduler = callback->scheduler;
  status = luaSC_callback(&scheduler->engine, &callback->callback,
                          invoke_callback, &call, error, error_size, &outcome);
  __atomic_fetch_sub(entered, 1, __ATOMIC_RELEASE);
  if (status < 0)
    return status == LUA_CB_REVOKED    ? LUTHR_LUA_RUNTIME_ERR_CLOSED
           : status == LUA_CB_CAPACITY ? LUTHR_LUA_RUNTIME_BUSY
                                       : LUTHR_LUA_RUNTIME_ERR_ARG;
  if (lua_status != NULL)
    *lua_status = outcome.lua_status;
  if (outcome.exhausted)
    return LUTHR_LUA_RUNTIME_ERR_LIMIT;
  if (outcome.stopped)
    return LUTHR_LUA_RUNTIME_CANCELLED;
  return status == LUA_OK       ? LUTHR_LUA_RUNTIME_OK
         : status == LUA_ERRMEM ? LUTHR_LUA_RUNTIME_ERR_ALLOC
                                : LUTHR_LUA_RUNTIME_ERR_RUNTIME;
}
luthr_lua_runtime_status
luthr_lua_callback_revoke(luthr_lua_callback *callback) {
  if (callback == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  luaCB_revoke(&callback->callback);
  return LUTHR_LUA_RUNTIME_OK;
}
luthr_lua_runtime_status luthr_lua_callback_free(luthr_lua_callback *callback) {
  luthr_lua_scheduler *scheduler;
  int status;
  if (callback == NULL)
    return LUTHR_LUA_RUNTIME_OK;
  /* The provider has stopped new entries. Each earlier call stays in
   * one stripe through its last access, including rejected admissions. */
  for (unsigned i = 0; i < CALLBACK_STRIPES; ++i)
    if (__atomic_load_n(&callback->entries[i].count, __ATOMIC_ACQUIRE) != 0)
      return LUTHR_LUA_RUNTIME_BUSY;
  if (luaQ_current() != NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  scheduler = callback->scheduler;
  status = luaCB_destroy(scheduler->host, &callback->callback);
  if (status != LUA_OK)
    return status == LUA_CB_PENDING ? LUTHR_LUA_RUNTIME_BUSY
                                    : LUTHR_LUA_RUNTIME_ERR_STATE;
  release(scheduler->host, callback, sizeof(*callback));
  check(pthread_mutex_lock(&scheduler->engine.mutex));
  scheduler->registrations--;
  check(pthread_mutex_unlock(&scheduler->engine.mutex));
  return LUTHR_LUA_RUNTIME_OK;
}

luthr_lua_runtime_status
luthr_lua_carrier_pin_new(luthr_lua_state *state, luthr_lua_carrier_pin **out) {
  lua_State *L = (lua_State *)state;
  luthr_lua_carrier_pin *pin;
  int status;
  if (out == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  *out = NULL;
  if (L == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  pin = allocate(L, sizeof(*pin));
  if (pin == NULL)
    return LUTHR_LUA_RUNTIME_ERR_ALLOC;
  pin->global = G(L);
  status = luaQ_pincarrier(&pin->pin);
  if (status != LUA_OK) {
    release(L, pin, sizeof(*pin));
    return LUTHR_LUA_RUNTIME_BUSY;
  }
  *out = pin;
  return LUTHR_LUA_RUNTIME_OK;
}
int luthr_lua_carrier_pin_owner(const luthr_lua_carrier_pin *pin) {
  return pin != NULL && luaQ_pinowner(&pin->pin);
}
luthr_lua_runtime_status luthr_lua_carrier_unpin(luthr_lua_state *state,
                                                 luthr_lua_carrier_pin *pin) {
  lua_State *L = (lua_State *)state;
  if (L == NULL || pin == NULL || G(L) != pin->global)
    return LUTHR_LUA_RUNTIME_ERR_ARG;
  if (luaQ_unpincarrier(&pin->pin) != LUA_OK)
    return LUTHR_LUA_RUNTIME_ERR_STATE;
  release(L, pin, sizeof(*pin));
  return LUTHR_LUA_RUNTIME_OK;
}
