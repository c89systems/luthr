#include "private/runtime_fixture.h"
#include <lauxlib.h>
#include <lstate.h>
#include <lualib.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  lua_State *caller;
  int armed, entered, release, status, results, finalized;
  const char *mode;
};
static struct fixture *active;
int __real_luaX_joinpair(lua_State *, lua_State *);
int __wrap_luaX_joinpair(lua_State *state, lua_State *thread) {
  struct fixture *test = active;
  LuaWorldScope suspended = {0};
  require(pthread_mutex_lock(&test->mutex) == 0);
  if (test->armed && state == test->caller) {
    test->armed = 0;
    require(thread != NULL && thread->native_depth == 0);
    require(state->native_depth != 0 && state->world_depth == 0);
    require(pthread_mutex_unlock(&test->mutex) == 0);
    /* The wrapper has rooted its snapshot. Pause before entering that
     * target so the peer can replace the capture and collect. */
    suspended = luaW_suspendapi();
    require(pthread_mutex_lock(&test->mutex) == 0);
    test->entered = 1;
    require(pthread_cond_broadcast(&test->changed) == 0);
    while (!test->release)
      require(pthread_cond_wait(&test->changed, &test->mutex) == 0);
  }
  require(pthread_mutex_unlock(&test->mutex) == 0);
  luaW_restoreapi(suspended);
  return __real_luaX_joinpair(state, thread);
}
static int finalize(lua_State *state) {
  unsigned *token = lua_touserdata(state, 1);
  require(token != NULL && *token == 12345);
  *token = 0;
  active->finalized++;
  return 0;
}
static void *invoke(void *context) {
  struct fixture *test = context;
  test->status = lua_resume(test->caller, NULL, 0, &test->results);
  return NULL;
}
static void *run(void *context) {
  struct fixture *test = context;
  lua_State *replacement;
  pthread_t caller;
  unsigned *token;
  struct test_runtime vm = open_test_runtime(test->mode, NULL, 10000);
  lua_State *state = vm.state;
  if (strstr(test->mode, "generational") != NULL)
    (void)lua_gc(state, LUA_GCGEN);
  token = lua_newuserdatauv(state, sizeof(*token), 0);
  *token = 12345;
  lua_newtable(state);
  lua_pushcfunction(state, finalize);
  lua_setfield(state, -2, "__gc");
  lua_setmetatable(state, -2);
  require(luaL_loadstring(
              state, "local token=...; wrapped=coroutine.wrap(function(value) "
                     "return token,value+42 end)") == LUA_OK);
  lua_pushvalue(state, -2);
  require(lua_pcall(state, 1, 0, 0) == LUA_OK);
  lua_settop(state, 0);
  test->caller = lua_newthread(state);
  require(luaL_loadstring(test->caller, "return wrapped(8)") == LUA_OK);
  test->armed = 1;
  require(pthread_create(&caller, NULL, invoke, test) == 0);
  require(pthread_mutex_lock(&test->mutex) == 0);
  while (!test->entered)
    require(pthread_cond_wait(&test->changed, &test->mutex) == 0);
  require(pthread_mutex_unlock(&test->mutex) == 0);
  /* Replace the only original owner before the child's first API entry.
     Merely retaining it after resume starts would miss this lifetime gap. */
  lua_getglobal(state, "wrapped");
  replacement = lua_newthread(state);
  require(luaL_loadstring(replacement, "return -1") == LUA_OK);
  require(lua_setupvalue(state, -2, 1) != NULL);
  lua_pop(state, 1);
  (void)lua_gc(state, LUA_GCCOLLECT);
  (void)lua_gc(state, LUA_GCCOLLECT);
  require(test->finalized == 0);
  require(pthread_mutex_lock(&test->mutex) == 0);
  test->release = 1;
  require(pthread_cond_broadcast(&test->changed) == 0);
  require(pthread_mutex_unlock(&test->mutex) == 0);
  require(pthread_join(caller, NULL) == 0);
  require(test->status == LUA_OK && test->results == 2);
  require(lua_touserdata(test->caller, -2) == token &&
          lua_tointeger(test->caller, -1) == 50 && *token == 12345);
  lua_settop(test->caller, 0);
  lua_pushnil(state);
  lua_setglobal(state, "wrapped");
  (void)lua_gc(state, LUA_GCCOLLECT);
  (void)lua_gc(state, LUA_GCCOLLECT);
  require(test->finalized == 1);
  require(luaL_loadstring(
              state,
              "local f=coroutine.wrap(function() return 1 end); "
              "debug.setupvalue(f,1,{}); local ok=pcall(f); assert(not ok); "
              "assert(coroutine.wrap(function() return 42 end)()==42)") ==
          LUA_OK);
  require(lua_pcall(state, 0, 0, 0) == LUA_OK);
  close_test_runtime(vm);
  require(test->finalized == 1);
  return NULL;
}
int main(int argc, char **argv) {
  struct fixture *test = calloc(1, sizeof(*test));
  pthread_t worker;
  require(test != NULL && argc == 2);
  active = test;
  test->mode = argv[1];
  require(pthread_mutex_init(&test->mutex, NULL) == 0);
  require(pthread_cond_init(&test->changed, NULL) == 0);
  require(pthread_create(&worker, NULL, run, test) == 0);
  require(pthread_join(worker, NULL) == 0);
  require(pthread_cond_destroy(&test->changed) == 0);
  require(pthread_mutex_destroy(&test->mutex) == 0);
  free(test);
  return 0;
}
