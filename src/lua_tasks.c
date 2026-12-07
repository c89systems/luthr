#define _POSIX_C_SOURCE 200809L
#include "lua_tasks.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>

#include <lauxlib.h>
#include <luthr/tasks.h>

struct job {
  lua_State *thread;
  luthr_lua_task *task;
};

/* Protect a snapshot's scheduler borrow until the main thread clears it. */
static pthread_mutex_t active_mutex = PTHREAD_MUTEX_INITIALIZER;
static luthr_lua_scheduler *active;
static sig_atomic_t running;

static void publish_scheduler(luthr_lua_scheduler *scheduler) {
  if (pthread_mutex_lock(&active_mutex) != 0)
    abort();
  active = scheduler;
  if (pthread_mutex_unlock(&active_mutex) != 0)
    abort();
}

int luthr_cli_tasks_running(void) {
  return __atomic_load_n(&running, __ATOMIC_RELAXED);
}

static void check_interrupt(lua_State *L) {
  if (luthr_cli_take_interrupt(&luthr_cli_interrupt)) {
    if (lua_gethook(L) == luthr_cli_interrupt.hook)
      lua_sethook(L, NULL, 0, 0);
    luaL_error(L, "interrupted!");
  }
}

static luthr_lua_runtime_status retire(luthr_lua_task *task, lua_State *L) {
  luthr_lua_task_result result;
  luthr_lua_runtime_status status = luthr_lua_task_collect(task, L, &result);
  if (status != LUTHR_LUA_RUNTIME_OK && L != NULL) {
    /* A receiver stack allocation can fail. The outcome still needs disposal.
     */
    if (luthr_lua_task_collect(task, NULL, &result) != LUTHR_LUA_RUNTIME_OK)
      abort();
  } else if (status != LUTHR_LUA_RUNTIME_OK)
    abort();
  if (luthr_lua_task_free(task) != LUTHR_LUA_RUNTIME_OK)
    abort();
  return status;
}

static int run(lua_State *L) {
  luthr_lua_scheduler_config config = {0};
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *failed = NULL;
  luthr_lua_runtime_status status;
  struct pollfd completion;
  struct job *jobs;
  lua_Integer workers, count;
  size_t pending;
  int has_task_error, exit_status;
  int main = lua_pushthread(L);
  lua_pop(L, 1);
  luaL_argcheck(L, main, 1, "run must be called on the main Lua thread");
  luaL_checktype(L, 1, LUA_TTABLE);
  workers = luaL_optinteger(L, 2, 0);
  luaL_argcheck(L, workers >= 0 && workers <= UINT_MAX / 2, 2,
                "invalid worker count");
  count = lua_rawlen(L, 1);
  luaL_argcheck(L,
                count > 0 && count <= INT_MAX &&
                    (lua_Unsigned)count <= (size_t)-1 / sizeof(*jobs),
                1, "expected a nonempty array of functions");
  jobs = lua_newuserdatauv(L, (size_t)count * sizeof(*jobs), 0);
  lua_createtable(L, (int)count, 0);
  /* Do all throwing stack preparation before admitting the first task. */
  for (lua_Integer i = 0; i < count; i++) {
    lua_State *thread = lua_newthread(L);
    lua_rawseti(L, -2, i + 1);
    lua_rawgeti(L, 1, i + 1);
    luaL_argcheck(L, lua_isfunction(L, -1), 1,
                  "expected an array of functions");
    lua_xmove(L, thread, 1);
    jobs[i] = (struct job){thread, NULL};
  }

  config.parallelism = (unsigned)workers;
  __atomic_store_n(&running, 1, __ATOMIC_RELAXED);
  status = luthr_lua_scheduler_new(L, &config, &scheduler);
  if (status != LUTHR_LUA_RUNTIME_OK) {
    __atomic_store_n(&running, 0, __ATOMIC_RELAXED);
    check_interrupt(L);
    return luaL_error(L, "luthr scheduler: %s",
                      luthr_lua_runtime_status_string(status));
  }
  luthr_cli_group_exit_status(L, NULL);
  publish_scheduler(scheduler);
  completion = (struct pollfd){luthr_lua_scheduler_fd(scheduler), POLLIN, 0};
  pending = 0;
  for (lua_Integer i = 0;
       i < count && status == LUTHR_LUA_RUNTIME_OK &&
       !__atomic_load_n(&luthr_cli_interrupt.requested, __ATOMIC_RELAXED);
       i++) {
    failed = luthr_cli_group_failure(scheduler);
    if (failed != NULL)
      break;
    status = luthr_lua_task_submit(scheduler, jobs[i].thread, 0, NULL,
                                   &jobs[i].task);
    if (status == LUTHR_LUA_RUNTIME_CANCELLED) {
      failed = luthr_cli_group_failure(scheduler);
      if (failed == NULL)
        abort();
      status = LUTHR_LUA_RUNTIME_OK;
      break;
    }
    if (status == LUTHR_LUA_RUNTIME_OK)
      pending++;
  }
  while (pending != 0 && status == LUTHR_LUA_RUNTIME_OK && failed == NULL &&
         !__atomic_load_n(&luthr_cli_interrupt.requested, __ATOMIC_RELAXED)) {
    failed = luthr_cli_group_failure(scheduler);
    if (failed != NULL)
      break;
    for (lua_Integer i = 0; i < count; i++) {
      luthr_lua_task_result result;
      if (jobs[i].task == NULL)
        continue;
      status = luthr_lua_task_poll(jobs[i].task, &result);
      if (status == LUTHR_LUA_RUNTIME_PENDING) {
        status = LUTHR_LUA_RUNTIME_OK;
        continue;
      }
      if (status != LUTHR_LUA_RUNTIME_OK)
        break;
      if (result.status != LUTHR_LUA_RUNTIME_OK) {
        failed = luthr_cli_group_failure(scheduler);
        if (failed == NULL)
          failed = jobs[i].task;
        break;
      }
      retire(jobs[i].task, NULL);
      jobs[i].task = NULL;
      pending--;
    }
    if (pending != 0 && status == LUTHR_LUA_RUNTIME_OK && failed == NULL) {
      /* SIGINT can arrive on a worker, so periodically check its flag. */
      int ready = poll(&completion, 1, 50);
      if (ready > 0)
        status = luthr_lua_scheduler_drain(scheduler);
      else if (ready < 0 && errno != EINTR)
        status = LUTHR_LUA_RUNTIME_ERR_RUNTIME;
    }
  }

  for (lua_Integer i = 0; i < count; i++)
    if (jobs[i].task != NULL && jobs[i].task != failed)
      luthr_lua_task_cancel(jobs[i].task);
  for (lua_Integer i = 0; i < count; i++) {
    luthr_lua_task_result result;
    if (jobs[i].task != NULL && jobs[i].task != failed) {
      if (luthr_lua_task_wait(jobs[i].task, -1, &result) !=
          LUTHR_LUA_RUNTIME_OK)
        abort();
      retire(jobs[i].task, NULL);
    }
  }
  has_task_error = failed != NULL;
  if (has_task_error) {
    luthr_lua_task_result result;
    /* Peers have finished cleanup. Release any wait still held by the
     * failing task without replacing its pending error. */
    luthr_lua_task_cancel(failed);
    if (luthr_lua_task_wait(failed, -1, &result) != LUTHR_LUA_RUNTIME_OK)
      abort();
    status = retire(failed, L);
  }
  publish_scheduler(NULL);
  if (luthr_lua_scheduler_free(scheduler) != LUTHR_LUA_RUNTIME_OK &&
      luthr_lua_scheduler_release_to_vm(scheduler) != LUTHR_LUA_RUNTIME_OK)
    abort();
  __atomic_store_n(&running, 0, __ATOMIC_RELAXED);
  if (luthr_cli_group_exit_status(L, &exit_status)) {
    lua_close(L);
    exit(exit_status);
  }
  check_interrupt(L);
  if (status != LUTHR_LUA_RUNTIME_OK)
    return luaL_error(L, "luthr tasks: %s",
                      luthr_lua_runtime_status_string(status));
  if (has_task_error)
    return lua_error(L);
  return 0;
}

static int pipe_new(lua_State *L) {
  lua_Integer capacity = luaL_optinteger(L, 1, 1);
  luaL_argcheck(L, capacity >= 1 && capacity <= 64, 1,
                "expected 1 to 64 chunks");
  luthr_lua_pipe_new(L, (unsigned)capacity);
  return 1;
}

static int sleep_ms(lua_State *L) {
  lua_Integer ms = luaL_checkinteger(L, 1);
  struct timespec delay;
  luaL_argcheck(L, ms >= 0 && ms <= 1000, 1, "expected 0 to 1000 milliseconds");
  delay = (struct timespec){ms / 1000, (ms % 1000) * 1000000};
  while (nanosleep(&delay, &delay) != 0) {
    if (errno != EINTR)
      return luaL_error(L, "luthr sleep failed");
    if (__atomic_load_n(&luthr_cli_interrupt.requested, __ATOMIC_RELAXED))
      break;
  }
  return 0;
}

static int workers(lua_State *L) {
  luthr_lua_scheduler_stats stats = {0};
  if (pthread_mutex_lock(&active_mutex) != 0)
    abort();
  if (active != NULL)
    luthr_lua_scheduler_snapshot(active, &stats);
  if (pthread_mutex_unlock(&active_mutex) != 0)
    abort();
  lua_pushinteger(L, stats.parallelism);
  lua_pushinteger(L, stats.running);
  return 2;
}

static int open_tasks(lua_State *L) {
  static const luaL_Reg functions[] = {{"run", run},
                                       {"pipe", pipe_new},
                                       {"sleep", sleep_ms},
                                       {"workers", workers},
                                       {NULL, NULL}};
  lua_pushvalue(L, lua_upvalueindex(1));
  lua_call(L, 0, 1);
  luaL_setfuncs(L, functions, 0);
  return 1;
}

void luthr_cli_preload_tasks(lua_State *L) {
  luaL_getsubtable(L, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);
  lua_getfield(L, -1, "luthr.tasks");
  lua_pushcclosure(L, open_tasks, 1);
  lua_setfield(L, -2, "luthr.tasks");
  lua_pop(L, 1);
}
