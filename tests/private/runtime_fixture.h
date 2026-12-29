#ifndef LUTHR_TEST_RUNTIME_FIXTURE_H
#define LUTHR_TEST_RUNTIME_FIXTURE_H

#include "moving_allocator.h"
#include "require.h"
#include <lauxlib.h>
#include <lualib.h>
#include <luthr/lua_runtime.h>
#include <string.h>

struct test_runtime {
  lua_State *state;
  luthr_lua_runtime *owner; /* NULL for a directly owned Lua state. */
};

static struct test_runtime open_test_runtime(const char *mode,
                                             struct moving_allocator *alloc,
                                             int instruction_limit) {
  struct test_runtime vm = {0};
  if (strstr(mode, "facade")) {
    luthr_lua_runtime_allocator_config config = {0};
    if (alloc)
      config = moving_config(alloc);
    require(luthr_lua_runtime_new_with_allocator(&vm.owner, &config) ==
            LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_runtime_openlibs(vm.owner) == LUTHR_LUA_RUNTIME_OK);
    if (instruction_limit)
      require(luthr_lua_runtime_set_instruction_limit(
                  vm.owner, instruction_limit) == LUTHR_LUA_RUNTIME_OK);
    vm.state = luthr_lua_runtime_state(vm.owner);
    require(vm.state != NULL);
  } else {
    vm.state = alloc ? lua_newstate(moving_realloc, alloc, 0) : luaL_newstate();
    require(vm.state != NULL);
    luaL_openlibs(vm.state);
  }
  require(lua_gettop(vm.state) == 0);
  return vm;
}

static void close_test_runtime(struct test_runtime vm) {
  if (vm.owner)
    luthr_lua_runtime_free(vm.owner);
  else
    lua_close(vm.state);
}

static inline void test_execute(lua_State *state, const char *source,
                                const char *file, int line) {
  int status = luaL_loadstring(state, source);
  if (status == LUA_OK)
    status = lua_pcall(state, 0, 0, 0);
  if (status != LUA_OK) {
    const char *message = lua_tostring(state, -1);
    fprintf(stderr, "%s:%d: Lua error %d: %s\n", file, line, status,
            message ? message : luaL_typename(state, -1));
    abort();
  }
}

#define execute(state, source)                                                 \
  test_execute((state), (source), __FILE__, __LINE__)

#endif
