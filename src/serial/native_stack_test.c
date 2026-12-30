#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <lauxlib.h>
#include <lualib.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { STACK_BUDGET = 128 * 1024, CALLER_BYTES = 32 * 1024 };

typedef struct Worker {
  int small_stack;
  uintptr_t high;
} Worker;

#define check(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

static int reenter(lua_State *state) {
  lua_State *other = lua_touserdata(state, lua_upvalueindex(1));
  const Worker *worker = lua_touserdata(state, lua_upvalueindex(2));
  uintptr_t position = (uintptr_t)&other;
  if (position < worker->high - STACK_BUDGET)
    return luaL_error(state, "reentry crossed the native stack budget");
  lua_getglobal(other, "reenter");
  int status = lua_pcall(other, 0, 0, 0);
  if (status != LUA_OK) {
    lua_pushstring(state, lua_tostring(other, -1));
    lua_pop(other, 1);
    return lua_error(state);
  }
  return 0;
}

static void register_reentry(lua_State *state, lua_State *other,
                             Worker *worker) {
  lua_pushlightuserdata(state, other);
  lua_pushlightuserdata(state, worker);
  lua_pushcclosure(state, reenter, 2);
  lua_setglobal(state, "reenter");
}

static void run_reentry(Worker *worker) {
  lua_State *state = luaL_newstate();
  lua_State *other = luaL_newstate();
  check(state && other);
  luaL_openlibs(state);
  register_reentry(state, other, worker);
  register_reentry(other, state, worker);
  const char program[] =
      "local function overflow(f) "
      "  local ok, err = pcall(f) "
      "  assert(not ok and tostring(err):find('C stack overflow', 1, true), "
      "err) "
      "end "
      "local function callback() return string.gsub('a', 'a', callback) end "
      "local function resume() "
      "  local ok, v = coroutine.resume(coroutine.create(resume)) "
      "  if not ok then error(v, 0) end "
      "end "
      "for i = 1, 2 do "
      "  overflow(callback); overflow(resume); overflow(reenter) "
      "  local ok, err = xpcall(callback, debug.traceback) "
      "  assert(not ok and err:find('C stack overflow', 1, true), err) "
      "  assert(coroutine.wrap(function() return 42 end)() == 42) "
      "end";
  int status = luaL_dostring(state, program);
  if (status != LUA_OK)
    fprintf(stderr, "%s\n", lua_tostring(state, -1));
  check(status == LUA_OK);
  lua_gc(state, LUA_GCCOLLECT);
  lua_close(other);
  lua_close(state);
}

__attribute__((noinline)) static void from_caller(Worker *worker) {
  volatile unsigned char caller[CALLER_BYTES];
  for (size_t i = 0; i < sizeof(caller); ++i)
    caller[i] = (unsigned char)i;
  run_reentry(worker);
  check(caller[0] == 0 && caller[sizeof(caller) - 1] == 255);
}

static void *run_worker(void *data) {
  Worker *worker = data;
  pthread_attr_t attributes;
  void *base;
  size_t size;
  check(pthread_getattr_np(pthread_self(), &attributes) == 0);
  check(pthread_attr_getstack(&attributes, &base, &size) == 0);
  check(pthread_attr_destroy(&attributes) == 0);
  check(!worker->small_stack || size == STACK_BUDGET);
  worker->high = (uintptr_t)base + size;
  from_caller(worker);
  return NULL;
}

int main(void) {
  for (int small = 0; small <= 1; ++small) {
    Worker worker = {small, 0};
    pthread_attr_t attributes;
    pthread_t thread;
    check(pthread_attr_init(&attributes) == 0);
    if (small)
      check(pthread_attr_setstacksize(&attributes, STACK_BUDGET) == 0);
    check(pthread_create(&thread, &attributes, run_worker, &worker) == 0);
    check(pthread_attr_destroy(&attributes) == 0);
    check(pthread_join(thread, NULL) == 0);
  }
}
