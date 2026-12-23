#define _GNU_SOURCE
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#include <luthr/lua.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define require(c)                                                             \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                  \
      abort();                                                                 \
    }                                                                          \
  } while (0)
enum { WORKERS = 2, ROUNDS = 128, REGISTRY_BATCH = 130 };
struct fixture {
  lua_State *main, *children[WORKERS];
  pthread_barrier_t phase, head_read;
  const char *mode;
  int references[WORKERS][REGISTRY_BATCH];
  size_t live;
  size_t deny_at_least;
  unsigned deny, denied, finalized, entered, hooks;
  int facade, registry;
};
struct actor {
  struct fixture *test;
  unsigned id;
};
static struct fixture *active;
static __thread int interleave;
static void meet(pthread_barrier_t *barrier) {
  int status = pthread_barrier_wait(barrier);
  require(status == 0 || status == PTHREAD_BARRIER_SERIAL_THREAD);
}
int __real_lua_rawgeti(lua_State *, int, lua_Integer);
int __wrap_lua_rawgeti(lua_State *state, int table, lua_Integer key) {
  int result = __real_lua_rawgeti(state, table, key);
  /* Force a contender between the old public free-list read and its write.
   * The observable requirement is distinct references and intact values. */
  if (interleave && key == 1)
    meet(&active->head_read);
  return result;
}
static int reference(lua_State *state, int table) {
  return active->facade ? luthr_lua_l_ref((luthr_lua_state *)state, table)
                        : luaL_ref(state, table);
}
static void unreference(lua_State *state, int table, int ref) {
  if (active->facade)
    luthr_lua_l_unref((luthr_lua_state *)state, table, ref);
  else
    luaL_unref(state, table, ref);
}
static void *allocate(void *context, void *old, size_t old_size, size_t size) {
  struct fixture *test = context;
  void *memory;
  if (old == NULL)
    old_size = 0;
  if (size == 0) {
    test->live -= old_size;
    free(old);
    return NULL;
  }
  if (size > old_size && size >= test->deny_at_least && test->deny) {
    test->deny--;
    test->denied++;
    return NULL;
  }
  memory = malloc(size);
  if (memory) {
    if (old) {
      memcpy(memory, old, old_size < size ? old_size : size);
      free(old);
    }
    test->live = test->live - old_size + size;
  }
  return memory;
}
static int marker_gc(lua_State *state) {
  (void)state;
  active->finalized++;
  return 0;
}
static int once(lua_State *state) {
  int ref;
  active->entered++;
  ref = reference(state, 1);
  lua_pushinteger(state, ref);
  return 1;
}
static void push_value(lua_State *state, unsigned value) {
  lua_createtable(state, 0, 1);
  lua_pushinteger(state, value);
  lua_setfield(state, -2, "id");
}
static void verify(lua_State *state, int table, int ref, unsigned expected) {
  require(lua_rawgeti(state, table, ref) == LUA_TTABLE);
  lua_getfield(state, -1, "id");
  require(lua_tointeger(state, -1) == expected);
  lua_pop(state, 2);
}
static void *parallel(void *context) {
  struct actor *actor = context;
  struct fixture *test = actor->test;
  lua_State *state = test->children[actor->id];
  for (unsigned n = 0; n < ROUNDS; ++n) {
    unsigned expected = (n + 1) * WORKERS + actor->id;
    int table = n % 2 ? 1 : -2;
    int ref;
    push_value(state, expected);
    meet(&test->phase);
    interleave = 1;
    ref = reference(state, table);
    interleave = 0;
    require(ref >= 2 && lua_gettop(state) == 1);
    meet(&test->phase);
    if (actor->id == 0 && n % 16 == 0)
      lua_gc(state, LUA_GCCOLLECT);
    meet(&test->phase);
    verify(state, 1, ref, expected);
    meet(&test->phase);
    interleave = 1;
    unreference(state, -1, ref);
    interleave = 0;
    require(lua_gettop(state) == 1);
    meet(&test->phase);
  }
  return NULL;
}
static unsigned registry_value(unsigned worker, unsigned index,
                               unsigned round) {
  return (round * WORKERS + worker) * REGISTRY_BATCH + index;
}
static void *parallel_registry(void *context) {
  struct actor *actor = context;
  struct fixture *test = actor->test;
  lua_State *state = test->children[actor->id];
  unsigned peer = (actor->id + 1) % WORKERS;
  int *ours = test->references[actor->id], *theirs = test->references[peer];
  for (unsigned n = 0; n < ROUNDS; ++n) {
    for (unsigned i = 0; i < REGISTRY_BATCH; ++i) {
      push_value(state, registry_value(actor->id, i, n));
      ours[i] = reference(state, i % 2 ? LUA_REGISTRYINDEX : 1);
      require(ours[i] > LUA_RIDX_LAST && lua_gettop(state) == 1);
    }
    meet(&test->phase);
    if (actor->id == 0 && n % 8 == 0)
      lua_gc(state, LUA_GCCOLLECT);
    for (unsigned i = 0; i < REGISTRY_BATCH; ++i) {
      verify(state, i % 2 ? 1 : LUA_REGISTRYINDEX, theirs[i],
             registry_value(peer, i, n));
    }
    meet(&test->phase);
    for (unsigned i = 0; i < REGISTRY_BATCH; ++i)
      unreference(state, i % 2 ? LUA_REGISTRYINDEX : 1, theirs[i]);
    require(lua_gettop(state) == 1);
    meet(&test->phase);
  }
  return NULL;
}
/* The registry is the only strong root for each child. Reuse the slot
 * across collection steps, then check that no retired child stays live. */
static void recycle_children(lua_State *state, lua_State *peer, int collector) {
  enum { COUNT = 192 };
  int top = lua_gettop(state);
  lua_gc(state, collector);
  lua_createtable(state, COUNT, 0);
  lua_createtable(state, 0, 1);
  lua_pushliteral(state, "v");
  lua_setfield(state, -2, "__mode");
  lua_setmetatable(state, -2);
  int slot = LUA_NOREF;
  for (int i = 1; i <= COUNT; ++i) {
    lua_State *child = lua_newthread(state);
    lua_pushinteger(child, i);
    lua_pushvalue(state, -1);
    lua_rawseti(state, -3, i);
    int ref = reference(state, LUA_REGISTRYINDEX);
    require(ref > LUA_RIDX_LAST && (slot == LUA_NOREF || slot == ref));
    slot = ref;
    lua_gc(state, LUA_GCSTEP, (size_t)1024);
    if (i % 32 == 0)
      lua_gc(state, LUA_GCCOLLECT);
    require(lua_rawgeti(peer, 1, ref) == LUA_TTHREAD);
    require(lua_tothread(peer, -1) == child && lua_tointeger(child, 1) == i);
    lua_pop(peer, 1);
    unreference(state, LUA_REGISTRYINDEX, ref);
  }
  lua_gc(state, LUA_GCCOLLECT);
  lua_gc(state, LUA_GCCOLLECT);
  lua_pushnil(state);
  require(lua_next(state, -2) == 0);
  lua_pop(state, 1);
  require(lua_gettop(state) == top && lua_gettop(peer) == 1);
}
static void reuse_registry(lua_State *state, lua_State *peer) {
  enum { COUNT = 520 };
  int refs[COUNT];
  int top = lua_gettop(state);
  lua_gc(state, LUA_GCGEN);
  lua_gc(state, LUA_GCCOLLECT);

  /* Recycle a slot, then grow beyond the original registry blocks while
   * the new value is live. Only the registry keeps these threads alive. */
  lua_pushinteger(state, 1);
  int first = reference(state, LUA_REGISTRYINDEX);
  unreference(state, LUA_REGISTRYINDEX, first);
  for (int i = 0; i < COUNT; ++i) {
    lua_State *thread = lua_newthread(state);
    lua_pushinteger(thread, i);
    refs[i] = reference(state, LUA_REGISTRYINDEX);
    require(refs[i] > LUA_RIDX_LAST);
  }
  require(refs[0] == first);
  lua_gc(state, LUA_GCCOLLECT);
  for (int i = 0; i < COUNT; ++i) {
    require(lua_rawgeti(peer, 1, refs[i]) == LUA_TTHREAD);
    lua_State *thread = lua_tothread(peer, -1);
    require(lua_gettop(thread) == 1 && lua_tointeger(thread, 1) == i);
    lua_pop(peer, 1);
  }

  /* The peer returns two slots in a different order. The main stack must
   * follow the new link, even when the head is the same slot as before. */
  unreference(state, LUA_REGISTRYINDEX, first);
  push_value(state, 10);
  require(reference(state, LUA_REGISTRYINDEX) == first);
  unreference(peer, 1, refs[COUNT - 1]);
  unreference(peer, 1, first);
  push_value(state, 11);
  require(reference(state, LUA_REGISTRYINDEX) == first);
  push_value(state, 12);
  require(reference(state, LUA_REGISTRYINDEX) == refs[COUNT - 1]);
  verify(peer, 1, first, 11);
  verify(peer, 1, refs[COUNT - 1], 12);
  for (int i = COUNT - 1; i >= 0; --i)
    unreference(state, LUA_REGISTRYINDEX, refs[i]);
  require(lua_gettop(state) == top && lua_gettop(peer) == 1);
}
static void weak_registry(lua_State *state) {
  int ref;
  lua_pushvalue(state, LUA_REGISTRYINDEX);
  lua_pushglobaltable(state);
  lua_pushthread(state);
  lua_newtable(state);
  lua_pushliteral(state, "v");
  lua_setfield(state, -2, "__mode");
  lua_setmetatable(state, 1);
  push_value(state, 77);
  ref = reference(state, 1);
  verify(state, LUA_REGISTRYINDEX, ref, 77);
  lua_gc(state, LUA_GCCOLLECT);
  lua_gc(state, LUA_GCCOLLECT);
  require(lua_rawgeti(state, 1, ref) == LUA_TNIL);
  lua_pop(state, 1);
  unreference(state, 1, ref);
  lua_pushinteger(state, 42);
  require(reference(state, LUA_REGISTRYINDEX) == ref);
  require(lua_geti(state, 1, ref) == LUA_TNUMBER);
  require(lua_tointeger(state, -1) == 42);
  lua_pop(state, 1);
  unreference(state, 1, ref);
  lua_pushnil(state);
  lua_setmetatable(state, 1);
  lua_settop(state, 0);
}
static int try_registry_growth(lua_State *state, struct fixture *test,
                               int value, int deny) {
  int status;
  lua_pushcfunction(state, once);
  lua_pushvalue(state, LUA_REGISTRYINDEX);
  lua_pushinteger(state, value);
  test->deny = deny;
  status = lua_pcall(state, 2, 1, 0);
  test->deny = 0;
  return status;
}
static void registry_oom(lua_State *state, struct fixture *test) {
  int first, last, next, value;
  require(try_registry_growth(state, test, 1, 0) == LUA_OK);
  first = last = lua_tointeger(state, -1);
  lua_pop(state, 1);
  for (value = 2; value < 32768; ++value) {
    int status = try_registry_growth(state, test, value, 2);
    if (status == LUA_ERRMEM)
      break;
    require(status == LUA_OK);
    last = lua_tointeger(state, -1);
    lua_pop(state, 1);
  }
  require(test->denied >= 2 && value < 32768);
  lua_pop(state, 1);
  require(try_registry_growth(state, test, value, 0) == LUA_OK);
  next = lua_tointeger(state, -1);
  require(next != first && next != last);
  require(lua_rawgeti(state, LUA_REGISTRYINDEX, first) == LUA_TNUMBER);
  require(lua_tointeger(state, -1) == 1);
  require(lua_rawgeti(state, LUA_REGISTRYINDEX, last) == LUA_TNUMBER);
  require(lua_tointeger(state, -1) == value - 1);
  require(lua_rawgeti(state, LUA_REGISTRYINDEX, next) == LUA_TNUMBER);
  require(lua_tointeger(state, -1) == value);
  lua_settop(state, 0);
}
static void *after_failure(void *context) {
  lua_State *state = context;
  int ref;
  push_value(state, 99);
  ref = reference(state, 1);
  verify(state, 1, ref, 99);
  unreference(state, 1, ref);
  return NULL;
}
static void count_hook(lua_State *state, lua_Debug *debug) {
  int top = lua_gettop(state), ref;
  (void)debug;
  lua_pushinteger(state, 42);
  ref = reference(state, LUA_REGISTRYINDEX);
  require(lua_gettop(state) == top);
  lua_rawgeti(state, LUA_REGISTRYINDEX, ref);
  require(lua_tointeger(state, -1) == 42);
  lua_pop(state, 1);
  unreference(state, LUA_REGISTRYINDEX, ref);
  require(lua_gettop(state) == top);
  active->hooks++;
}
static void *run(void *context) {
  struct fixture *test = context;
  lua_State *state = lua_newstate(allocate, test, 0);
  pthread_t threads[WORKERS];
  struct actor actors[WORKERS] = {{test, 0}, {test, 1}};
  require(state != NULL);
  test->main = state;
  luaL_openlibs(state);
  lua_pushnil(state);
  require(reference(state, 9999) == LUA_REFNIL && lua_gettop(state) == 0);
  unreference(state, 9999, LUA_REFNIL);
  unreference(state, 9999, LUA_NOREF);
  lua_createtable(state, 1, 0);
  lua_pushinteger(state, 0);
  lua_rawseti(state, -2, 1);
  lua_setglobal(state, "references");
  for (unsigned n = 0; n < WORKERS; ++n) {
    test->children[n] = lua_newthread(state);
    if (test->registry)
      lua_pushvalue(test->children[n], LUA_REGISTRYINDEX);
    else
      lua_getglobal(test->children[n], "references");
  }
  if (strstr(test->mode, "registry_reuse")) {
    reuse_registry(state, test->children[0]);
    recycle_children(state, test->children[0], LUA_GCINC);
    recycle_children(state, test->children[0], LUA_GCGEN);
  } else if (strstr(test->mode, "registry_weak")) {
    lua_settop(state, 0);
    weak_registry(state);
  } else if (strstr(test->mode, "registry_oom")) {
    registry_oom(test->children[0], test);
  } else if (strstr(test->mode, "oom")) {
    lua_State *child = test->children[0];
    /* Fill a large reference table so the next insertion requires backing
     * storage even when small allocations can reuse existing pages. */
    lua_createtable(child, 4096, 0);
    for (int key = 1; key <= 4096; ++key) {
      lua_pushinteger(child, key == 1 ? 0 : key);
      lua_rawseti(child, -2, key);
    }
    lua_setglobal(child, "references");
    lua_settop(child, 0);
    lua_pushcfunction(child, once);
    lua_getglobal(child, "references");
    lua_pushnil(child);
    require(lua_pcall(child, 2, 1, 0) == LUA_OK);
    require(lua_tointeger(child, -1) == LUA_REFNIL);
    lua_settop(child, 0);
    lua_pushcfunction(child, once);
    lua_getglobal(child, "references");
    lua_newuserdatauv(child, 1, 0);
    lua_newtable(child);
    lua_pushcfunction(child, marker_gc);
    lua_setfield(child, -2, "__gc");
    lua_setmetatable(child, -2);
    /* The replacement array needs room for at least 8192 values. A small
     * retirement descriptor can refill a page before that allocation. */
    test->deny_at_least = 64u * 1024u;
    test->deny = 2;
    require(lua_pcall(child, 2, 1, 0) == LUA_ERRMEM);
    require(test->denied == 2 && test->entered == 2 && lua_gettop(child) == 1);
    test->deny = 0;
    lua_getglobal(child, "references");
    require(lua_rawgeti(child, -1, 4096) == LUA_TNUMBER &&
            lua_tointeger(child, -1) == 4096);
    lua_pop(child, 1);
    require(lua_rawgeti(child, -1, 4097) == LUA_TNIL);
    lua_settop(child, 0);
    lua_gc(state, LUA_GCCOLLECT);
    lua_gc(state, LUA_GCCOLLECT);
    require(test->finalized == 1);
    require(pthread_create(&threads[1], NULL, after_failure,
                           test->children[1]) == 0);
    require(pthread_join(threads[1], NULL) == 0);
  } else if (strstr(test->mode, "hook")) {
    lua_State *child = test->children[0];
    lua_settop(child, 0);
    lua_sethook(child, count_hook, LUA_MASKCOUNT, 1);
    require(luaL_loadstring(
                child, "local t={}; for n=1,100 do t[n]=n end; return 42") ==
            LUA_OK);
    require(lua_pcall(child, 0, 1, 0) == LUA_OK &&
            lua_tointeger(child, -1) == 42);
    lua_sethook(child, NULL, 0, 0);
    require(test->hooks > 100);
  } else {
    require(pthread_barrier_init(&test->phase, NULL, WORKERS) == 0);
    require(pthread_barrier_init(&test->head_read, NULL, WORKERS) == 0);
    for (unsigned n = 0; n < WORKERS; ++n)
      require(pthread_create(&threads[n], NULL,
                             test->registry ? parallel_registry : parallel,
                             &actors[n]) == 0);
    for (unsigned n = 0; n < WORKERS; ++n)
      require(pthread_join(threads[n], NULL) == 0);
    require(pthread_barrier_destroy(&test->head_read) == 0);
    require(pthread_barrier_destroy(&test->phase) == 0);
  }
  lua_close(state);
  require(test->live == 0);
  return NULL;
}
int main(int argc, char **argv) {
  struct fixture *test = calloc(1, sizeof(*test));
  pthread_t worker;
  require(test != NULL && argc == 2);
  active = test;
  test->mode = argv[1];
  test->facade = strstr(argv[1], "facade") != NULL;
  test->registry = strstr(argv[1], "registry") != NULL;
  require(pthread_create(&worker, NULL, run, test) == 0);
  require(pthread_join(worker, NULL) == 0);
  free(test);
  return 0;
}
