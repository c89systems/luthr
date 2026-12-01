#include <lauxlib.h>
#include <lua.h>
#include <luthr/tasks.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>

static int context_value;

typedef struct StackProbe {
  lua_State *state;
  unsigned ready;
  unsigned done;
  int failed;
} StackProbe;

static int native_binding(lua_State *L) {
  if (luthr_lua_task_context(L) != &context_value)
    return luaL_error(L, "task context was not inherited by native binding");
  lua_pushinteger(L, luaL_checkinteger(L, 1) + 1);
  return 1;
}

static void *observe_stack(void *data) {
  StackProbe *probe = data;
  lua_State *L = probe->state;
  unsigned i;
  __atomic_store_n(&probe->ready, 1, __ATOMIC_RELEASE);
  for (i = 0; i < 1024; ++i) {
    if (lua_tocfunction(L, 2) != native_binding ||
        (i % 16 == 0 && lua_gc(L, LUA_GCCOLLECT) != 0)) {
      probe->failed = 1;
      break;
    }
  }
  __atomic_store_n(&probe->done, 1, __ATOMIC_RELEASE);
  return NULL;
}

static int exercise_stack(lua_State *L) {
  StackProbe probe = {L, 0, 0, 0};
  pthread_t observer;
  unsigned i = 0;
  int failed = 0;
  if (pthread_create(&observer, NULL, observe_stack, &probe) != 0)
    return luaL_error(L, "could not start stack observer");
  while (!__atomic_load_n(&probe.ready, __ATOMIC_ACQUIRE))
    sched_yield();
  do {
    if (lua_gettop(L) != 2)
      failed = 1;
    lua_pushvalue(L, 2);
    if (lua_gettop(L) != 3 || lua_tocfunction(L, -1) != native_binding)
      failed = 1;
    lua_pop(L, 1);
  } while (++i < 1024 || !__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE));
  if (pthread_join(observer, NULL) != 0 || failed || probe.failed)
    return luaL_error(L, "concurrent stack observation failed");
  return native_binding(L);
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *task;
  luthr_lua_task_result result;
  luthr_lua_scheduler_config config = {0};
  luthr_lua_task_options options = {0};
  const unsigned char source[] = "return native_binding(41, stack_marker)";
  lua_CFunction binding = native_binding;
  if (L == NULL)
    return 1;
  if (argc == 2) {
    binding = exercise_stack;
    if (strcmp(argv[1], "generational") == 0)
      lua_gc(L, LUA_GCGEN);
    else if (strcmp(argv[1], "incremental") != 0) {
      lua_close(L);
      return 7;
    }
  }
  config.parallelism = 1;
  config.native_limit = 1;
  config.carrier_limit = 2;
  options.context = &context_value;
  lua_pushcfunction(L, native_binding);
  lua_setglobal(L, "stack_marker");
  lua_pushcfunction(L, binding);
  lua_setglobal(L, "native_binding");
  if (luthr_lua_scheduler_new(L, &config, &scheduler) != LUTHR_LUA_RUNTIME_OK)
    return 2;
  if (luthr_lua_task_submit_buffer(scheduler, source, sizeof(source) - 1,
                                   "=native-sdk", &options,
                                   &task) != LUTHR_LUA_RUNTIME_OK)
    return 3;
  if (luthr_lua_task_wait(task, 5000, &result) != LUTHR_LUA_RUNTIME_OK ||
      result.status != LUTHR_LUA_RUNTIME_OK || result.result_count != 1)
    return 4;
  if (luthr_lua_task_collect(task, L, &result) != LUTHR_LUA_RUNTIME_OK ||
      lua_gettop(L) != 1 || lua_tointeger(L, -1) != 42)
    return 5;
  if (luthr_lua_task_free(task) != LUTHR_LUA_RUNTIME_OK ||
      luthr_lua_scheduler_free(scheduler) != LUTHR_LUA_RUNTIME_OK)
    return 6;
  lua_close(L);
  puts("native Lua headers and task SDK: passed");
  return 0;
}
