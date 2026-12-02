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
  lua_settop(L, 2);
  __atomic_store_n(&probe->ready, 1, __ATOMIC_RELEASE);
  for (i = 0; i < 1024; ++i) {
    int depth = lua_gettop(L);
    if ((depth != 2 && depth != 3) || lua_tocfunction(L, 2) != native_binding ||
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
    lua_settop(L, 2);
    if (lua_gettop(L) != 2)
      failed = 1;
    lua_pushvalue(L, 2);
    if (lua_gettop(L) != 3 || lua_tocfunction(L, -1) != native_binding)
      failed = 1;
    lua_settop(L, 2);
  } while (++i < 1024 || !__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE));
  if (pthread_join(observer, NULL) != 0 || failed || probe.failed)
    return luaL_error(L, "concurrent stack observation failed");
  return native_binding(L);
}

static void *append_result_probe(void *data) {
  lua_pushinteger(data, 42);
  return NULL;
}

static int exercise_result(lua_State *L) {
  const char expected[] =
      "a long immutable string returned from a Lua callback";
  unsigned i;
  for (i = 0; i < 256; ++i) {
    size_t size;
    const char *result;
    lua_pushvalue(L, 1);
    lua_pushboolean(L, (i & 3) != 0);
    lua_call(L, 1, 1);
    if ((i & 3) == 0) {
      if (!lua_isnil(L, -1))
        return luaL_error(L, "expected nil callback result");
    } else {
      if ((i & 15) == 1)
        lua_gc(L, LUA_GCCOLLECT);
      if (lua_type(L, -1) != LUA_TSTRING)
        return luaL_error(L, "expected string callback result");
      result = lua_tolstring(L, -1, &size);
      if (result == NULL || size != sizeof(expected) - 1 ||
          memcmp(result, expected, size) != 0)
        return luaL_error(L, "invalid string callback result");
    }
    if (i == 255) {
      pthread_t writer;
      if (pthread_create(&writer, NULL, append_result_probe, L) != 0 ||
          pthread_join(writer, NULL) != 0)
        return luaL_error(L, "could not run foreign stack writer");
    } else {
      lua_pushinteger(L, 42);
    }
    if (lua_type(L, -1) != LUA_TNUMBER || lua_tointeger(L, -1) != 42)
      return luaL_error(L, "appending left a stale callback observation");
    lua_pop(L, 2);
    if (lua_type(L, -1) != LUA_TFUNCTION || lua_gettop(L) != 1)
      return luaL_error(L, "popping left a stale callback observation");
  }
  return 0;
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *task;
  luthr_lua_task_result result;
  luthr_lua_scheduler_config config = {0};
  luthr_lua_task_options options = {0};
  const unsigned char source[] =
      "if exercise_result then "
      "local text = 'a long immutable string returned from a Lua callback'; "
      "exercise_result(function(present) if present then return text end end) "
      "end; return native_binding(41, stack_marker)";
  lua_CFunction binding = native_binding;
  if (L == NULL)
    return 1;
  if (argc == 2) {
    binding = exercise_stack;
    lua_pushcfunction(L, exercise_result);
    lua_setglobal(L, "exercise_result");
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
