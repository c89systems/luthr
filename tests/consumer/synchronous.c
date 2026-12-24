/* A host owns stream state. Its synchronous Lua entry can outlive a stream. */
#define _GNU_SOURCE
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#include <luthr/tasks.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef LUTHR_TEST_WORKER_STACK
#include "../worker_stack.h"
#endif

#define check(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "synchronous:%d: %s\n", __LINE__, #c);                   \
      abort();                                                                 \
    }                                                                          \
  } while (0)

struct barrier {
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  unsigned arrivals;
};

struct provider {
  luthr_lua_callback *callback;
  lua_State *stack, *first;
  struct barrier *barrier;
  int id, shared;
};

struct stream {
  struct provider *owner;
  int key, expired;
  const char *action;
  uint64_t start, used, limit;
};

static uint64_t cpu_time(void) {
  struct timespec now;
  check(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now));
  return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static struct stream *current(lua_State *L) {
  struct stream *s;
  memcpy(&s, lua_getextraspace(L), sizeof(s));
  check(s && s->owner->stack == L);
  return s;
}

static int key(lua_State *L) {
  lua_pushinteger(L, current(L)->key);
  return 1;
}

static void deadline(lua_State *L, lua_Debug *ar) {
  struct stream *s = current(L);
  check(ar->event == LUA_HOOKCOUNT);
  if (s->limit && s->used + (cpu_time() - s->start) >= s->limit) {
    s->expired = 1;
    luaL_error(L, "stream CPU limit");
  }
}

static void rendezvous(struct provider *p) {
  struct barrier *b = p->barrier;
  check(!pthread_mutex_lock(&b->mutex));
  /* Each consecutive pair completes a round. A fast provider can enter
   * the next round before the previous waiter reacquires the mutex. */
  unsigned arrival = ++b->arrivals;
  if (arrival % 2 == 0)
    check(!pthread_cond_broadcast(&b->changed));
  else
    while (b->arrivals == arrival)
      check(!pthread_cond_wait(&b->changed, &b->mutex));
  check(!pthread_mutex_unlock(&b->mutex));
}

static void invoke(lua_State *L, void *data) {
  struct stream *s = data;
  struct provider *p = s->owner;
  struct stream *empty = NULL;
  int status;
  check(!lua_gethook(L));
  check(!memcmp(lua_getextraspace(L), &empty, sizeof(empty)));
  if (!p->first) {
    p->first = L;
    rendezvous(p); /* Both providers must be inside the protected boundary. */
  }
  check(p->shared || p->first == L);
  p->stack = L;
  lua_pushstring(L, s->action);
  lua_pushinteger(L, p->id);
  memcpy(lua_getextraspace(L), &s, sizeof(s));
  s->start = cpu_time();
  lua_sethook(L, deadline, LUA_MASKCOUNT, 128);
  status = lua_pcall(L, 2, 1, 0);
  lua_sethook(L, NULL, 0, 0);
  s->used += cpu_time() - s->start;
  memcpy(lua_getextraspace(L), &empty, sizeof(empty));
  if (status != LUA_OK)
    lua_error(L);
  check(lua_isinteger(L, -1) && lua_tointeger(L, -1) == s->key);
}

static void serve(struct stream *s, const char *action, const char *failure) {
  char error[128];
  int status;
  s->action = action;
  luthr_lua_runtime_status result = luthr_lua_callback_call(
      s->owner->callback, invoke, s, &status, error, sizeof(error));
  if (failure) {
    check(result == LUTHR_LUA_RUNTIME_ERR_RUNTIME && status == LUA_ERRRUN);
    check(strstr(error, failure));
  } else {
    check(result == LUTHR_LUA_RUNTIME_OK && status == LUA_OK && !error[0]);
  }
}

static void *run(void *data) {
  struct provider *p = data;
  struct stream first = {.owner = p, .key = 100 + p->id};
  struct stream next = {.owner = p, .key = 200 + p->id};
#ifdef LUTHR_TEST_WORKER_STACK
  void *base;
  check(worker_stack_matches(WORKER_STACK_BYTES, &base));
#endif
  serve(&first, "publish", NULL);
  rendezvous(p);
  serve(&first, "read", NULL);
  serve(&first, "error", "rejected");
  serve(&first, "yield", "yield");
  /* Keep the same stream's accumulated charge across calls. */
  first.limit = first.used + 1000000;
  serve(&first, "loop", "stream CPU limit");
  check(first.expired && first.used >= first.limit);
  serve(&next, "read", NULL);
  check(!next.expired);
  return NULL;
}

static void run_host(int shared) {
  lua_State *L = luaL_newstate();
  struct stream *empty = NULL;
  luthr_lua_scheduler_config config = {0};
  luthr_lua_scheduler *scheduler;
  struct provider providers[2] = {0};
  struct barrier barrier = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER,
                            0};
  pthread_t threads[2];
  check(L && sizeof(empty) <= LUA_EXTRASPACE);
  memcpy(lua_getextraspace(L), &empty, sizeof(empty));
  luaL_openlibs(L);
  lua_register(L, "key", key);
  check(luaL_dostring(L, "local shared = {}; return function(action, id) "
                         " if action == 'publish' then shared[id] = key() "
                         " elseif action == 'loop' then while true do end "
                         " elseif action == 'error' then error('rejected') "
                         " elseif action == 'yield' then coroutine.yield() "
                         " else assert(shared[3-id] == 103-id) end "
                         " return key() end") == LUA_OK);
  config.callback_limit = 2;
  check(luthr_lua_scheduler_new(L, &config, &scheduler) ==
        LUTHR_LUA_RUNTIME_OK);
  for (int i = 0; i < 2; i++) {
    providers[i].id = i + 1;
    providers[i].barrier = &barrier;
    providers[i].shared = shared;
    if (shared && i)
      providers[i].callback = providers[0].callback;
    else
      check(luthr_lua_callback_new(scheduler, L, shared ? 2 : 1, NULL,
                                   &providers[i].callback) ==
            LUTHR_LUA_RUNTIME_OK);
  }
  lua_pop(L, 1);
  for (int i = 0; i < 2; i++)
    check(!pthread_create(&threads[i], NULL, run, &providers[i]));
  for (int i = 0; i < 2; i++)
    check(!pthread_join(threads[i], NULL));
  check(providers[0].first != providers[1].first);
  check(!pthread_cond_destroy(&barrier.changed));
  check(!pthread_mutex_destroy(&barrier.mutex));
  for (int i = 0; i < (shared ? 1 : 2); i++) {
    check(luthr_lua_callback_revoke(providers[i].callback) ==
          LUTHR_LUA_RUNTIME_OK);
    check(luthr_lua_callback_free(providers[i].callback) ==
          LUTHR_LUA_RUNTIME_OK);
  }
  check(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
  lua_close(L);
}

int main(void) {
  run_host(0);
  run_host(1);
  return 0;
}
