/* Compile the same host contract against each installed API. */
#ifdef LUTHR_TEST_WORKER_STACK
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../worker_stack.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef USE_FACADE
#include <luthr/lua.h>
typedef luthr_lua_state State;
typedef luthr_lua_debug Debug;
#define api(name) luthr_lua_##name
#define aux(name) luthr_lua_l_##name
#define code(name) LUTHR_LUA_##name
#define zero_key luthr_lua_integer_make(0, 0)
#else
#ifdef __cplusplus
#include <lua.hpp>
#else
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#endif
typedef lua_State State;
typedef lua_Debug Debug;
#define api(name) lua_##name
#define aux(name) luaL_##name
#define code(name) LUA_##name
#define zero_key 0
#endif

#define check(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);               \
      abort();                                                                 \
    }                                                                          \
  } while (0)
#define HEAP_LIMIT (4UL * 1024 * 1024)

struct budget {
  size_t live;
  unsigned rejected;
};

static void run_host(void);

#ifdef __cplusplus
extern "C" {
#endif

#ifdef LUTHR_TEST_WORKER_STACK
static void *worker_host(void *unused) {
  void *base;
  (void)unused;
  check(worker_stack_matches(WORKER_STACK_BYTES, &base));
  run_host();
  return NULL;
}
#endif

static void *bounded_alloc(void *user, void *ptr, size_t old, size_t size) {
  struct budget *budget = (struct budget *)user;
  void *next;
  if (!ptr)
    old = 0; /* Lua can pass an object tag for a new allocation. */
  check(old <= budget->live);
  if (!size) {
    budget->live -= old;
    free(ptr);
    return NULL;
  }
  if (size > HEAP_LIMIT - (budget->live - old)) {
    budget->rejected++;
    return NULL;
  }
  next = realloc(ptr, size);
  if (next)
    budget->live = budget->live - old + size;
  return next;
}

static int oversized(State *L) {
  api(newuserdatauv)(L, HEAP_LIMIT + 1, 0);
  return 1;
}

static void interrupt(State *L, Debug *record) {
  check(record->event == code(HOOKCOUNT));
  api(sethook)(L, NULL, 0, 0);
  aux(error)(L, "host instruction limit");
}

static int read_path(State *L) {
  const char *path;
  api(rawgeti)(L, 1, zero_key);
  path = (const char *)api(touserdata)(L, -1);
  check(path != NULL);
  api(pushstring)(L, path);
  return 1;
}

static void push_fetch(State *L) {
  char *data;
  api(newtable)(L);
  data = (char *)api(newuserdatauv)(L, sizeof("/42"), 0);
  memcpy(data, "/42", sizeof("/42"));
  api(rawseti)(L, -2, zero_key);
  aux(setmetatable)(L, "host.fetch");
}

static int lazy_fetch(State *L) {
  check(strcmp(aux(checkstring)(L, 2), "fetch") == 0);
  push_fetch(L);
  api(pushvalue)(L, -1);
  api(setfield)(L, 1, "fetch");
  return 1;
}

#ifdef __cplusplus
}
#endif

static void check_hosts(void) {
#ifdef LUTHR_TEST_WORKER_STACK
  pthread_t worker;
#endif
  run_host();
#ifdef LUTHR_TEST_WORKER_STACK
  check(!pthread_create(&worker, NULL, worker_host, NULL));
  check(!pthread_join(worker, NULL));
#endif
}

static void exercise(State *L, struct budget *budget) {
  unsigned i;
  int defaults = 0;
  check(L != NULL);
  aux(openlibs)(L);
  check(!budget->rejected);

  /* The checker can itself be a macro. Evaluate defaults only on demand. */
  api(pushliteral)(L, "present");
  api(pushnil)(L);
  check(!strcmp(aux(opt)(L, aux(checkstring), 1, (++defaults, "unused")),
                "present"));
  check(defaults == 0);
  check(!strcmp(aux(opt)(L, aux(checkstring), 2, (++defaults, "nil")), "nil"));
  check(!strcmp(aux(opt)(L, aux(checkstring), 3, (++defaults, "absent")),
                "absent"));
  check(defaults == 2);
  api(pop)(L, 2);

  api(pushcfunction)(L, oversized);
  check(api(pcall)(L, 0, 0, 0) == code(ERRMEM));
  check(budget->rejected && api(gettop)(L) == 1);
  api(pop)(L, 1);

  check(aux(loadstring)(L, "while true do end") == code(OK));
  api(sethook)(L, interrupt, code(MASKCOUNT), 100);
  check(api(pcall)(L, 0, 0, 0) == code(ERRRUN));
  check(strstr(api(tostring)(L, -1), "host instruction limit") != NULL);
  api(pop)(L, 1);

  check(aux(newmetatable)(L, "host.fetch"));
  api(pushcfunction)(L, read_path);
  api(setfield)(L, -2, "path");
  api(pushvalue)(L, -1);
  api(setfield)(L, -2, "__index");
  api(pop)(L, 1);
  check(aux(newmetatable)(L, "host.transaction"));
  api(pushcfunction)(L, lazy_fetch);
  api(setfield)(L, -2, "__index");
  api(pop)(L, 1);

  for (i = 0; i < 64; i++) {
    State *co = api(newthread)(L);
    int ref = aux(ref)(L, code(REGISTRYINDEX));
    int n = 0;
    check(aux(loadstring)(
              co, "local txn = ...; local self = coroutine.running(); "
                  "coroutine.yield(txn.fetch:path()); collectgarbage(); "
                  "assert(rawget(txn, 'fetch')); "
                  "assert(self == coroutine.running() and self ~= previous); "
                  "previous = self; return txn.fetch:path()") == code(OK));
    api(newtable)(co);
    if (i % 2)
      aux(setmetatable)(co, "host.transaction");
    else {
      api(pushstring)(co, "fetch");
      push_fetch(co);
      api(rawset)(co, -3);
    }
    check(api(resume)(co, L, 1, &n) == code(YIELD));
    check(n == 1 && strcmp(api(tostring)(co, -1), "/42") == 0);
    api(pop)(co, 1);
    check(api(resume)(co, L, 0, &n) == code(OK));
    check(n == 1 && strcmp(api(tostring)(co, -1), "/42") == 0);
    api(pop)(co, 1);
    aux(unref)(L, code(REGISTRYINDEX), ref);
    check(api(gettop)(L) == 0);
  }
}
