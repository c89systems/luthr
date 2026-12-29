#include "private/moving_allocator.h"
#include "private/require.h"

#include <errno.h>
#include <lauxlib.h>
#include <lua.h>
#include <pthread.h>
#include <string.h>

struct resource {
  unsigned attempts, fail_at, live;
};
static struct resource mutexes, conditions;

int __real_pthread_mutex_init(pthread_mutex_t *, const pthread_mutexattr_t *);
int __real_pthread_cond_init(pthread_cond_t *, const pthread_condattr_t *);
int __real_pthread_mutex_destroy(pthread_mutex_t *);
int __real_pthread_cond_destroy(pthread_cond_t *);

int __wrap_pthread_mutex_init(pthread_mutex_t *mutex,
                              const pthread_mutexattr_t *attributes) {
  if (++mutexes.attempts == mutexes.fail_at)
    return EAGAIN;
  int status = __real_pthread_mutex_init(mutex, attributes);
  if (status == 0)
    mutexes.live++;
  return status;
}

int __wrap_pthread_cond_init(pthread_cond_t *condition,
                             const pthread_condattr_t *attributes) {
  if (++conditions.attempts == conditions.fail_at)
    return EAGAIN;
  int status = __real_pthread_cond_init(condition, attributes);
  if (status == 0)
    conditions.live++;
  return status;
}

int __wrap_pthread_mutex_destroy(pthread_mutex_t *mutex) {
  int status = __real_pthread_mutex_destroy(mutex);
  if (status == 0) {
    require(mutexes.live > 0);
    mutexes.live--;
  }
  return status;
}

int __wrap_pthread_cond_destroy(pthread_cond_t *condition) {
  int status = __real_pthread_cond_destroy(condition);
  if (status == 0) {
    require(conditions.live > 0);
    conditions.live--;
  }
  return status;
}

static void check_cleanup(const struct moving_allocator *alloc) {
  require(mutexes.live == 0 && conditions.live == 0 && alloc->live == 0);
}

/* Measure a successful construction, then fail every initialization in
 * turn. This also covers new shards and pools without tracking their order. */
static unsigned construct(int facade, struct resource *target,
                          unsigned fail_at) {
  struct moving_allocator alloc = {0};
  mutexes.attempts = conditions.attempts = 0;
  target->fail_at = fail_at;
  unsigned attempts;
  if (facade) {
    luthr_lua_runtime_allocator_config config = moving_config(&alloc);
    luthr_lua_runtime *runtime = NULL;
    luthr_lua_runtime_status status =
        luthr_lua_runtime_new_with_allocator(&runtime, &config);
    attempts = target->attempts;
    target->fail_at = 0;
    require(status ==
            (fail_at ? LUTHR_LUA_RUNTIME_ERR_ALLOC : LUTHR_LUA_RUNTIME_OK));
    require((runtime == NULL) == (fail_at != 0));
    luthr_lua_runtime_free(runtime);
  } else {
    lua_State *state = lua_newstate(moving_realloc, &alloc, 0);
    attempts = target->attempts;
    target->fail_at = 0;
    require((state == NULL) == (fail_at != 0));
    if (state)
      lua_close(state);
  }
  require(attempts >= fail_at);
  check_cleanup(&alloc);
  return attempts;
}

static int create_thread(lua_State *state) {
  (void)lua_newthread(state);
  return 1;
}

static void no_resources(const char *name) {
  struct moving_allocator alloc = {0};
  lua_State *state = lua_newstate(moving_realloc, &alloc, 0);
  require(state != NULL);
  int thread = strcmp(name, "thread_no_resources") == 0;
  int open = strcmp(name, "open_capture_no_resources") == 0;
  if (thread)
    lua_pushcfunction(state, create_thread);
  else if (open)
    require(luaL_loadstring(
                state, "local x=42; return function() return x end") == LUA_OK);
  else
    require(strcmp(name, "closed_capture_no_resources") == 0);

  mutexes.fail_at = mutexes.attempts + 1;
  conditions.fail_at = conditions.attempts + 1;
  if (thread || open)
    require(lua_pcall(state, 0, 1, 0) == LUA_OK);
  else
    require(luaL_dostring(state, "return 42") == LUA_OK);
  if (open)
    require(lua_pcall(state, 0, 1, 0) == LUA_OK);
  require(thread ? lua_isthread(state, -1) : lua_tointeger(state, -1) == 42);
  require(mutexes.attempts < mutexes.fail_at &&
          conditions.attempts < conditions.fail_at);
  mutexes.fail_at = conditions.fail_at = 0;
  lua_settop(state, 0);
  require(lua_gc(state, LUA_GCCOLLECT) == 0);
  require(
      luaL_dostring(
          state, "local x=42; local f=function() return x end; return f()") ==
      LUA_OK);
  require(lua_tointeger(state, -1) == 42);
  lua_close(state);
  check_cleanup(&alloc);
}

static void *run_worker(void *context) {
  const char *name = context;
  int facade = strncmp(name, "facade_", 7) == 0;
  if (facade || strncmp(name, "state_", 6) == 0) {
    const char *kind = strchr(name, '_') + 1;
    struct resource *target =
        strcmp(kind, "mutexes") == 0 ? &mutexes : &conditions;
    require(target == &mutexes || strcmp(kind, "conditions") == 0);
    unsigned count = construct(facade, target, 0);
    require(count > 0);
    for (unsigned i = 1; i <= count; ++i)
      construct(facade, target, i);
    require(construct(facade, target, 0) == count);
    printf("%s: recovered from %u initialization failures\n", name, count);
  } else
    no_resources(name);
  return NULL;
}

int main(int argc, char **argv) {
  pthread_t worker;
  if (argc != 2)
    return 2;
  require(pthread_create(&worker, NULL, run_worker, argv[1]) == 0);
  require(pthread_join(worker, NULL) == 0);
  return 0;
}
