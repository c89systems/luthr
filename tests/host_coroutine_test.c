#include "private/require.h"
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#include <luthr/tasks.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned finalized, writes;

static int finalize(lua_State *L) {
  require(lua_rawgeti(L, 1, 1) == LUA_TUSERDATA);
  require(lua_rawlen(L, -1) == 12);
  finalized++;
  return 0;
}

static int redirect(lua_State *L) {
  require(!strcmp(lua_tostring(L, 2), "value"));
  lua_pushvalue(L, 3);
  lua_rawseti(L, 1, 2);
  writes++;
  return 0;
}

static int identity(lua_State *L) { return lua_gettop(L); }

static void construct(lua_State *L, int number) {
  lua_createtable(L, 1, 2);
  unsigned char *p = lua_newuserdatauv(L, 12, 0);
  *p = number;
  lua_rawseti(L, -2, 1);
  luaL_setmetatable(L, "sample");
  lua_createtable(L, 1, 0);
  lua_pushinteger(L, number);
  lua_rawseti(L, -2, 1);
  lua_setfield(L, -2, "value");
}

static void check_result(lua_State *L, int number, int redirected) {
  require(lua_rawgeti(L, -1, 1) == LUA_TUSERDATA);
  require(*(unsigned char *)lua_touserdata(L, -1) == (unsigned char)number);
  lua_pop(L, 1);
  if (redirected) {
    require(lua_getfield(L, -1, "value") == LUA_TNIL);
    lua_pop(L, 1);
    require(lua_rawgeti(L, -1, 2) == LUA_TTABLE);
  } else
    require(lua_getfield(L, -1, "value") == LUA_TTABLE);
  require(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
  require(lua_tointeger(L, -1) == number);
  lua_pop(L, 2);
}

static void replace(lua_State *L, int intercept) {
  lua_createtable(L, 0, 2);
  if (intercept) {
    lua_pushcfunction(L, redirect);
    lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, finalize);
    lua_setfield(L, -2, "__gc");
  }
  lua_setfield(L, LUA_REGISTRYINDEX, "sample");
}

static void exercise(lua_State *parent, int i, int intercept) {
  lua_State *child = lua_newthread(parent);
  int ref = luaL_ref(parent, LUA_REGISTRYINDEX);
  int results;
  require(lua_rawgeti(parent, LUA_REGISTRYINDEX, ref) == LUA_TTHREAD);
  require(lua_tothread(parent, -1) == child);
  lua_pop(parent, 1);
  lua_pushcfunction(child, identity);
  lua_pushstring(child, "shared name");
  construct(child, i);
  construct(child, i + 1);
  require(lua_resume(child, NULL, 3, &results) == LUA_OK && results == 3);
  /* Keep the objects alive beyond resume, including through a collection. */
  if (i % 17 == 0)
    lua_gc(parent, LUA_GCCOLLECT);
  check_result(child, i + 1, intercept);
  lua_pop(child, 1);
  check_result(child, i, intercept);
  require(!strcmp(lua_tostring(child, 1), "shared name"));
  luaL_unref(parent, LUA_REGISTRYINDEX, ref);
}

static void publish_methods(lua_State *L, int intercept) {
  static const char binary[] = "__gc\0extra";
  /* Build in private, then publish to stacks that have never seen this
   * metatable. Only an exact key can supply a method. */
  lua_createtable(L, 0, 4);
  lua_pushliteral(L, "sample");
  lua_setfield(L, -2, "__name");
  lua_pushlstring(L, binary, sizeof(binary) - 1);
  lua_pushboolean(L, 1);
  lua_rawset(L, -3);
  if (intercept) {
    lua_pushcfunction(L, redirect);
    lua_setfield(L, -2, "__newindex");
    lua_pushliteral(L, "__gc");
    lua_pushcfunction(L, finalize);
    lua_rawset(L, -3);
  }
  lua_setfield(L, LUA_REGISTRYINDEX, "sample");
  require(luaL_getmetatable(L, "sample") == LUA_TTABLE);
  lua_pushlstring(L, binary, sizeof(binary) - 1);
  require(lua_rawget(L, -2) == LUA_TBOOLEAN && lua_toboolean(L, -1));
  require(lua_getfield(L, -2, "__gc") ==
          (intercept ? LUA_TFUNCTION : LUA_TNIL));
  lua_pop(L, 3);
}

static void check_private_methods(lua_State *L) {
  for (unsigned i = 0; i <= 1; ++i) {
    publish_methods(lua_newthread(L), i);
    lua_pop(L, 1);
    exercise(L, 17, i);
    lua_gc(L, LUA_GCCOLLECT);
    lua_gc(L, LUA_GCCOLLECT);
    require(writes == 2 * i && finalized == 2 * i);
  }
  finalized = writes = 0;

  require(luaL_dostring(
              L,
              "local m = {label = 1, __name = 'private'} "
              "m.__index = {x = 13} "
              "m.__len = function() return 7 end "
              "m.__eq = function() return true end "
              "m.__mode = 'v' "
              "local a, b = setmetatable({}, m), setmetatable({}, m) "
              "a.value = {} "
              "collectgarbage('collect') "
              "assert(a.x == 13 and #a == 7 and a == b and a.value == nil)") ==
          LUA_OK);
}

struct construction {
  int number, intercept;
};

static void construct_callback(lua_State *L, void *data) {
  struct construction *c = data;
  construct(L, c->number);
  construct(L, c->number + 1);
  lua_call(L, 2, 2);
  if (c->number % 17 == 0)
    lua_gc(L, LUA_GCCOLLECT);
  check_result(L, c->number + 1, c->intercept);
  lua_pop(L, 1);
  check_result(L, c->number, c->intercept);
}

/* Mutate one shared metatable in place. A registry hint can stay valid
 * throughout, including when a deleted method reuses its old slot. */
static void check_method_changes(lua_State *L, luthr_lua_callback *callback) {
  require(luaL_newmetatable(L, "sample"));
  for (int i = 0; i < 8; ++i) {
    int intercept = i % 2;
    int collect = (i / 2) % 2;
    unsigned previous_writes = writes, previous_finalized = finalized;
    if (i) {
      if (intercept)
        lua_pushcfunction(L, redirect);
      else
        lua_pushnil(L);
      lua_setfield(L, -2, "__newindex");
      lua_pushliteral(L, "__gc");
      if (collect)
        lua_pushcfunction(L, finalize);
      else
        lua_pushnil(L);
      lua_rawset(L, -3);
    }
    lua_pushinteger(L, i);
    lua_setfield(L, -2, "__other");
    for (int j = 0; j < 32; ++j) {
      struct construction c = {100 + j, intercept};
      if (callback)
        require(luthr_lua_callback_call(callback, construct_callback, &c, NULL,
                                        NULL, 0) == LUTHR_LUA_RUNTIME_OK);
      else
        exercise(L, c.number, intercept);
    }
    require(writes == previous_writes + 64 * intercept);
    lua_gc(L, LUA_GCCOLLECT);
    lua_gc(L, LUA_GCCOLLECT);
    require(finalized == previous_finalized + 64 * collect);
  }
  lua_pop(L, 1);
  finalized = writes = 0;
}

static void *parallel_construction(void *data) {
  for (int i = 0; i < 128; i++) {
    struct construction c = {i, 0};
    require(luthr_lua_callback_call(data, construct_callback, &c, NULL, NULL,
                                    0) == LUTHR_LUA_RUNTIME_OK);
  }
  return NULL;
}

static void save_graph(lua_State *L, void *data) {
  int number = *(int *)data;
  construct(L, number);
  lua_call(L, 1, 1);
  check_result(L, number, 0);
  /* A reference stored by the host outlives this provider's stack. */
  lua_setfield(L, LUA_REGISTRYINDEX, "retained");
}

static void fail_construction(lua_State *L, void *data) {
  construct(L, *(int *)data);
  luaL_error(L, "abandoned graph");
}

static void weak_graph(lua_State *L, void *data) {
  int late = *(int *)data;
  lua_createtable(L, 1, 0);
  luaL_setmetatable(L, "weak");
  lua_createtable(L, 1, 0);
  lua_rawseti(L, -2, 1);
  if (late) {
    luaL_getmetatable(L, "weak");
    lua_pushliteral(L, "v");
    lua_setfield(L, -2, "__mode");
    lua_pop(L, 1);
  }
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(L, -1, 1) == LUA_TNIL);
}

static unsigned userdata_finalized;

static int finalize_userdata(lua_State *L) {
  require(lua_rawlen(L, 1) == 32);
  require(*(unsigned char *)lua_touserdata(L, 1) == 73);
  __atomic_fetch_add(&userdata_finalized, 1, __ATOMIC_RELAXED);
  return 0;
}

static void finalizable_graph(lua_State *L, void *data) {
  (void)data;
  unsigned char *p = lua_newuserdatauv(L, 32, 0);
  *p = 73;
  luaL_setmetatable(L, "finalizable");
}

/* No shared growth or explicit GC step after dropping the last
 * reference. Short-lived providers must still drive shared collection. */
static void discard_graph(lua_State *L, void *data) {
  (void)data;
  for (int i = 0; i < 16; ++i)
    lua_createtable(L, 1, 0);
}

static void check_callback_pacing(lua_State *L, luthr_lua_callback *callback) {
  lua_gc(L, LUA_GCCOLLECT);
  __atomic_store_n(&userdata_finalized, 0, __ATOMIC_RELAXED);
  finalizable_graph(L, NULL);
  lua_pop(L, 1);
  require(__atomic_load_n(&userdata_finalized, __ATOMIC_RELAXED) == 0);
  for (int i = 0;
       i < 16384 && __atomic_load_n(&userdata_finalized, __ATOMIC_RELAXED) == 0;
       ++i)
    require(luthr_lua_callback_call(callback, discard_graph, NULL, NULL, NULL,
                                    0) == LUTHR_LUA_RUNTIME_OK);
  require(__atomic_load_n(&userdata_finalized, __ATOMIC_RELAXED) == 1);
}

static void check_callback_lifetime(lua_State *L,
                                    luthr_lua_callback *callback) {
  int number = 91, status;
  char error[80];
  require(luthr_lua_callback_call(callback, save_graph, &number, NULL, NULL,
                                  0) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_call(callback, fail_construction, &number, &status,
                                  error, sizeof(error)) ==
          LUTHR_LUA_RUNTIME_ERR_RUNTIME);
  require(status == LUA_ERRRUN && strstr(error, "abandoned graph"));
  require(luaL_newmetatable(L, "weak"));
  lua_pop(L, 1);
  for (int late = 1; late >= 0; --late)
    require(luthr_lua_callback_call(callback, weak_graph, &late, NULL, NULL,
                                    0) == LUTHR_LUA_RUNTIME_OK);
  require(luaL_newmetatable(L, "finalizable"));
  lua_pushcfunction(L, finalize_userdata);
  lua_setfield(L, -2, "__gc");
  lua_pop(L, 1);
  __atomic_store_n(&userdata_finalized, 0, __ATOMIC_RELAXED);
  for (int i = 0; i < 16; ++i)
    require(luthr_lua_callback_call(callback, finalizable_graph, NULL, NULL,
                                    NULL, 0) == LUTHR_LUA_RUNTIME_OK);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCCOLLECT);
  require(__atomic_load_n(&userdata_finalized, __ATOMIC_RELAXED) == 16);
  require(lua_getfield(L, LUA_REGISTRYINDEX, "retained") == LUA_TTABLE);
  check_result(L, number, 0);
  require(lua_getmetatable(L, -1));
  luaL_getmetatable(L, "sample");
  require(lua_rawequal(L, -1, -2));
  lua_pop(L, 3);
}

struct parked_provider {
  luthr_lua_callback *callback;
  int phase;
  int kind;
};

static void park_with_object(lua_State *L, void *data) {
  struct parked_provider *provider = data;
  unsigned char *p = NULL;
  const char *str = NULL;
  if (provider->kind == LUA_TUSERDATA) {
    p = lua_newuserdatauv(L, 32, 0);
    *p = 31;
  } else if (provider->kind == LUA_TSTRING) {
    char buffer[96];
    memset(buffer, 'q', sizeof(buffer));
    str = lua_pushlstring(L, buffer, sizeof(buffer));
  } else {
    lua_createtable(L, 1, 0);
  }
  if (provider->phase == 0) {
    __atomic_store_n(&provider->phase, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&provider->phase, __ATOMIC_ACQUIRE) != 2)
      sched_yield();
  }
  require(lua_type(L, -1) == provider->kind);
  if (p)
    require(p == lua_touserdata(L, -1) && *p == 31);
  if (str)
    require(str == lua_tostring(L, -1) && str[95] == 'q');
}

static void *park_provider(void *data) {
  struct parked_provider *provider = data;
  require(luthr_lua_callback_call(provider->callback, park_with_object,
                                  provider, NULL, NULL,
                                  0) == LUTHR_LUA_RUNTIME_OK);
  return NULL;
}

/* Warm the allocator, then start with one object on an idle callback stack.
 * The collector must see the allocation while the provider stays in C. */
static void check_parked_provider(lua_State *L, luthr_lua_callback *callback) {
  const int kinds[] = {LUA_TUSERDATA, LUA_TSTRING, LUA_TTABLE};
  for (size_t i = 0; i < sizeof(kinds) / sizeof(*kinds); ++i) {
    struct parked_provider provider = {callback, -1, kinds[i]};
    pthread_t worker;
    park_provider(&provider);
    lua_gc(L, LUA_GCCOLLECT);
    provider.phase = 0;
    require(!pthread_create(&worker, NULL, park_provider, &provider));
    while (!__atomic_load_n(&provider.phase, __ATOMIC_ACQUIRE))
      sched_yield();
    lua_gc(L, LUA_GCCOLLECT);
    __atomic_store_n(&provider.phase, 2, __ATOMIC_RELEASE);
    require(!pthread_join(worker, NULL));
  }
}

static void check_callback_tables(int collector) {
  lua_State *L = luaL_newstate();
  luthr_lua_scheduler_config config = {0};
  luthr_lua_scheduler *scheduler;
  luthr_lua_callback *callback;
  pthread_t worker;
  require(L != NULL);
  lua_gc(L, collector);
  config.callback_limit = 2;
  require(luthr_lua_scheduler_new(L, &config, &scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  lua_pushcfunction(L, identity);
  require(luthr_lua_callback_new(scheduler, L, 2, NULL, &callback) ==
          LUTHR_LUA_RUNTIME_OK);
  lua_pop(L, 1);
  check_method_changes(L, callback);
  replace(L, 0);
  check_callback_lifetime(L, callback);
  check_callback_pacing(L, callback);
  check_parked_provider(L, callback);
  require(!pthread_create(&worker, NULL, parallel_construction, callback));
  parallel_construction(callback);
  require(!pthread_join(worker, NULL));
  require(luthr_lua_callback_revoke(callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_free(callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
  lua_close(L);
}

static void *parallel(void *arg) {
  lua_State *parent = arg;
  for (int i = 0; i < 128; ++i)
    exercise(parent, i, 0);
  return NULL;
}

static unsigned events, returned;

static void observe(lua_State *L, lua_Debug *ar) {
  require(lua_getinfo(L, "l", ar));
  events = (events * 131u + (unsigned)ar->currentline) * 17u +
           (unsigned)ar->event + 1u;
  if (ar->event == LUA_HOOKRET)
    ++returned;
}

/* Return hooks keep the ordinary VM active even after a nested call.
 * Compare only count events, including the exact source line. */
static void observe_count(lua_State *L, lua_Debug *ar) {
  if (ar->event == LUA_HOOKCOUNT)
    observe(L, ar);
}

enum field_action {
  DIRECT,
  FORWARDED,
  LUA_FIELD,
  LUA_METHOD,
  GROW_STACK,
  BORROW_STACK,
  INSTALL_HOOK,
  HOOK_IN_METHOD,
  YIELD_FIELD,
  YIELD_METHOD,
  REPLACE_RECEIVER,
  FAIL_FIELD,
  FAIL_METHOD,
  ONE_RESULT,
  MOVE_RESULT,
  BORROW_RESULT,
  HOOK_RESULT,
  CLOSE_RESULT,
  BINARY_FIELD,
  NESTED_RESULT,
  NESTED_FAILURE
};
static enum field_action action;
static int fields, methods, closed;
static size_t method_bytes;

/* The callback waits outside the VM. Replace the __index key before
 * collecting so a later stack claim cannot hide a stale argument view. */
static void *borrow_field_stack(void *arg) {
  lua_State *co = arg;
  int n = lua_gettop(co);
  require((n == 1 || n == 2) && lua_istable(co, 1));
  if (n == 2) {
    require(lua_type(co, 2) == LUA_TSTRING);
    lua_copy(co, 1, 2);
    require(lua_istable(co, 2));
  }
  lua_pushvalue(co, 1);
  lua_gc(co, LUA_GCCOLLECT);
  require(lua_rawequal(co, 1, -1));
  lua_pop(co, 1);
  require(lua_gettop(co) == n);
  return NULL;
}

static void borrow_during_call(lua_State *co) {
  pthread_t carrier;
  require(!pthread_create(&carrier, NULL, borrow_field_stack, co));
  require(!pthread_join(carrier, NULL));
}

static int close_result(lua_State *L) {
  require(lua_istable(L, 1) && lua_gettop(L) == 1);
  require(++closed == 1);
  return 0;
}

static int resume_method(lua_State *L, int status, lua_KContext context) {
  require(status == LUA_YIELD && context == 1);
  require(lua_type(L, 1) == LUA_TSTRING && lua_gettop(L) == 1);
  require(!strcmp(lua_tostring(L, 1), "replacement"));
  lua_pushinteger(L, 31);
  lua_pushinteger(L, 47);
  return 2;
}

static int nested_failure(lua_State *L) {
  require(lua_gettop(L) == 1 && lua_istable(L, 1));
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushvalue(L, 1);
  return lua_error(L);
}

static int native_method(lua_State *L) {
  /* A preceding __index can leave a field key in its second slot. */
  require(lua_type(L, 1) == LUA_TTABLE && lua_type(L, 2) == LUA_TNONE);
  require(lua_gettop(L) == 1);
  require(++methods == 1);
  if (method_bytes) {
    lua_newuserdatauv(L, method_bytes, 0);
    lua_pop(L, 1);
  }
  if (action == BORROW_STACK || action == BORROW_RESULT)
    borrow_during_call(L);
  if (action == REPLACE_RECEIVER) {
    lua_pushliteral(L, "replacement");
    lua_replace(L, 1);
    require(lua_type(L, 1) == LUA_TSTRING);
    return lua_yieldk(L, 0, 1, resume_method);
  }
  if (action == NESTED_RESULT || action == NESTED_FAILURE) {
    /* The inner error carries the receiver through a collection. The outer
     * boundary must still be able to return or catch a different error. */
    lua_pushcfunction(L, nested_failure);
    lua_pushvalue(L, 1);
    require(lua_pcall(L, 1, 0, 0) == LUA_ERRRUN);
    require(lua_gettop(L) == 2 && lua_rawequal(L, 1, 2));
    lua_pop(L, 1);
    if (action == NESTED_RESULT) {
      lua_pushinteger(L, 31);
      return 1;
    }
  }
  if (action == FAIL_METHOD || action == NESTED_FAILURE)
    return luaL_error(L, "failed method");
  if (action == HOOK_IN_METHOD || action == HOOK_RESULT)
    lua_sethook(L, observe, LUA_MASKCALL | LUA_MASKRET, 0);
  if (action == GROW_STACK || action == MOVE_RESULT) {
    require(lua_checkstack(L, 4096));
    lua_gc(L, LUA_GCCOLLECT);
  }
  if (action == CLOSE_RESULT) {
    lua_newtable(L);
    lua_newtable(L);
    lua_pushcfunction(L, close_result);
    lua_setfield(L, -2, "__close");
    lua_setmetatable(L, -2);
    lua_toclose(L, -1);
  }
  lua_pushinteger(L, 31);
  if (action >= ONE_RESULT && action <= CLOSE_RESULT)
    return 1;
  lua_pushinteger(L, 47);
  return action == YIELD_METHOD ? lua_yield(L, 2) : 2;
}

static void push_child(lua_State *L) {
  lua_newtable(L);
  if (action == FORWARDED) {
    lua_newtable(L);
    lua_pushvalue(L, -1);
    lua_setfield(L, -2, "__index");
  }
  if (action == LUA_METHOD)
    require(luaL_loadstring(L, "return 31, 47") == LUA_OK);
  else
    lua_pushcfunction(L, native_method);
  lua_setfield(L, -2, "read");
  if (action == FORWARDED)
    lua_setmetatable(L, -2);
}

static int native_field(lua_State *L) {
  size_t len;
  require(lua_istable(L, 1) && lua_type(L, 2) == LUA_TSTRING);
  const char *key = lua_tolstring(L, 2, &len);
  if (action == BINARY_FIELD)
    require(len == 6 && !memcmp(key, "ch\0ild", len));
  else
    require(len == 5 && !memcmp(key, "child", len));
  require(lua_gettop(L) == 2 && ++fields == 1);
  if (action == BORROW_STACK) {
    borrow_during_call(L);
    require(lua_istable(L, 2) && lua_rawequal(L, 1, 2));
  }
  if (action == FAIL_FIELD)
    return luaL_error(L, "failed field");
  if (action == INSTALL_HOOK)
    lua_sethook(L, observe, LUA_MASKCALL | LUA_MASKRET, 0);
  if (action == GROW_STACK)
    require(lua_checkstack(L, 2048));
  push_child(L);
  if (action == FORWARDED || action == BINARY_FIELD) {
    /* Cache the result as a C field. A binary Lua key names only its
     * prefix here, even when the pointer came straight from argument 2. */
    lua_pushvalue(L, -1);
    lua_setfield(L, 1, key);
    lua_pushvalue(L, 2);
    require(lua_rawget(L, 1) ==
            (action == BINARY_FIELD ? LUA_TNIL : LUA_TTABLE));
    lua_pop(L, 1);
    lua_pushstring(L, action == BINARY_FIELD ? "ch" : "child");
    require(lua_rawget(L, 1) == LUA_TTABLE && lua_rawequal(L, -1, -2));
    lua_pop(L, 1);
  }
  return action == YIELD_FIELD ? lua_yield(L, 1) : 1;
}

/* Resume with the yielded values as results of the interrupted call.
 * Neither __index nor the method may execute twice on a side exit. */
static unsigned run_field_case(lua_State *L, int ref, int interval, int full,
                               int present, int named) {
  lua_State *co = lua_newthread(L);
  int n;
  fields = methods = closed = 0;
  events = returned = 0;
  require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TFUNCTION);
  lua_createtable(
      co, 0,
      named && (present || action == FORWARDED || action == BINARY_FIELD));
  if (named)
    luaL_setmetatable(co, "field_receiver");
  else {
    lua_newtable(co);
    if (action == LUA_FIELD)
      require(luaL_loadstring(co, "local get = ...\n"
                                  "return function(t,k) return get(t,k) end") ==
              LUA_OK);
    lua_pushcfunction(co, native_field);
    if (action == LUA_FIELD)
      lua_call(co, 1, 1);
    lua_setfield(co, -2, "__index");
    lua_setmetatable(co, -2);
  }
  if (present) {
    push_child(co);
    lua_setfield(co, -2, "child");
  }
  if (interval)
    lua_sethook(co, observe_count, LUA_MASKCOUNT | (full ? LUA_MASKRET : 0),
                interval);
  int status = lua_resume(co, NULL, 1, &n);
  if (action == YIELD_FIELD || action == YIELD_METHOD ||
      action == REPLACE_RECEIVER) {
    int expected = action == YIELD_FIELD ? 1 : action == YIELD_METHOD ? 2 : 0;
    require(status == LUA_YIELD && n == expected);
    lua_gc(L, LUA_GCCOLLECT);
    status = lua_resume(co, NULL, n, &n);
  }
  require(fields == !present &&
          methods == (action != FAIL_FIELD && action != LUA_METHOD));
  require(closed == (action == CLOSE_RESULT));
  if (action == FAIL_FIELD || action == FAIL_METHOD ||
      action == NESTED_FAILURE) {
    const char *reason =
        action == FAIL_FIELD ? "failed field" : "failed method";
    require(status == LUA_ERRRUN && strstr(lua_tostring(co, -1), reason));
  } else {
    require(status == LUA_OK && n == 2);
    require(lua_tointeger(co, 1) == 31 && lua_tointeger(co, 2) == 47);
  }
  if (action == INSTALL_HOOK || action == HOOK_IN_METHOD ||
      action == HOOK_RESULT)
    require(returned >= 2);
  lua_sethook(co, NULL, 0, 0);
  lua_pop(L, 1);
  return events;
}

static unsigned run_field(lua_State *L, int ref, int interval, int full,
                          int present) {
  unsigned count = run_field_case(L, ref, interval, full, present, 0);
  if (action != LUA_FIELD)
    require(count == run_field_case(L, ref, interval, full, present, 1));
  return count;
}

/* Keep the same host stack across protected calls, including errors.
 * The stack prefix belongs to the host and a failed yield cannot suspend
 * either native callback across the protected boundary. */
static unsigned protected_field(lua_State *co, int ref, int present, int wanted,
                                int interval, int full) {
  fields = methods = closed = 0;
  events = returned = 0;
  require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TFUNCTION);
  lua_createtable(co, 1, 1);
  luaL_setmetatable(co, "field_receiver");
  if (present) {
    push_child(co);
    lua_setfield(co, -2, "child");
  }
  if (interval)
    lua_sethook(co, observe_count, LUA_MASKCOUNT | (full ? LUA_MASKRET : 0),
                interval);
  int status = LUA_OK;
  if (action == DIRECT)
    lua_call(co, 1, wanted);
  else
    status = lua_pcall(co, 1, wanted, 0);
  lua_sethook(co, NULL, 0, 0);
  require(lua_isyieldable(co));
  require(fields == !present &&
          methods == (action != FAIL_FIELD && action != YIELD_FIELD));
  require(lua_tointeger(co, 1) == 73 && lua_status(co) == LUA_OK);
  if (action == FAIL_FIELD || action == FAIL_METHOD || action == YIELD_FIELD ||
      action == YIELD_METHOD || action == NESTED_FAILURE) {
    const char *reason =
        action == FAIL_FIELD ? "failed field" : "failed method";
    if (action == YIELD_METHOD || action == YIELD_FIELD)
      reason = "yield";
    require(status == LUA_ERRRUN && lua_gettop(co) == 2);
    require(strstr(lua_tostring(co, -1), reason));
  } else {
    int count = wanted == LUA_MULTRET ? 2 : wanted;
    require(status == LUA_OK && lua_gettop(co) == count + 1);
    if (count > 0)
      require(lua_tointeger(co, 2) == 31);
    if (count > 1)
      require(lua_tointeger(co, 3) == 47);
    for (int i = 3; i <= count; ++i)
      require(lua_isnil(co, i + 1));
  }
  lua_settop(co, 1);
  return events;
}

static int heap_bytes(lua_State *L) {
  int kb = lua_gc(L, LUA_GCCOUNT);
  return kb * 1024 + lua_gc(L, LUA_GCCOUNTB);
}

/* Compare identical calls after warming both payload sizes. The parent
 * must see the extra bytes exactly once after the child returns its loan. */
static void check_method_charges(lua_State *L, int pair) {
  action = ONE_RESULT;
  lua_gc(L, LUA_GCSTOP);
  for (int resume = 0; resume <= 1; ++resume) {
    int charged[2];
    for (int i = 0; i < 4; ++i) {
      int n, before;
      lua_State *co = lua_newthread(L);
      fields = methods = 0;
      method_bytes = 16 + (i % 2) * 32;
      require(lua_rawgeti(co, LUA_REGISTRYINDEX, pair) == LUA_TFUNCTION);
      lua_createtable(co, 1, 1);
      luaL_setmetatable(co, "field_receiver");
      before = heap_bytes(L);
      if (resume)
        require(lua_resume(co, NULL, 1, &n) == LUA_OK && n == 2);
      else
        require(lua_pcall(co, 1, 2, 0) == LUA_OK);
      require(fields == 1 && methods == 1);
      charged[i % 2] = heap_bytes(L) - before;
      lua_pop(L, 1);
    }
    require(charged[1] == charged[0] + 32);
  }
  method_bytes = 0;
  lua_gc(L, LUA_GCRESTART);
}

/* Compare heap growth at the protected boundary with collection on and
 * off. Warm the allocation classes before measuring the temporary graph. */
static void check_call_growth(lua_State *L, lua_State *co, int pair) {
  for (int i = 0; i < 128; ++i)
    protected_field(co, pair, 1, 2, 0, 0);
  int growth[2];
  for (int stopped = 0; stopped <= 1; ++stopped) {
    lua_gc(L, LUA_GCCOLLECT);
    if (stopped)
      lua_gc(L, LUA_GCSTOP);
    int before = heap_bytes(L);
    for (int i = 0; i < 256; ++i)
      protected_field(co, pair, 1, 2, 0, 0);
    growth[stopped] = heap_bytes(L) - before;
  }
  lua_gc(L, LUA_GCRESTART);
  require(growth[1] > 0);
  require(growth[0] < growth[1] / (method_bytes ? 4 : 2));
}

/* Compare the same protected calls with and without collection. Retain
 * one table through a registry entry and another through the stack prefix
 * while subsequent calls keep allocating in the same size classes. */
static void check_call_temps(lua_State *L, int pair) {
  lua_gc(L, LUA_GCCOLLECT);
  lua_State *co = lua_newthread(L);
  lua_pushinteger(co, 73);
  action = ONE_RESULT;
  check_call_growth(L, co, pair);
  lua_gc(L, LUA_GCCOLLECT);
  lua_createtable(co, 1, 1);
  lua_pushinteger(co, 101);
  lua_rawseti(co, -2, 1);
  int ref = luaL_ref(co, LUA_REGISTRYINDEX);
  for (int i = 0; i < 128; ++i)
    protected_field(co, pair, 1, 2, 0, 0);
  require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TTABLE);
  luaL_unref(co, LUA_REGISTRYINDEX, ref);
  lua_createtable(co, 1, 1);
  lua_pushinteger(co, 202);
  lua_rawseti(co, -2, 1);
  for (int i = 0; i < 64; ++i) {
    fields = methods = 0;
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, pair) == LUA_TFUNCTION);
    lua_createtable(co, 1, 1);
    luaL_setmetatable(co, "field_receiver");
    require(lua_pcall(co, 1, 2, 0) == LUA_OK);
    require(lua_tointeger(co, -1) == 47 && lua_tointeger(co, -2) == 31);
    lua_pop(co, 2);
  }
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_rawgeti(co, 2, 1) == LUA_TNUMBER);
  require(lua_tointeger(co, -1) == 101);
  require(lua_rawgeti(co, 3, 1) == LUA_TNUMBER);
  require(lua_tointeger(co, -1) == 202);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
}

static unsigned payload_finalized;

static int finalize_payload(lua_State *L) {
  require(lua_rawlen(L, 1) == 32);
  require(*(unsigned char *)lua_touserdata(L, 1) == 74);
  payload_finalized++;
  return 0;
}

/* A native method allocates a temporary on the same stack that supplied
 * its receiver. Exercise both the private and the escaped payload cases. */
static void check_call_payloads(lua_State *L, int pair) {
  lua_gc(L, LUA_GCCOLLECT);
  lua_State *co = lua_newthread(L);
  lua_pushinteger(co, 73);
  action = ONE_RESULT;
  method_bytes = 32;
  check_call_growth(L, co, pair);
  lua_gc(L, LUA_GCCOLLECT);
  payload_finalized = 0;
  lua_newtable(co);
  lua_pushcfunction(co, finalize_payload);
  lua_setfield(co, -2, "__gc");
  int meta = luaL_ref(co, LUA_REGISTRYINDEX);
  lua_newtable(co);
  *(unsigned char *)lua_newuserdatauv(co, 32, 0) = 74;
  lua_rawgeti(co, LUA_REGISTRYINDEX, meta);
  lua_setmetatable(co, -2);
  int retained = luaL_ref(co, LUA_REGISTRYINDEX);
  lua_pop(co, 1);
  for (int i = 0; i < 128; ++i)
    protected_field(co, pair, 1, 2, 0, 0);
  lua_newtable(co);
  *(unsigned char *)lua_newuserdatauv(co, 32, 0) = 75;
  lua_remove(co, -2);
  for (int i = 0; i < 64; ++i) {
    fields = methods = 0;
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, pair) == LUA_TFUNCTION);
    lua_createtable(co, 1, 1);
    luaL_setmetatable(co, "field_receiver");
    require(lua_pcall(co, 1, 2, 0) == LUA_OK);
    lua_pop(co, 2);
  }
  lua_gc(L, LUA_GCCOLLECT);
  require(payload_finalized == 0 && lua_gettop(co) == 2);
  require(lua_type(co, 2) == LUA_TUSERDATA);
  require(*(unsigned char *)lua_touserdata(co, 2) == 75);
  require(lua_rawgeti(co, LUA_REGISTRYINDEX, retained) == LUA_TUSERDATA);
  require(*(unsigned char *)lua_touserdata(co, -1) == 74);
  luaL_unref(co, LUA_REGISTRYINDEX, retained);
  luaL_unref(co, LUA_REGISTRYINDEX, meta);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  require(payload_finalized == 1);
  method_bytes = 0;
}

/* Private turnover must keep the shared collector running. The parent
 * holds the weak table while the child repeatedly drops mixed batches. */
static void check_call_progress(lua_State *L, int pair) {
  lua_State *co = lua_newthread(L);
  lua_pushinteger(co, 73);
  action = ONE_RESULT;
  method_bytes = 32;
  require(luaL_dostring(L, "return setmetatable({}, {__mode='v'})") == LUA_OK);
  lua_gc(L, LUA_GCCOLLECT);
  lua_newtable(L);
  lua_rawseti(L, -2, 1);
  require(lua_rawgeti(L, -1, 1) == LUA_TTABLE);
  lua_pop(L, 1);
  int type = LUA_TTABLE;
  for (int i = 0; i < 256 && type == LUA_TTABLE; ++i) {
    for (int j = 0; j < 256; ++j)
      protected_field(co, pair, 1, 2, 0, 0);
    type = lua_rawgeti(L, -1, 1);
    lua_pop(L, 1);
  }
  require(type == LUA_TNIL);
  method_bytes = 0;
  lua_pop(L, 2);
}

/* Fill the same pages from fresh stacks, keeping a payload alive across
 * later returns both as a result and as a suspended method argument. */
static int payload_method(lua_State *L) {
  require(lua_rawgeti(L, 1, 1) == LUA_TUSERDATA);
  unsigned char value = *(unsigned char *)lua_touserdata(L, -1);
  if (value == 1)
    return lua_yield(L, 1);
  if (value == 2)
    return lua_error(L);
  if (value != 0)
    lua_pushinteger(L, value);
  return 1;
}

static void check_first_payloads(lua_State *L, int pair, int collector) {
  enum { WARMUP = 64, SAMPLE = 256 };
  int top = lua_gettop(L), n, growth[2], start = 0;
  lua_State *held[3];
  require(luaL_newmetatable(L, "first_payload"));
  lua_pushcfunction(L, payload_method);
  lua_setfield(L, -2, "read");
  lua_pushvalue(L, -1);
  lua_setfield(L, -2, "__index");
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < WARMUP + 2 * SAMPLE; ++i) {
    /* Allow a collection with or without the idle host string backing. */
    if (i == WARMUP || i == WARMUP + SAMPLE) {
      lua_gc(L, LUA_GCCOLLECT);
      if (i == WARMUP + SAMPLE)
        lua_gc(L, LUA_GCSTOP);
      start = heap_bytes(L);
    }
    lua_State *co = lua_newthread(L);
    int payload = i < 3 ? i : 3 + (i - 3) % 253;
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, pair) == LUA_TFUNCTION);
    lua_createtable(co, 1, 1);
    for (int j = 0; j < 6; ++j) {
      lua_createtable(co, 1, 0);
      *(unsigned char *)lua_newuserdatauv(co, 32, 0) = (unsigned char)payload;
      lua_rawseti(co, -2, 1);
      if (j != 5)
        lua_pop(co, 1);
    }
    luaL_setmetatable(co, "first_payload");
    lua_setfield(co, -2, "child");
    int status = lua_resume(co, NULL, 1, &n);
    require(status == (i == 1 ? LUA_YIELD : i == 2 ? LUA_ERRRUN : LUA_OK));
    if (i < 3)
      held[i] = co;
    else {
      require(n == 2 && lua_tointeger(co, 1) == payload &&
              lua_tointeger(co, 2) == 47);
      lua_pop(co, 2);
      lua_pop(L, 1);
    }
    if (i + 1 == WARMUP + SAMPLE || i + 1 == WARMUP + 2 * SAMPLE)
      growth[i + 1 == WARMUP + 2 * SAMPLE] = heap_bytes(L) - start;
  }
  lua_gc(L, LUA_GCRESTART);
  require(growth[1] > 0);
  if (collector == LUA_GCGEN) {
    if (growth[0] >= growth[1])
      fprintf(stderr, "host heap growth was %d bytes running and %d stopped\n",
              growth[0], growth[1]);
    require(growth[0] < growth[1]);
  }
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < 3; ++i) {
    int index = i == 0 ? 1 : -1;
    require(lua_type(held[i], index) == LUA_TUSERDATA);
    require(*(unsigned char *)lua_touserdata(held[i], index) == i);
  }
  require(lua_resume(held[1], NULL, 1, &n) == LUA_OK && n == 2);
  require(lua_type(held[1], 1) == LUA_TUSERDATA &&
          *(unsigned char *)lua_touserdata(held[1], 1) == 1);
  lua_settop(L, top);
  lua_gc(L, LUA_GCCOLLECT);
}

static void check_protected_fields(lua_State *L, int collector) {
  lua_gc(L, LUA_GCCOLLECT);
  require(luaL_dostring(
              L,
              "local values = {[31] = 31, other = 47}\n"
              "local function read(i) return values[i], values.other end\n"
              "local function pair(i) return i, 47 end\n"
              "return function(x) return read(x.child:read()) end,\n"
              "       function(x) return pair(x.child:read()) end") == LUA_OK);
  int pair = luaL_ref(L, LUA_REGISTRYINDEX);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  check_method_charges(L, pair);
  check_call_temps(L, pair);
  check_call_payloads(L, pair);
  check_call_progress(L, pair);
  check_first_payloads(L, pair, collector);
  /* Keep the first stack and its result alive as another stack allocates
   * and collects. Both stacks can then enter protected calls again. */
  require(luaL_dostring(L, "local result = {47}\n"
                           "local function pair(i) return i, result end\n"
                           "return function(x) "
                           "return pair(x.child:read()) end") == LUA_OK);
  action = ONE_RESULT;
  lua_State *co = lua_newthread(L);
  lua_pushinteger(co, 73);
  fields = methods = 0;
  lua_pushvalue(L, -2);
  lua_xmove(L, co, 1);
  lua_remove(L, -2);
  lua_createtable(co, 1, 1);
  luaL_setmetatable(co, "field_receiver");
  require(lua_pcall(co, 1, 2, 0) == LUA_OK && fields == 1 && methods == 1);
  lua_State *other = lua_newthread(L);
  lua_pushinteger(other, 73);
  protected_field(other, pair, 1, 2, 0, 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(lua_gettop(co) == 3 && lua_tointeger(co, 2) == 31);
  require(lua_istable(co, 3) && lua_rawgeti(co, 3, 1) == LUA_TNUMBER);
  require(lua_tointeger(co, -1) == 47);
  lua_settop(co, 1);
  protected_field(co, pair, 0, 2, 0, 0);
  protected_field(other, pair, 0, 2, 0, 0);
  lua_pop(L, 1);
  const enum field_action cases[] = {DIRECT,       FORWARDED,    ONE_RESULT,
                                     FAIL_FIELD,   YIELD_FIELD,  FAIL_METHOD,
                                     YIELD_METHOD, BORROW_STACK, GROW_STACK};
  for (int present = 0; present <= 1; ++present) {
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      action = cases[i];
      if (present && (action == FAIL_FIELD || action == YIELD_FIELD))
        continue;
      protected_field(co, ref, present, 2, 0, 0);
    }
    action = NESTED_FAILURE;
    protected_field(co, pair, present, 2, 0, 0);
    action = NESTED_RESULT;
    protected_field(co, pair, present, 2, 0, 0);
    action = ONE_RESULT;
    /* A sparse integer lookup needs ordinary dispatch after the method.
     * The pair can finish its tail read before reacquiring the gate. */
    for (int wanted = LUA_MULTRET; wanted <= 4; ++wanted) {
      protected_field(co, ref, present, wanted, 0, 0);
      protected_field(co, pair, present, wanted, 0, 0);
    }
    for (int interval = 1; interval <= 16; ++interval) {
      unsigned ordinary = protected_field(co, ref, present, 2, interval, 1);
      require(ordinary == protected_field(co, ref, present, 2, interval, 0));
    }
  }
  lua_pop(L, 1);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
  luaL_unref(L, LUA_REGISTRYINDEX, pair);
  lua_gc(L, LUA_GCCOLLECT);
}

static int captured_method(lua_State *L) {
  int slot = lua_upvalueindex(1);
  int *value = lua_touserdata(L, slot);
  require(lua_gettop(L) == 1 && lua_istable(L, 1));
  require(value != NULL && lua_touserdata(L, lua_upvalueindex(2)) == NULL);
  int next = *value + 1;
  lua_pushboolean(L, 0);
  lua_replace(L, slot);
  require(lua_touserdata(L, slot) == NULL);
  int *payload = lua_newuserdatauv(L, sizeof(*payload), 0);
  *payload = next;
  lua_replace(L, slot);
  borrow_during_call(L);
  require(lua_touserdata(L, slot) == payload);
  lua_pushinteger(L, *payload);
  return lua_isyieldable(L) ? lua_yield(L, 1) : 1;
}

/* The forwarded method and its live capture must survive a stack loan,
 * collection, and a yield. Replace the method in the same dictionary. */
static void check_method_closures(lua_State *L) {
  int initial[] = {17, 81};
  require(luaL_dostring(L,
                        "return function(x) "
                        "local n = x.child:read() return n + 1 end") == LUA_OK);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  require(luaL_newmetatable(L, "captured_method"));
  lua_newtable(L);
  lua_pushvalue(L, -1);
  lua_setfield(L, -3, "__index");
  for (int i = 0; i < 2; ++i) {
    lua_pushlightuserdata(L, &initial[i]);
    lua_pushcclosure(L, captured_method, 1);
    lua_setfield(L, -2, "read");
    for (int resume = 0; resume <= 1; ++resume) {
      int n;
      lua_State *co = lua_newthread(L);
      require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TFUNCTION);
      lua_createtable(co, 0, 1);
      lua_newtable(co);
      luaL_setmetatable(co, "captured_method");
      lua_setfield(co, -2, "child");
      if (resume) {
        require(lua_resume(co, NULL, 1, &n) == LUA_YIELD && n == 1);
        require(lua_tointeger(co, -1) == initial[i] + 2);
        lua_gc(L, LUA_GCCOLLECT);
        require(lua_resume(co, NULL, 1, &n) == LUA_OK && n == 1);
      } else
        require(lua_pcall(co, 1, 1, 0) == LUA_OK);
      require(lua_tointeger(co, -1) == initial[i] + 2 + resume);
      lua_pop(L, 1);
    }
  }
  lua_pop(L, 2);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
}

static void check_field_calls(lua_State *L, int collector) {
  check_method_closures(L);
  require(luaL_newmetatable(L, "field_receiver"));
  lua_pushcfunction(L, native_field);
  lua_setfield(L, -2, "__index");
  lua_pop(L, 1);
  check_protected_fields(L, collector);
  /* The field key can contain a zero byte. Compare the direct resume
   * with a return hook that keeps the call in the ordinary VM. */
  require(luaL_dostring(L, "local function pair(a,b) return a,b end "
                           "return function(x) "
                           "return pair(x['ch\\0ild']:read()) end") == LUA_OK);
  int binary = luaL_ref(L, LUA_REGISTRYINDEX);
  action = BINARY_FIELD;
  run_field(L, binary, 0, 0, 0);
  for (int interval = 1; interval <= 16; ++interval) {
    unsigned ordinary = run_field(L, binary, interval, 1, 0);
    require(ordinary == run_field(L, binary, interval, 0, 0));
  }
  luaL_unref(L, LUA_REGISTRYINDEX, binary);
  /* Forward both open results, including with a leading argument and
   * a Lua caller requesting an extra result. Keep the vararg fallback
   * and the fixed-result method call in the same hook and yield matrix. */
  require(
      luaL_dostring(
          L,
          "local function pair(...) return ... end\n"
          "local function take(tag,a,b) return a,b end\n"
          "local tag = {}\n"
          "local function tagged(t,a,b) if t == tag then return a,b end end\n"
          "local function pass(x) return take(7,x.child:read()) end\n"
          "return pass, function(x) local a,b,c = pass(x)\n"
          " if c == nil then return a,b end end,\n"
          "function(x) return pair(x.child:read()) end,\n"
          "function(x) return tagged(\n tag,\n x.child:read()) end,\n"
          "function(x) local a,b = x.child:read()\n"
          " return a,b end") == LUA_OK);
  for (int i = 0; i < 5; ++i) {
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    for (int present = 0; present < 2; ++present) {
      for (action = DIRECT; action <= FAIL_METHOD; ++action) {
        if (present && (action == LUA_FIELD || action == FAIL_FIELD ||
                        action == YIELD_FIELD || action == INSTALL_HOOK))
          continue;
        run_field(L, ref, 0, 0, present);
      }
      /* A Lua __index forces a side exit before the field. Count the
       * preceding capture loads exactly once on both paths. */
      for (action = FORWARDED; action <= LUA_FIELD; ++action) {
        if (present && action == LUA_FIELD)
          continue;
        for (int interval = 1; interval <= 16; ++interval) {
          unsigned ordinary = run_field(L, ref, interval, 1, present);
          require(ordinary == run_field(L, ref, interval, 0, present));
        }
      }
    }
    luaL_unref(L, LUA_REGISTRYINDEX, ref);
  }
  /* The tail consumer can be a guarded read, a vararg function, or
   * another field sequence. A miss must pass the native result exactly
   * once, even when the consumer could itself start a fresh resume. */
  require(luaL_dostring(
              L, "local function pair(x) return x, 47 end\n"
                 "local items = {[31]=31, second=47}\n"
                 "local function read(x) return items[x], items.second end\n"
                 "local obj = {child={read=function() return 47 end}}\n"
                 "local function nested(x)\n"
                 " local t = obj\n"
                 " local other = t.child:read()\n"
                 " return x, other end\n"
                 "local function take(...)\n"
                 " assert(select('#', ...) == 1)\n"
                 " return ..., 47 end\n"
                 "return function(x) return read(x.child:read()) end,\n"
                 "function(x) return pair(x.child:read()) end,\n"
                 "function(x) return nested(x.child:read()) end,\n"
                 "function(x) return take(x.child:read()) end") == LUA_OK);
  for (int i = 0; i < 4; ++i) {
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    for (int present = 0; present < 2; ++present) {
      action = NESTED_FAILURE;
      run_field(L, ref, 0, 0, present);
      action = NESTED_RESULT;
      run_field(L, ref, 0, 0, present);
      for (action = ONE_RESULT; action <= CLOSE_RESULT; ++action) {
        run_field(L, ref, 0, 0, present);
        for (int interval = 1; interval <= 16; ++interval) {
          unsigned ordinary = run_field(L, ref, interval, 1, present);
          require(ordinary == run_field(L, ref, interval, 0, present));
        }
      }
    }
    luaL_unref(L, LUA_REGISTRYINDEX, ref);
  }
}

static int child_index(lua_State *L) {
  require(!strcmp(luaL_checkstring(L, 2), "child"));
  lua_rawgeti(L, 1, 1);
  return 1;
}

static int read_first(lua_State *L) {
  lua_pushinteger(L, 31);
  return 1;
}

static int read_second(lua_State *L) {
  lua_pushinteger(L, 47);
  return 1;
}

/* SELF must see the method installed by the preceding GETFIELD, even
 * when the same receiver layout and method slot were used last time. */
static int replace_child_method(lua_State *L) {
  child_index(L);
  require(lua_getmetatable(L, -1));
  require(lua_getfield(L, -1, "read") == LUA_TFUNCTION);
  lua_CFunction old = lua_tocfunction(L, -1);
  require(old == read_first || old == read_second);
  lua_pop(L, 1);
  lua_pushcfunction(L, old == read_first ? read_second : read_first);
  lua_setfield(L, -2, "read");
  lua_pop(L, 1);
  return 1;
}

/* Reuse one call site across unrelated layouts. A replacement light C
 * function has the same value tag and can occupy the very same slot. */
static void check_method_replacement(lua_State *L) {
  require(luaL_dostring(L, "return function(x) local a = x.child:read() "
                           "return a end") == LUA_OK);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  require(luaL_newmetatable(L, "indexed_parent"));
  lua_pushcfunction(L, child_index);
  lua_setfield(L, -2, "__index");
  lua_pop(L, 1);
  for (int i = 0; i < 64; ++i) {
    if (i == 32) {
      require(luaL_getmetatable(L, "indexed_parent") == LUA_TTABLE);
      lua_pushcfunction(L, replace_child_method);
      lua_setfield(L, -2, "__index");
      lua_pop(L, 1);
    }
    const char *name = (i & 2) ? "wide_child" : "small_child";
    if (luaL_newmetatable(L, name)) {
      lua_pushvalue(L, -1);
      lua_setfield(L, -2, "__index");
    }
    /* Grow one metatable between pairs of calls, leaving the other small. */
    if (i % 4 == 2) {
      for (int j = 0; j < 8; ++j) {
        lua_pushfstring(L, "decoy%d", i * 8 + j);
        lua_pushboolean(L, 1);
        lua_rawset(L, -3);
      }
    }
    /* Each pair leaves read_second installed. In the second half only
     * __index changes the binding, starting each pair with read_first. */
    if (i < 32) {
      lua_pushcfunction(L, (i & 1) ? read_second : read_first);
      lua_setfield(L, -2, "read");
    }
    lua_pop(L, 1);
    if (i % 7 == 0)
      lua_gc(L, LUA_GCCOLLECT);

    lua_State *co = lua_newthread(L);
    int n;
    lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
    lua_createtable(co, 1, 1);
    luaL_setmetatable(co, "indexed_parent");
    lua_pushboolean(co, 1);
    lua_setfield(co, -2, "decoy");
    lua_newtable(co);
    luaL_setmetatable(co, name);
    lua_rawseti(co, -2, 1);
    require(lua_resume(co, NULL, 1, &n) == LUA_OK && n == 1);
    require(lua_tointeger(co, 1) == ((i & 1) ? 47 : 31));
    lua_pop(L, 1);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
}

/* Two method names share a receiver and both resolve to light C functions.
 * A remembered position can still hold a callable for the wrong key. */
static void check_forwarded_names(lua_State *L) {
  require(luaL_dostring(L, "return function(x) local a = x.child:left() "
                           "return a end, function(x) "
                           "local a = x.child:right() return a end") == LUA_OK);
  int right = luaL_ref(L, LUA_REGISTRYINDEX);
  int left = luaL_ref(L, LUA_REGISTRYINDEX);
  require(luaL_newmetatable(L, "named_parent"));
  lua_pushcfunction(L, child_index);
  lua_setfield(L, -2, "__index");
  lua_pop(L, 1);
  require(luaL_newmetatable(L, "named_child"));
  /* Both dictionaries have both names. A stale __index would still
   * resolve to a valid function, but return the opposite result. */
  lua_pushcfunction(L, read_second);
  lua_setfield(L, -2, "left");
  lua_pushcfunction(L, read_first);
  lua_setfield(L, -2, "right");
  lua_newtable(L);
  lua_pushcfunction(L, read_first);
  lua_setfield(L, -2, "left");
  lua_pushcfunction(L, read_second);
  lua_setfield(L, -2, "right");
  int dictionary = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_pop(L, 1);

  lua_State *co = lua_newthread(L);
  lua_pushstring(co, "warm string cache");
  lua_pop(co, 1);
  for (int i = 0; i < 32; ++i) {
    if (i % 7 == 6)
      lua_gc(L, LUA_GCCOLLECT);
    int self = (i / 8) % 2;
    if (i % 8 == 0) {
      require(luaL_getmetatable(L, "named_child") == LUA_TTABLE);
      if (self)
        lua_pushvalue(L, -1);
      else
        lua_rawgeti(L, LUA_REGISTRYINDEX, dictionary);
      lua_setfield(L, -2, "__index");
      lua_pop(L, 1);
    }
    int which = (i / 2) % 2;
    lua_rawgeti(co, LUA_REGISTRYINDEX, which ? right : left);
    lua_createtable(co, 1, 0);
    luaL_setmetatable(co, "named_parent");
    lua_newtable(co);
    luaL_setmetatable(co, "named_child");
    lua_rawseti(co, -2, 1);
    require(lua_pcall(co, 1, 1, 0) == LUA_OK && lua_gettop(co) == 1);
    require(lua_tointeger(co, 1) == (which != self ? 47 : 31));
    lua_pop(co, 1);
  }
  lua_pop(L, 1);
  luaL_unref(L, LUA_REGISTRYINDEX, dictionary);
  luaL_unref(L, LUA_REGISTRYINDEX, left);
  luaL_unref(L, LUA_REGISTRYINDEX, right);
}

static void check_text(lua_State *co, int index, const char *expected) {
  size_t length;
  require(lua_type(co, index) == LUA_TSTRING);
  const char *text = lua_tolstring(co, index, &length);
  require(length == strlen(expected) && !memcmp(text, expected, length));
}

/* The same five values cross protected calls, hooks and resumed frames. */
static void check_read_results(lua_State *co, int base, int wanted, int two) {
  int count = wanted == LUA_MULTRET ? 5 : wanted;
  require(lua_gettop(co) == base + count);
  require(lua_isinteger(co, base + 1) &&
          lua_tointeger(co, base + 1) == (two ? 19 : 23));
  if (count == 1)
    return;
  require(lua_isinteger(co, base + 2) && lua_tointeger(co, base + 2) == 61);
  require(lua_isboolean(co, base + 3) && lua_toboolean(co, base + 3));
  check_text(co, base + 4, "literal");
  check_text(co, base + 5, two ? "two" : "one");
  for (int i = 6; i <= count; ++i)
    require(lua_isnil(co, base + i));
}

static unsigned run_reads(lua_State *L, int ref, int interval, int full) {
  lua_State *co = lua_newthread(L);
  events = 0;
  returned = 0;
  if (interval)
    lua_sethook(co, observe_count, LUA_MASKCOUNT | (full ? LUA_MASKRET : 0),
                interval);
  else
    lua_sethook(co, observe, LUA_MASKCALL | LUA_MASKRET, 0);
  lua_pushcfunction(co, identity);
  for (int i = 0; i < 36; ++i) {
    int wanted = i % 3 == 0 ? LUA_MULTRET : i % 3 == 1 ? 1 : 7;
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TFUNCTION);
    lua_pushstring(co, i % 2 ? "two" : "one");
    /* An explicit error handler always takes the ordinary protected path. */
    require(lua_pcall(co, 1, wanted, full) == LUA_OK);
    check_read_results(co, 1, wanted, i % 2);
    lua_settop(co, 1);
  }
  if (!interval)
    require(returned == 36);
  lua_settop(co, 0);
  require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TFUNCTION);
  lua_pushstring(co, "two");
  int n;
  require(lua_resume(co, full ? L : NULL, 1, &n) == LUA_OK && n == 5);
  check_read_results(co, 0, n, 1);
  lua_sethook(co, NULL, 0, 0);
  lua_pop(L, 1);
  return events;
}

/* Exercise every payload size with zero, one and two user values, both
 * across a collection and while reusing the host cache. Even an empty
 * payload must preserve its address and user values. */
static void check_userdata_layouts(lua_State *L) {
  static const size_t sizes[] = {0, 1, 13, 2048};
  const int nsizes = sizeof(sizes) / sizeof(sizes[0]);
  for (int i = 0; i < 9 * nsizes; ++i) {
    lua_State *co = lua_newthread(L);
    int count = i % 3, results;
    size_t size = sizes[(i / 3) % nsizes];
    lua_pushcfunction(co, identity);
    unsigned char *data = lua_newuserdatauv(co, size, count);
    require(data != NULL);
    memset(data, i + 1, size);
    for (int j = 1; j <= count; ++j) {
      require(lua_getiuservalue(co, 2, j) == LUA_TNIL);
      lua_pop(co, 1);
      lua_pushinteger(co, i + j);
      require(lua_setiuservalue(co, 2, j));
    }
    require(lua_getiuservalue(co, 2, count + 1) == LUA_TNONE);
    lua_pop(co, 1);
    require(lua_resume(co, NULL, 1, &results) == LUA_OK && results == 1);
    if (i < 3 * nsizes)
      lua_gc(L, LUA_GCCOLLECT);
    require(lua_touserdata(co, 1) == data && lua_rawlen(co, 1) == size);
    for (size_t j = 0; j < size; ++j)
      require(data[j] == i + 1);
    for (int j = 1; j <= count; ++j) {
      require(lua_getiuservalue(co, 1, j) == LUA_TNUMBER);
      require(lua_tointeger(co, -1) == i + j);
      lua_pop(co, 1);
    }
    lua_pop(L, 1);
  }
}

static void check_sparse_keys(lua_State *L) {
  const lua_Integer keys[] = {0, -1, LUA_MININTEGER, LUA_MAXINTEGER, 1024};
  for (size_t j = 0; j < sizeof(keys) / sizeof(keys[0]); ++j) {
    lua_State *co = lua_newthread(L);
    int n;
    lua_pushcfunction(co, identity);
    lua_newtable(co);
    lua_pushboolean(co, 1);
    lua_rawseti(co, 2, keys[j]);
    lua_pushnil(co);
    lua_rawseti(co, 2, keys[j]);
    require(lua_rawgeti(co, 2, keys[j]) == LUA_TNIL);
    lua_pop(co, 1);
    *(size_t *)lua_newuserdatauv(co, sizeof(size_t), 1) = j;
    lua_rawseti(co, 2, keys[j]);
    for (int i = 1; i <= 32; ++i) {
      lua_pushinteger(co, i);
      lua_rawseti(co, 2, i);
      lua_pushfstring(co, "field%d", i);
      lua_pushinteger(co, -i);
      lua_rawset(co, 2);
    }
    require(lua_resume(co, L, 1, &n) == LUA_OK && n == 1);
    lua_gc(L, LUA_GCCOLLECT);
    require(lua_rawlen(co, 1) == 32);
    require(lua_rawgeti(co, 1, keys[j]) == LUA_TUSERDATA);
    require(*(size_t *)lua_touserdata(co, -1) == j);
    require(lua_getfield(co, 1, "field32") == LUA_TNUMBER);
    require(lua_tointeger(co, -1) == -32);
    lua_pop(L, 1);
  }
}

/* Grow an inline hash using both native insertion paths. Keep the payloads
 * reachable only through the table across publication and a full collection. */
static void check_host_hash_growth(lua_State *L, int array) {
  static const char *names[] = {"first", "second", "third",   "fourth",
                                "fifth", "sixth",  "seventh", "eighth"};
  for (int hint = 0; hint <= 4; ++hint) {
    for (int numeric = 0; numeric <= 1; ++numeric) {
      lua_State *co = lua_newthread(L);
      /* Keep a full hash on the same stack so a second resize can use
       * the remaining space on the first allocation page. */
      lua_newtable(co);
      for (int i = 0; i < 8; ++i) {
        lua_pushinteger(co, i);
        lua_setfield(co, 1, names[i]);
      }
      lua_createtable(co, array, hint);
      if (array) {
        int *element = lua_newuserdatauv(co, sizeof(*element), 0);
        *element = 73;
        lua_rawseti(co, 2, 1);
      }
      for (int i = 0; i < 8; ++i) {
        if (!numeric)
          lua_pushstring(co, names[i]);
        int *payload = lua_newuserdatauv(co, sizeof(*payload), 0);
        *payload = 100 + i;
        if (numeric)
          lua_rawseti(co, 2, -i);
        else
          lua_rawset(co, 2);
      }
      lua_xmove(co, L, 1);
      lua_remove(L, -2);
      lua_gc(L, LUA_GCCOLLECT);
      require(lua_rawlen(L, -1) == (size_t)array);
      if (array) {
        require(lua_rawgeti(L, -1, 1) == LUA_TUSERDATA);
        require(*(int *)lua_touserdata(L, -1) == 73);
        lua_pop(L, 1);
      }
      for (int i = 0; i < 8; ++i) {
        int type =
            numeric ? lua_rawgeti(L, -1, -i) : lua_getfield(L, -1, names[i]);
        require(type == LUA_TUSERDATA);
        require(*(int *)lua_touserdata(L, -1) == 100 + i);
        lua_pop(L, 1);
      }
      lua_pushinteger(L, 73);
      lua_setfield(L, -2, "extra");
      require(lua_getfield(L, -1, "extra") == LUA_TNUMBER);
      require(lua_tointeger(L, -1) == 73);
      lua_pop(L, 2);
    }
  }
}

static void check_mixed_tables(lua_State *L) {
  for (int n = 1; n <= 6; n++) {
    for (int fields = 0; fields <= 9; fields++) {
      lua_State *co = lua_newthread(L);
      lua_createtable(co, n, fields);
      /* The first array slot is the only Lua reference to the payload.
       * Exercise array-only tables as well as small preallocated hashes. */
      int *payload = lua_newuserdatauv(co, sizeof(*payload), 0);
      *payload = n * 10 + fields;
      lua_rawseti(co, 1, 1);
      for (int i = 2; i <= n; i++) {
        lua_pushinteger(co, i);
        lua_rawseti(co, 1, i);
      }
      for (int i = 1; i <= fields; i++) {
        lua_pushfstring(co, "field%d", i);
        lua_pushinteger(co, -i);
        lua_rawset(co, 1);
      }
      lua_gc(L, LUA_GCCOLLECT);
      require(lua_rawlen(co, 1) == (size_t)n);
      require(lua_rawgeti(co, 1, 1) == LUA_TUSERDATA);
      require(lua_touserdata(co, -1) == payload);
      lua_pop(co, 1);
      /* Force both parts to grow and retain the original layout's values. */
      for (int i = n + 1; i <= 64; i++) {
        lua_pushinteger(co, i);
        lua_rawseti(co, 1, i);
      }
      for (int i = fields + 1; i <= 64; i++) {
        lua_pushfstring(co, "field%d", i);
        lua_pushinteger(co, -i);
        lua_rawset(co, 1);
      }
      lua_gc(L, LUA_GCCOLLECT);
      require(lua_rawlen(co, 1) == 64);
      require(lua_rawgeti(co, 1, 1) == LUA_TUSERDATA);
      require(lua_touserdata(co, -1) == payload && *payload == n * 10 + fields);
      lua_pop(co, 1);
      for (int i = 2; i <= 64; i++) {
        require(lua_rawgeti(co, 1, i) == LUA_TNUMBER);
        require(lua_tointeger(co, -1) == i);
        lua_pop(co, 1);
      }
      for (int i = 1; i <= 64; i++) {
        lua_pushfstring(co, "field%d", i);
        require(lua_rawget(co, 1) == LUA_TNUMBER);
        require(lua_tointeger(co, -1) == -i);
        lua_pop(co, 1);
      }
      lua_pop(L, 1);
      lua_gc(L, LUA_GCCOLLECT);
    }
  }
}

static void *replace_results(void *arg) {
  lua_State *co = arg;
  require(lua_tointeger(co, -2) == -73);
  require(!strcmp(lua_tostring(co, -1), "original"));
  lua_rotate(co, -2, 1);
  lua_pushliteral(co, "other");
  lua_replace(co, -2);
  return NULL;
}

static void *read_userdata(void *arg) {
  lua_State *co = arg;
  require(lua_type(co, -2) == LUA_TSTRING);
  require(!strcmp(lua_tostring(co, -2), "original"));
  int *first = lua_touserdata(co, -1);
  require(first && *first == 41);
  require(lua_rawgeti(co, 1, 0) == LUA_TUSERDATA);
  int *second = lua_touserdata(co, -1);
  require(second && *second == 42 && lua_touserdata(co, -2) == first);
  require(lua_rawgeti(co, 1, 2) == LUA_TNIL);
  require(!lua_touserdata(co, -1) && lua_touserdata(co, -2) == second);
  return NULL;
}

static void check_results(lua_State *L) {
  require(luaL_dostring(L, "return function(x,y) return x,y end") == LUA_OK);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_State *co = lua_newthread(L);
  for (int i = 0; i < 128; i++) {
    size_t n;
    lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
    lua_pushinteger(co, i % 2 ? LUA_MAXINTEGER : -73);
    lua_pushlstring(co, "x\0y", 3);
    require(lua_pcall(co, 2, LUA_MULTRET, 0) == LUA_OK);
    require(lua_isinteger(co, -2));
    require(lua_tointeger(co, -2) == (i % 2 ? LUA_MAXINTEGER : -73));
    const char *text = lua_tolstring(co, -1, &n);
    require(text && n == 3 && !memcmp(text, "x\0y", n));
    lua_pushboolean(co, 0);
    require(!lua_toboolean(co, -1) && lua_type(co, -2) == LUA_TSTRING);
    lua_settop(co, 0);
  }
  /* Exercise both a guarded return and a complete native activation.
   * Another host thread can consume the results and replace them. */
  for (int native = 0; native <= 1; native++) {
    if (native)
      lua_pushcfunction(co, identity);
    else
      lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
    lua_pushinteger(co, -73);
    lua_pushliteral(co, "original");
    int results;
    require(lua_resume(co, NULL, 2, &results) == LUA_OK && results == 2);
    pthread_t worker;
    require(!pthread_create(&worker, NULL, replace_results, co));
    require(!pthread_join(worker, NULL));
    require(!strcmp(lua_tostring(co, -2), "original"));
    require(!strcmp(lua_tostring(co, -1), "other"));
    lua_gc(L, LUA_GCCOLLECT);
    require(!strcmp(lua_tostring(co, -1), "other"));
    lua_pop(co, 2);
  }
  lua_pop(L, 1);
  /* A single raw read shifts both return positions, even if a different
   * host thread consumes them. Exercise an array, a hash and a hole. */
  co = lua_newthread(L);
  lua_createtable(co, 2, 1);
  for (int i = 0; i <= 1; ++i) {
    *(int *)lua_newuserdatauv(co, sizeof(int), 0) = 42 - i;
    lua_rawseti(co, 1, i);
  }
  lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
  lua_pushinteger(co, -73);
  lua_pushliteral(co, "original");
  lua_call(co, 2, 2);
  require(lua_rawgeti(co, 1, 1) == LUA_TUSERDATA);
  pthread_t reader;
  require(!pthread_create(&reader, NULL, read_userdata, co));
  require(!pthread_join(reader, NULL));
  require(lua_isnil(co, -1) && lua_tointeger(co, 2) == -73);
  /* Leave the last payload on a never-resumed child for the collector. */
  require(lua_rawgeti(co, 1, 1) == LUA_TUSERDATA);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  /* Appending a child must retire both top-relative result views. */
  for (int i = 0; i < 32; ++i) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    lua_pushinteger(L, i);
    lua_pushliteral(L, "parent");
    lua_call(L, 2, 2);
    require(lua_type(L, -1) == LUA_TSTRING && lua_isinteger(L, -2));
    co = lua_newthread(L);
    require(lua_type(L, -1) == LUA_TTHREAD && lua_tothread(L, -1) == co);
    require(lua_type(L, -2) == LUA_TSTRING);
    require(!strcmp(lua_tostring(L, -2), "parent"));
    require(lua_tointeger(L, -3) == i);
    lua_pop(L, 3);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
}

static void check_reused_arguments(lua_State *L) {
  lua_State *first = lua_newthread(L);
  lua_State *second = lua_newthread(L);
  for (int i = 0; i < 128; i++) {
    lua_State *a = i % 2 ? first : second;
    lua_State *b = i % 2 ? second : first;
    int n;
    lua_pushcfunction(a, identity);
    lua_newtable(a);
    *(int *)lua_newuserdatauv(a, sizeof(int), 0) = i;
    lua_rawseti(a, -2, 0);
    /* A second stack can allocate and finish while a still owns its
     * arguments. Keep both sets of results alive across collection. */
    lua_pushcfunction(b, identity);
    *(int *)lua_newuserdatauv(b, sizeof(int), 0) = ~i;
    require(lua_resume(b, L, 1, &n) == LUA_OK && n == 1);
    require(lua_resume(a, L, 1, &n) == LUA_OK && n == 1);
    if (i % 8 == 0)
      lua_gc(L, LUA_GCCOLLECT);
    require(lua_rawgeti(a, 1, 0) == LUA_TUSERDATA);
    require(*(int *)lua_touserdata(a, -1) == i);
    require(*(int *)lua_touserdata(b, -1) == ~i);
    lua_pop(a, 2);
    lua_pop(b, 1);
  }
  lua_pop(L, 2);
}

static void interrupt_read(lua_State *co, lua_Debug *ar) {
  require(ar->event == LUA_HOOKCOUNT);
  lua_sethook(co, NULL, 0, 0);
  (void)lua_yield(co, 0);
}

/* A positive 64-bit index must not wrap into the string on ARMhf.
 * Exercise ordinary calls and calls with instruction hooks. */
static void check_string_positions(lua_State *L) {
  for (int hooked = 0; hooked < 2; ++hooked) {
    lua_State *co = lua_newthread(L);
    int n;
    require(luaL_loadstring(co, "local s, i = ...\n"
                                "local b = s:byte(i)\n"
                                "local a = s:sub(i, -1)\n"
                                "local c = s:sub(-i, 1)\n"
                                "local d = s:find('x', i, true)\n"
                                "return a, b, c, d") == LUA_OK);
    lua_pushliteral(co, "xyz");
    lua_pushinteger(co, sizeof(lua_Integer) > 4 ? (lua_Integer)0x100000001LL
                                                : LUA_MAXINTEGER);
    if (hooked)
      lua_sethook(co, observe_count, LUA_MASKCOUNT | LUA_MASKRET, 1);
    require(lua_resume(co, L, 2, &n) == LUA_OK && n == 4);
    require(lua_type(co, 1) == LUA_TSTRING && lua_rawlen(co, 1) == 0);
    require(lua_isnil(co, 2));
    require(strcmp(lua_tostring(co, 3), "x") == 0);
    require(lua_isnil(co, 4));
    lua_pop(L, 1);
  }
}

static void *first_call(void *arg) {
  lua_State *co = arg;
  int n;
  require(lua_resume(co, NULL, 1, &n) == LUA_YIELD && n == 1);
  require(lua_tointeger(co, -1) == 23);
  lua_pop(co, 1);
  return NULL;
}

/* Preserve the live prefix across a guarded read, collection and first
 * frame installation by either a foreign carrier or a Lua caller. */
static void check_first_entry(lua_State *L) {
  require(luaL_dostring(L, "return function() return 23 end, function(x) "
                           "local t = {x}; coroutine.yield(t[1]); "
                           "return t[1] + 1 end") == LUA_OK);
  int body = luaL_ref(L, LUA_REGISTRYINDEX);
  int read = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int paired = 0; paired <= 1; ++paired) {
    if (paired)
      require(luaL_dostring(L, "return coroutine.resume") == LUA_OK);
    lua_State *co = lua_newthread(L);
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, body) == LUA_TFUNCTION);
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, read) == LUA_TFUNCTION);
    require(lua_pcall(co, 0, 1, 0) == LUA_OK && lua_gettop(co) == 2);
    require(lua_checkstack(co, LUA_MINSTACK));
    lua_settop(co, LUA_MINSTACK + 2);
    for (int i = 3; i <= LUA_MINSTACK + 2; ++i)
      require(lua_isnil(co, i));
    lua_settop(co, 2);
    if (paired) {
      /* Keep the coroutine rooted while resume consumes its argument. */
      lua_pushvalue(L, -1);
      lua_insert(L, -3);
      lua_pushinteger(L, lua_tointeger(co, -1));
      lua_pop(co, 1);
      require(lua_pcall(L, 2, 2, 0) == LUA_OK);
      require(lua_toboolean(L, -2) && lua_tointeger(L, -1) == 23);
      lua_pop(L, 2);
    } else {
      pthread_t thread;
      lua_gc(L, LUA_GCCOLLECT);
      require(!pthread_create(&thread, NULL, first_call, co));
      require(!pthread_join(thread, NULL));
    }
    lua_gc(L, LUA_GCCOLLECT);
    int n;
    require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 1);
    require(lua_tointeger(co, -1) == 24 && lua_tothread(L, -1) == co);
    lua_pop(L, 1);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, read);
  luaL_unref(L, LUA_REGISTRYINDEX, body);
}

/* The first registry lookup need not load the eventual callee. Exercise
 * both replacement directions, including a count hook on the new body. */
static void check_replaced_callee(lua_State *L) {
  require(luaL_dostring(L, "return function() return 42 end, function() "
                           "coroutine.yield(17); return 23 end") == LUA_OK);
  int yielding = luaL_ref(L, LUA_REGISTRYINDEX);
  int read = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int i = 0; i < 4; ++i) {
    int suspend = i & 1, n;
    lua_State *co = lua_newthread(L);
    int first = suspend ? read : yielding;
    int second = suspend ? yielding : read;
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, first) == LUA_TFUNCTION);
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, second) == LUA_TFUNCTION);
    lua_replace(co, 1);
    if (i >= 2) {
      lua_sethook(co, interrupt_read, LUA_MASKCOUNT, 1);
      require(lua_resume(co, NULL, 0, &n) == LUA_YIELD && n == 0);
    }
    if (suspend) {
      require(lua_resume(co, NULL, 0, &n) == LUA_YIELD && n == 1);
      require(lua_tointeger(co, -1) == 17);
      lua_pop(co, 1);
    }
    lua_gc(L, LUA_GCCOLLECT);
    require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 1);
    require(lua_tointeger(co, -1) == (suspend ? 23 : 42));
    lua_pop(L, 1);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, read);
  luaL_unref(L, LUA_REGISTRYINDEX, yielding);
}

static void check_resumes(lua_State *L, int ref) {
  lua_State *co = lua_newthread(L);
  int top = lua_gettop(L);
  for (int i = 0; i < 64; ++i) {
    int interrupt = i % 4 == 2, n;
    const char *key = i % 2 ? "two" : "one";
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TFUNCTION);
    lua_pushstring(co, key);
    lua_sethook(co, interrupt_read, LUA_MASKCOUNT, interrupt ? 1 : 10000);
    int status = lua_resume(co, L, 1, &n);
    if (interrupt) {
      require(status == LUA_YIELD && n == 0);
      lua_gc(L, LUA_GCCOLLECT);
      status = lua_resume(co, L, 0, &n);
    }
    require(status == LUA_OK && n == 5);
    check_read_results(co, 0, n, i % 2);
    lua_pop(co, n);
    require(lua_gettop(L) == top && lua_tothread(L, -1) == co);
  }
  lua_pop(L, 1);
}

static void check_ref_value(lua_State *co, int ref, int expected) {
  for (int i = 0; i < 2; ++i) {
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TNUMBER);
    require(lua_isinteger(co, -1) && lua_tointeger(co, -1) == expected);
    lua_pop(co, 1);
  }
}

static void check_reference_changes(lua_State *L) {
  int extra[128];
  lua_State *co = lua_newthread(L);
  lua_pushinteger(L, 42);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  check_ref_value(co, ref, 42);
  /* Grow the directory around the reference, then replace its contents
   * without changing the type. */
  for (int i = 0; i < 128; ++i) {
    lua_pushinteger(L, i);
    extra[i] = luaL_ref(L, LUA_REGISTRYINDEX);
  }
  lua_pushinteger(L, 73);
  lua_rawseti(L, LUA_REGISTRYINDEX, ref);
  lua_gc(L, LUA_GCCOLLECT);
  check_ref_value(co, ref, 73);

  lua_pushvalue(L, LUA_REGISTRYINDEX);
  lua_newtable(L);
  lua_pushinteger(L, 19);
  lua_rawseti(L, -2, ref);
  lua_replace(L, LUA_REGISTRYINDEX);
  check_ref_value(co, ref, 19);
  lua_replace(L, LUA_REGISTRYINDEX);
  check_ref_value(co, ref, 73);

  luaL_unref(L, LUA_REGISTRYINDEX, ref);
  lua_pushliteral(L, "replacement");
  int next = luaL_ref(L, LUA_REGISTRYINDEX);
  require(lua_rawgeti(co, LUA_REGISTRYINDEX, next) == LUA_TSTRING);
  require(!strcmp(lua_tostring(co, -1), "replacement"));
  lua_pop(co, 1);
  luaL_unref(L, LUA_REGISTRYINDEX, next);
  for (int i = 0; i < 128; ++i)
    luaL_unref(L, LUA_REGISTRYINDEX, extra[i]);
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
}

/* A sibling can return references to the main stack's free list while
 * the main stack consumes it. Change the layout during the handoff too. */
enum { reference_count = 1024 };
struct reference_run {
  lua_State *sibling;
  int refs[reference_count];
  unsigned ready;
};

static void *return_references(void *data) {
  struct reference_run *run = data;
  lua_State *L = run->sibling;
  __atomic_store_n(&run->ready, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < reference_count; i++) {
    int ref = run->refs[i];
    require(lua_rawgeti(L, LUA_REGISTRYINDEX, ref) == LUA_TNUMBER);
    require(lua_tointeger(L, -1) == -i);
    lua_pop(L, 1);
    luaL_unref(L, LUA_REGISTRYINDEX, ref);
    if (i % 32 == 0) {
      lua_newtable(L);
      lua_setmetatable(L, LUA_REGISTRYINDEX);
    }
  }
  lua_pushnil(L);
  lua_setmetatable(L, LUA_REGISTRYINDEX);
  return NULL;
}

static void check_reference_handoff(lua_State *L) {
  struct reference_run run = {lua_newthread(L), {0}, 0};
  pthread_t worker;
  int live[reference_count];
  for (int i = 0; i < reference_count; i++) {
    lua_pushinteger(L, -i);
    run.refs[i] = luaL_ref(L, LUA_REGISTRYINDEX);
  }
  require(!pthread_create(&worker, NULL, return_references, &run));
  while (!__atomic_load_n(&run.ready, __ATOMIC_ACQUIRE))
    sched_yield();
  for (int i = 0; i < reference_count; i++) {
    lua_pushinteger(L, i + 1);
    live[i] = luaL_ref(L, LUA_REGISTRYINDEX);
  }
  require(!pthread_join(worker, NULL));
  for (int i = 0; i < reference_count; i++) {
    check_ref_value(run.sibling, live[i], i + 1);
    luaL_unref(L, LUA_REGISTRYINDEX, live[i]);
  }
  lua_pop(L, 1);
}

static void check_array_reads(lua_State *L) {
  require(luaL_dostring(L, "local row = {61, true, 'literal', one=23, two=19}\n"
                           "return function(k)\n"
                           " local t = row\n"
                           " return t[k], t[1], t[2], t[3], k\n"
                           "end") == LUA_OK);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int i = 1; i <= 16; ++i) {
    unsigned expected = run_reads(L, ref, i, 1);
    require(expected && run_reads(L, ref, i, 0) == expected);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, ref);

  /* The third read overwrites the receiver. The next one must follow
   * the nested table, even though its register number hasn't changed. */
  require(luaL_dostring(L, "local row = {11, 22, {33, 44}, 55}\n"
                           "return function(k)\n"
                           " local t = row\n"
                           " local a, b = t[k], t[2]\n"
                           " t = t[3]\n"
                           " return a, b, t[1], t[2]\n"
                           "end") == LUA_OK);
  for (int i = 0; i < 32; ++i) {
    lua_pushvalue(L, -1);
    lua_pushinteger(L, i % 2 ? 1 : 4);
    require(lua_pcall(L, 1, 4, 0) == LUA_OK);
    require(lua_tointeger(L, -4) == (i % 2 ? 11 : 55));
    require(lua_tointeger(L, -3) == 22 && lua_tointeger(L, -2) == 33 &&
            lua_tointeger(L, -1) == 44);
    lua_pop(L, 4);
  }
  lua_pop(L, 1);

  /* A miss after a hit must replay the original call exactly once. */
  require(luaL_dostring(L, "local n = 0\n"
                           "local row = setmetatable({12, 34}, {__index = "
                           "function() n = n + 1; return n end})\n"
                           "return function() local t = row; "
                           "return t[1], t[0], t[2] end") == LUA_OK);
  for (int i = 1; i <= 32; ++i) {
    lua_pushvalue(L, -1);
    require(lua_pcall(L, 0, 3, 0) == LUA_OK);
    require(lua_tointeger(L, -3) == 12 && lua_tointeger(L, -2) == i &&
            lua_tointeger(L, -1) == 34);
    lua_pop(L, 3);
  }
  lua_pop(L, 1);
}

static void check_read_frames(lua_State *L) {
  require(luaL_dostring(L,
                        "local t = {items = {one = 23, two = 19}, 61}\n"
                        "local function read(k)\n"
                        " local a = t.items[k]\n"
                        " return a, t[1], true, 'literal', k\n"
                        "end\n"
                        "local function nested(k)\n"
                        " local a,b,c,d,e = read(k)\n"
                        " return a,b,c,d,e\n"
                        "end\n"
                        "return nested, function(k, ...) return read(k) end") ==
          LUA_OK);
  for (int j = 0; j < 2; j++) {
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    for (int i = 1; i <= 32; ++i) {
      unsigned expected = run_reads(L, ref, i, 1);
      require(expected && run_reads(L, ref, i, 0) == expected);
    }
    for (int i = 1; i <= 20; i++) {
      lua_State *co = lua_newthread(L);
      int n;
      lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
      lua_pushliteral(co, "two");
      lua_sethook(co, interrupt_read, LUA_MASKCOUNT, i);
      int status = lua_resume(co, L, 1, &n);
      if (status == LUA_YIELD) {
        require(n == 0);
        lua_gc(L, LUA_GCCOLLECT);
        status = lua_resume(co, L, 0, &n);
      }
      require(status == LUA_OK && n == 5);
      check_read_results(co, 0, n, 1);
      lua_pop(L, 1);
    }
    luaL_unref(L, LUA_REGISTRYINDEX, ref);
  }
  /* A failed second lookup must recover the original arguments. The
   * metamethod yields once and the caller receives the resumed value. */
  require(luaL_dostring(
              L,
              "local t = {items = setmetatable({}, {__index = function(_, k)\n"
              " return coroutine.yield(k) end})}\n"
              "local function read(k) return t.items[k] end\n"
              "return function(k) return read(k) end") == LUA_OK);
  lua_State *co = lua_newthread(L);
  lua_pushvalue(L, -2);
  lua_xmove(L, co, 1);
  lua_pushliteral(co, "missing");
  int n;
  require(lua_resume(co, L, 1, &n) == LUA_YIELD && n == 1);
  require(!strcmp(lua_tostring(co, -1), "missing"));
  lua_pop(co, 1);
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushinteger(co, 37);
  require(lua_resume(co, L, 1, &n) == LUA_OK && n == 1);
  require(lua_tointeger(co, -1) == 37);
  lua_pop(L, 2);
}

static void read_pair(lua_State *co, int ref, const char *key, int number,
                      const char *text, int wanted) {
  require(lua_rawgeti(co, LUA_REGISTRYINDEX, ref) == LUA_TFUNCTION);
  lua_pushstring(co, key);
  require(lua_pcall(co, 1, wanted, 0) == LUA_OK);
  require(lua_gettop(co) == (wanted == LUA_MULTRET ? 2 : wanted));
  if (wanted != 0) {
    int first = wanted == LUA_MULTRET ? -2 : -wanted;
    require(lua_isinteger(co, first) && lua_tointeger(co, first) == number);
    if (first < -1)
      check_text(co, first + 1, text);
  }
  for (int i = 3; i <= wanted; ++i)
    require(lua_isnil(co, i));
  lua_settop(co, 0);
}

static void *read_after_handoff(void *arg) {
  lua_State *co = arg;
  int ref = (int)lua_tointeger(co, 1);
  lua_pop(co, 1);
  read_pair(co, ref, "one", 17, "red", 2);
  return NULL;
}

/* A zero-argument read can still depend on a mutable capture. Switch
 * between closures on fresh stacks and change the capture while the
 * same function is hot, without forcing a collection at the change. */
static void check_zero_argument_reads(lua_State *L) {
  require(luaL_dostring(L,
                        "local n = 7; return function() return n, 'cell' end,"
                        "function() return 11, 'literal' end") == LUA_OK);
  int literal = luaL_ref(L, LUA_REGISTRYINDEX);
  int cell = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int i = 0; i < 128; ++i) {
    int captured = i >= 32 && i < 96;
    lua_State *co = lua_newthread(L);
    int n;
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, captured ? cell : literal) ==
            LUA_TFUNCTION);
    if (i == 64) {
      lua_pushinteger(co, 19);
      require(lua_setupvalue(co, 1, 1) != NULL);
    }
    if (i == 16 || i == 80)
      lua_gc(L, LUA_GCCOLLECT);
    require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 2);
    require(lua_tointeger(co, -2) == (captured ? (i < 64 ? 7 : 19) : 11));
    check_text(co, -1, captured ? "cell" : "literal");
    lua_pop(L, 1);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, cell);
  luaL_unref(L, LUA_REGISTRYINDEX, literal);
}

static void check_repeated_reads(lua_State *L) {
  lua_gc(L, LUA_GCCOLLECT);
  require(luaL_dostring(
              L, "local row = {17, one='red', two='blue'}\n"
                 "local function read(k) return row[1],row[k] end\n"
                 "local function edit(step)\n"
                 " if step==1 then row[1]=23; row.one='green'\n"
                 " elseif step==2 then\n"
                 "  for i=2,1024 do row[i]=i; row['x'..i]=i end\n"
                 "  row.one='blue'\n"
                 " elseif step==3 then row={29,one='gold'}\n"
                 " else row.one=nil; setmetatable(row,{__index=function()\n"
                 "  error('gone',0) end}) end\n"
                 "end\n"
                 "return read,edit") == LUA_OK);
  int edit = luaL_ref(L, LUA_REGISTRYINDEX);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_State *co = lua_newthread(L);
  const char *colors[] = {"red", "green", "blue", "gold"};
  int values[] = {17, 23, 23, 29};
  for (int step = 0; step < 4; ++step) {
    for (int i = 0; i < 96; ++i)
      read_pair(co, ref, "one", values[step], colors[step],
                (int[]){2, 1, LUA_MULTRET, 0, 3}[i % 5]);
    if (step == 0) {
      unsigned ordinary = 0;
      for (int full = 1; full >= 0; --full) {
        events = 0;
        lua_sethook(co, observe_count, LUA_MASKCOUNT | (full ? LUA_MASKRET : 0),
                    11);
        for (int i = 0; i < 96; ++i)
          read_pair(co, ref, "one", 17, "red", 2);
        if (full)
          ordinary = events;
        else
          require(events && events == ordinary);
      }
      lua_sethook(co, NULL, 0, 0);
      pthread_t worker;
      lua_pushinteger(co, ref);
      require(!pthread_create(&worker, NULL, read_after_handoff, co));
      require(!pthread_join(worker, NULL));
      for (int i = 0; i < 96; ++i) {
        read_pair(co, ref, "two", 17, "blue", LUA_MULTRET);
        read_pair(co, ref, "one", 17, "red", 2);
      }
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, edit);
    lua_pushinteger(L, step + 1);
    require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  }
  lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
  lua_pushliteral(co, "one");
  require(lua_pcall(co, 1, 2, 0) == LUA_ERRRUN);
  require(!strcmp(lua_tostring(co, -1), "gone"));
  lua_pop(co, 1);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
  luaL_unref(L, LUA_REGISTRYINDEX, edit);

  /* The result of GETTABLE can replace the temporary holding its key. */
  require(luaL_dostring(L, "return function(t) return t[t.key] end,"
                           "{key='one',one=42,two=43}") == LUA_OK);
  int table = luaL_ref(L, LUA_REGISTRYINDEX);
  ref = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int i = 0; i < 192; ++i) {
    lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
    lua_rawgeti(co, LUA_REGISTRYINDEX, table);
    if (i == 96) {
      lua_pushliteral(co, "two");
      lua_setfield(co, -2, "key");
    }
    require(lua_pcall(co, 1, 1, 0) == LUA_OK);
    require(lua_tointeger(co, -1) == (i < 96 ? 42 : 43));
    lua_pop(co, 1);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, table);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);

  /* The first result depends on the same key as the second one. */
  require(luaL_dostring(L,
                        "local a,b={x=1,y=2},{x='red',y='blue'}\n"
                        "return function(k) return a[k],b[k] end") == LUA_OK);
  ref = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int i = 0; i < 96; ++i) {
    read_pair(co, ref, "x", 1, "red", 2);
    read_pair(co, ref, "y", 2, "blue", 2);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, ref);

  /* The same read alternates between a direct hit and a metatable call.
   * Each miss must invoke __index exactly once, including consecutive misses.
   */
  require(luaL_dostring(L,
                        "local n=0; local row=setmetatable({},{\n"
                        " __index=function() n=n+1; return n end})\n"
                        "return function(k) return row[k] end,row") == LUA_OK);
  table = luaL_ref(L, LUA_REGISTRYINDEX);
  ref = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_rawgeti(L, LUA_REGISTRYINDEX, table);
  for (int i = 0; i < 32; ++i) {
    lua_pushinteger(L, -1);
    lua_rawseti(L, -2, 1);
    for (int j = 0; j < 3; ++j) {
      if (j == 1) {
        lua_pushnil(L);
        lua_rawseti(L, -2, 1);
      }
      lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
      lua_pushinteger(co, 1);
      require(lua_pcall(co, 1, 1, 0) == LUA_OK);
      require(lua_isinteger(co, -1));
      require(lua_tointeger(co, -1) == (j == 0 ? -1 : 2 * i + j));
      lua_pop(co, 1);
    }
  }
  lua_pop(L, 1);
  luaL_unref(L, LUA_REGISTRYINDEX, table);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);

  /* Repeated reads must not keep an otherwise dead table alive. */
  lua_gc(L, LUA_GCSTOP);
  require(
      luaL_dostring(L, "local v={}; local weak=setmetatable({v},{__mode='v'})\n"
                       "return function() return weak[1] end") == LUA_OK);
  ref = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int i = 0; i < 96; ++i) {
    lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
    require(lua_pcall(co, 0, 1, 0) == LUA_OK && lua_istable(co, -1));
    lua_pop(co, 1);
  }
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  lua_rawgeti(co, LUA_REGISTRYINDEX, ref);
  require(lua_pcall(co, 0, 1, 0) == LUA_OK && lua_isnil(co, -1));
  lua_pop(co, 1);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
  lua_pop(L, 1);
}

/* Reuse the same closure on fresh host stacks. Grow both table images
 * between calls with collection stopped, so a GC cutoff cannot mask a
 * stale slot. Then replace both values in place and change their types. */
static void check_read_storage(lua_State *L) {
  require(luaL_dostring(L,
                        "local row={17, color='red'}\n"
                        "return function() return row[1],row.color end,row") ==
          LUA_OK);
  int row = luaL_ref(L, LUA_REGISTRYINDEX);
  int read = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  lua_rawgeti(L, LUA_REGISTRYINDEX, row);
  for (int step = 0; step < 6; ++step) {
    for (int i = 0; i < 96; ++i) {
      int n;
      lua_State *co = lua_newthread(L);
      lua_rawgeti(co, LUA_REGISTRYINDEX, read);
      require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 2);
      require(lua_isinteger(co, 1) && lua_tointeger(co, 1) == 17 + step);
      check_text(co, 2, step % 2 ? "blue" : "red");
      lua_pop(L, 1);
    }
    if (step < 4) {
      int end = 16 << (2 * step);
      for (int i = 2; i <= end; ++i) {
        lua_pushinteger(L, i);
        lua_rawseti(L, -2, i);
        lua_pushfstring(L, "field%d", i);
        lua_pushinteger(L, -i);
        lua_rawset(L, -3);
      }
    }
    lua_pushinteger(L, 18 + step);
    lua_rawseti(L, -2, 1);
    lua_pushstring(L, step % 2 ? "red" : "blue");
    lua_setfield(L, -2, "color");
  }
  lua_pushboolean(L, 1);
  lua_rawseti(L, -2, 1);
  lua_pushnil(L);
  lua_setfield(L, -2, "color");
  int n;
  lua_State *co = lua_newthread(L);
  lua_rawgeti(co, LUA_REGISTRYINDEX, read);
  require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 2);
  require(lua_isboolean(co, 1) && lua_toboolean(co, 1) && lua_isnil(co, 2));
  lua_pop(L, 2);
  luaL_unref(L, LUA_REGISTRYINDEX, row);
  luaL_unref(L, LUA_REGISTRYINDEX, read);
  lua_gc(L, LUA_GCRESTART);
}

enum update_phase { WARMUP, PUBLISH, MIDPOINT, CONTINUE_WRITES };

struct updates {
  lua_State *L;
  int ref;
  enum update_phase phase;
};

static void await_phase(struct updates *run, enum update_phase phase) {
  while (__atomic_load_n(&run->phase, __ATOMIC_ACQUIRE) != phase)
    sched_yield();
}

static void *publish_rows(void *arg) {
  struct updates *run = arg;
  lua_State *L = run->L;
  await_phase(run, PUBLISH);
  for (int i = 1; i <= 256; i++) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, run->ref);
    lua_pushinteger(L, i);
    require(lua_pcall(L, 1, 0, 0) == LUA_OK);
    if (i % 64 == 0)
      lua_gc(L, LUA_GCCOLLECT);
    if (i == 128) {
      __atomic_store_n(&run->phase, MIDPOINT, __ATOMIC_RELEASE);
      await_phase(run, CONTINUE_WRITES);
    }
  }
  return NULL;
}

static void read_rows(lua_State *co, int read, int keyed, int count, int low,
                      int high) {
  char key[16];
  for (int i = 0; i < count; ++i) {
    lua_rawgeti(co, LUA_REGISTRYINDEX, read);
    int delta = 1;
    if (keyed) {
      int id = 1 + (i / 2) % 64;
      int len = snprintf(key, sizeof(key), "key%d", id);
      key[len + 1] = 'x';
      if (i % 2)
        lua_pushstring(co, key);
      else
        lua_pushlstring(co, key, (size_t)len + 2);
      delta = i % 2 ? id : -id;
    }
    require(lua_pcall(co, keyed, 2, 0) == LUA_OK);
    require(lua_isinteger(co, -2) && lua_isinteger(co, -1));
    lua_Integer generation = lua_tointeger(co, -2);
    require(generation >= low && generation <= high);
    if (keyed)
      require(generation % 64 == 0);
    require(lua_tointeger(co, -1) == generation + delta);
    lua_pop(co, 2);
  }
}

/* Race both halves of publication. Even if one thread runs to completion
 * between time slices, the same reader must see an intermediate row. */
static void read_published_rows(lua_State *L, int keyed) {
  struct updates run = {L, luaL_ref(L, LUA_REGISTRYINDEX), WARMUP};
  int read = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_gc(L, LUA_GCCOLLECT);
  lua_State *co = lua_newthread(L);
  pthread_t writer;
  require(!pthread_create(&writer, NULL, publish_rows, &run));
  read_rows(co, read, keyed, 256, 0, 0);
  __atomic_store_n(&run.phase, PUBLISH, __ATOMIC_RELEASE);
  read_rows(co, read, keyed, 2048, 0, 128);
  await_phase(&run, MIDPOINT);
  read_rows(co, read, keyed, 128, 128, 128);
  __atomic_store_n(&run.phase, CONTINUE_WRITES, __ATOMIC_RELEASE);
  read_rows(co, read, keyed, 2048, 128, 256);
  require(!pthread_join(writer, NULL));
  read_rows(co, read, keyed, 128, 256, 256);
  if (keyed) {
    /* A nil key after a sequence of string keys must still miss. */
    lua_rawgeti(co, LUA_REGISTRYINDEX, read);
    lua_pushnil(co);
    require(lua_pcall(co, 1, 2, 0) == LUA_OK);
    require(lua_isinteger(co, -2) && lua_tointeger(co, -2) == 256);
    require(lua_isnil(co, -1));
    lua_pop(co, 2);
  }
  lua_pop(L, 1);
  luaL_unref(L, LUA_REGISTRYINDEX, read);
  luaL_unref(L, LUA_REGISTRYINDEX, run.ref);
}

/* Reuse one buffer for C and binary keys with a common prefix. A writer
 * grows the hash and replaces the captured table while the reader changes
 * keys. Every lookup must use the value from the selected generation. */
static void check_changing_keys(lua_State *L) {
  require(luaL_dostring(
              L, "local function make(n)\n"
                 " local t={n}\n"
                 " for i=1,64 do local k='key'..i\n"
                 "  t[k]=n+i; t[k..'\\0x']=n-i end\n"
                 " return t end\n"
                 "local t=make(0)\n"
                 "return function(k) local r=t; return r[1],r[k] end,\n"
                 " function(i) if i%64==0 then t=make(i) end\n"
                 " for j=1,8 do t['extra'..(8*i+j)]=i end end") == LUA_OK);
  read_published_rows(L, 1);
}

/* Keep the short names interned on a different stack. Reuse a single
 * address for field writes and binary keys across weak cache cutoffs. */
static void check_changing_fields(lua_State *L) {
  char key[64];
  require(luaL_dostring(L, "local keys = {} for i=1,64 do "
                           "keys[i] = 'field'..i end return keys") == LUA_OK);
  lua_State *co = lua_newthread(L);
  /* Alternate a long string and its prefix at the same address. */
  memset(key, 'a', sizeof(key) - 1);
  key[sizeof(key) - 1] = '\0';
  for (int i = 0; i < 4; i++) {
    key[3] = i % 2 ? '\0' : 'a';
    require(strcmp(lua_pushstring(co, key), key) == 0);
    require(lua_rawlen(co, -1) == strlen(key));
    lua_pop(co, 1);
  }
  /* Keep the original bytes live while replacing the second slot. */
  lua_createtable(co, 0, 2);
  const char *name = lua_pushliteral(co, "original");
  lua_pushvalue(co, 2);
  lua_pushliteral(co, "changed");
  lua_replace(co, 2);
  lua_pushinteger(co, 42);
  lua_setfield(co, 1, name);
  require(lua_getfield(co, 1, "original") == LUA_TNUMBER);
  require(lua_tointeger(co, -1) == 42);
  require(lua_getfield(co, 1, "changed") == LUA_TNIL);
  lua_settop(co, 0);
  lua_pushliteral(co, "warm");
  lua_pop(co, 1);
  for (int i = 1; i <= 256; ++i) {
    int len = snprintf(key, sizeof(key), "field%d", 1 + i % 64);
    key[len + 1] = 'x';
    lua_createtable(co, 0, 2);
    lua_pushlstring(co, key, (size_t)len + 2);
    lua_pushinteger(co, -i);
    lua_rawset(co, -3);
    if (i % 31 == 0)
      lua_gc(L, LUA_GCCOLLECT);
    lua_pushinteger(co, i);
    lua_setfield(co, -2, key);
    if (i % 17 == 0)
      lua_gc(L, LUA_GCCOLLECT);
    lua_pushlstring(co, key, (size_t)len + 2);
    require(lua_rawget(co, -2) == LUA_TNUMBER && lua_tointeger(co, -1) == -i);
    lua_pop(co, 1);
    require(lua_getfield(co, -1, key) == LUA_TNUMBER);
    require(lua_tointeger(co, -1) == i && lua_gettop(co) == 2);
    lua_pop(co, 2);
  }
  lua_pop(L, 2);
}

/* A host can push other strings or mutate the source table after pushing
 * the argument. Resume must read the selected key at call time. */
static void check_pending_key(lua_State *L) {
  require(luaL_dostring(L, "local t={}\n"
                           "for i=1,64 do t['k'..i]='v'..i end\n"
                           "return function(k) return t[k] end,t") == LUA_OK);
  int table = luaL_ref(L, LUA_REGISTRYINDEX);
  int read = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCSTOP);
  lua_rawgeti(L, LUA_REGISTRYINDEX, table);
  for (int i = 0; i < 384; ++i) {
    char key[16], expected[16];
    int n, id = 1 + i % 64;
    lua_State *co = lua_newthread(L);
    lua_rawgeti(co, LUA_REGISTRYINDEX, read);
    snprintf(key, sizeof(key), "k%d", id);
    snprintf(expected, sizeof(expected), "v%d", id);
    lua_pushstring(co, key);
    if (i % 3 == 0) {
      snprintf(key, sizeof(key), "k%d", 1 + id % 64);
      lua_pushstring(co, key);
      lua_pop(co, 1);
      snprintf(key, sizeof(key), "k%d", id);
    }
    if (i == 160 || i == 288) {
      for (int j = 0; j < 4 * i; ++j) {
        lua_pushfstring(L, "extra%d", j);
        lua_pushinteger(L, j);
        lua_rawset(L, -4);
      }
      if (i == 288)
        lua_gc(L, LUA_GCCOLLECT);
    }
    if (i >= 96) {
      snprintf(expected, sizeof(expected), "updated%d", i);
      lua_pushstring(L, expected);
      lua_setfield(L, -3, key);
    }
    require(lua_resume(co, NULL, 1, &n) == LUA_OK && n == 1);
    check_text(co, 1, expected);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
  luaL_unref(L, LUA_REGISTRYINDEX, read);
  luaL_unref(L, LUA_REGISTRYINDEX, table);
  lua_gc(L, LUA_GCRESTART);
}

static void check_parallel_reads(lua_State *L) {
  lua_gc(L, LUA_GCCOLLECT);
  require(luaL_dostring(
              L,
              "local t={row={0, value=1}}\n"
              "local function read() local r=t.row; return r[1],r.value end\n"
              "return read, function(i) t.row={i, value=i+1} end") == LUA_OK);
  read_published_rows(L, 0);
}

static void check_reads(lua_State *L) {
  require(luaL_dostring(L, "local t = {items = {one = 23, two = 19}, 61}\n"
                           "return function(k)\n"
                           " local a = t.items[k]\n"
                           " return a, t[1], true, 'literal', k\n"
                           "end") == LUA_OK);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int i = 0; i < 48; ++i) {
    unsigned expected = run_reads(L, ref, i, 1);
    require(expected && run_reads(L, ref, i, 0) == expected);
  }
  check_resumes(L, ref);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
  /* A short string miss after a hit must replay the original call once.
   * Alternate with a non-string key and check the metamethod's error. */
  require(luaL_dostring(L,
                        "local seen = 0\n"
                        "local t = setmetatable({key = 42}, {__index = "
                        "function(_, k) seen = seen + 1; "
                        "assert(k == (seen%2 == 1 and 'missing' or seen)); "
                        "error(seen, 0) end})\n"
                        "return function(k) return t.key, t[k] end") == LUA_OK);
  ref = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int i = 1; i <= 32; ++i) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    lua_pushstring(L, "key");
    require(lua_pcall(L, 1, 2, 0) == LUA_OK);
    require(lua_tointeger(L, -2) == 42 && lua_tointeger(L, -1) == 42);
    lua_pop(L, 2);
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    if (i % 2)
      lua_pushliteral(L, "missing");
    else
      lua_pushinteger(L, i);
    require(lua_pcall(L, 1, 1, 0) == LUA_ERRRUN && lua_tointeger(L, -1) == i);
    lua_pop(L, 1);
  }
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
}

/* Reenter on a native frame. A return observation must be invalidated by
 * the next write, even if the new value has the same Lua type. */
static int reenter(lua_State *L) {
  for (int i = 0; i < 2048; ++i) {
    size_t size;
    lua_pushvalue(L, 1);
    lua_pushinteger(L, i);
    lua_call(L, 1, 1);
    require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == 3 * i - 2);
    lua_pop(L, 1);
    lua_pushvalue(L, 2);
    lua_pushinteger(L, i);
    lua_call(L, 1, 1);
    if (i % 2) {
      require(lua_type(L, -1) == LUA_TSTRING);
      const char *value = lua_tolstring(L, -1, &size);
      require(value && size == 3 && !memcmp(value, "a\0b", 3));
    } else
      require(lua_isnil(L, -1));
    lua_pushliteral(L, "next");
    lua_replace(L, -2);
    require(!strcmp(lua_tolstring(L, -1, &size), "next") && size == 4);
    lua_pop(L, 1);
    require(lua_gettop(L) == 2);
  }
  return 0;
}

static int protected_integer_reentry(lua_State *L) {
  for (int i = 0; i < 6; ++i) {
    lua_pushvalue(L, 1);
    if (i == 3) {
      /* The same closure now needs __add. Its error must stop at this
       * protected call and the following integer call must still work. */
      lua_pushvalue(L, 2);
      require(lua_pcall(L, 1, 1, 0) == LUA_ERRRUN);
      require(lua_rawequal(L, -1, 2));
    } else {
      lua_pushinteger(L, i == 4 ? LUA_MAXINTEGER : i);
      require(lua_pcall(L, 1, 1, 0) == LUA_OK);
      require(lua_isinteger(L, -1) &&
              lua_tointeger(L, -1) == (i == 4 ? LUA_MININTEGER : i + 1));
    }
    require(lua_gettop(L) == 3);
    lua_pop(L, 1);
  }
  lua_getfield(L, 2, "calls");
  require(lua_tointeger(L, -1) == 1);
  return 0;
}

static void check_reentry(lua_State *L) {
  lua_pushcfunction(L, protected_integer_reentry);
  require(luaL_dostring(L, "return function(i) return i+1 end, "
                           "setmetatable({calls=0}, {__add=function(t) "
                           "t.calls=t.calls+1; error(t,0) end})") == LUA_OK);
  require(lua_pcall(L, 2, 0, 0) == LUA_OK);
  lua_pushcfunction(L, reenter);
  require(luaL_dostring(L, "return function(i) return 3*i-2 end, "
                           "function(i) if i%2 == 1 then return 'a\\0b' end "
                           "return nil end") == LUA_OK);
  require(lua_pcall(L, 2, 0, 0) == LUA_OK);
  require(luaL_dostring(L, "local r = {x=1,y=2,z=3,w=4}\n"
                           "local function read(k) return r[k] end\n"
                           "local function write(k,x) r[k]=x end\n"
                           "return read, write") == LUA_OK);
  for (int i = 0; i < 256; ++i) {
    const char *key = (const char *[]){"x", "y", "z", "w"}[i % 4];
    lua_pushvalue(L, -1);
    lua_pushstring(L, key);
    if (i % 3 == 0)
      lua_pushnil(L);
    else if (i % 3 == 1)
      lua_pushinteger(L, LUA_MAXINTEGER - i);
    else
      lua_pushstring(L, key);
    require(lua_pcall(L, 2, 0, 0) == LUA_OK);
    lua_pushvalue(L, -2);
    lua_pushstring(L, key);
    require(lua_pcall(L, 1, 1, 0) == LUA_OK);
    if (i % 3 == 0)
      require(lua_isnil(L, -1));
    else if (i % 3 == 1)
      require(lua_tointeger(L, -1) == LUA_MAXINTEGER - i);
    else
      require(!strcmp(lua_tostring(L, -1), key));
    lua_pop(L, 1);
  }
  lua_pop(L, 2);
}

static void *fail_once(void *ud, void *ptr, size_t old, size_t size) {
  int *fail = ud;
  if (*fail && !ptr && size) {
    *fail = 0;
    return NULL;
  }
  /* Fresh pages need not be zeroed, including after the failed refill. */
  int fresh = ptr == NULL;
  void *p = luaL_alloc(NULL, ptr, old, size);
  if (fresh && p)
    memset(p, 0xa5, size);
  return p;
}

static void check_refill_failure(void) {
  int fail = 0;
  lua_State *L = lua_newstate(fail_once, &fail, 0);
  require(L != NULL);
  lua_gc(L, LUA_GCSTOP);
  fail = 1;
  lua_State *co = lua_newthread(L);
  require(!fail && co == lua_tothread(L, -1));
  require(lua_status(co) == LUA_OK && lua_gettop(co) == 0);
  require(lua_type(co, 1) == LUA_TNONE && lua_type(co, 2) == LUA_TNONE);
  lua_pushcfunction(co, identity);
  lua_pushinteger(co, 42);
  int n;
  require(lua_resume(co, NULL, 1, &n) == LUA_OK && n == 1);
  require(lua_tointeger(co, 1) == 42);
  lua_close(L);
}

static int grow_with_closers(lua_State *L) {
  require(lua_gettop(L) == LUA_MINSTACK - 1);
  require(luaL_dostring(L, "local log = {} "
                           "local mt = {__close = function(t) "
                           "  log[#log+1] = t[1] end} "
                           "return log, setmetatable({1}, mt), "
                           "setmetatable({2}, mt)") == LUA_OK);
  lua_toclose(L, -2);
  lua_toclose(L, -1);
  require(lua_checkstack(L, 4096));
  lua_gc(L, LUA_GCCOLLECT);
  lua_settop(L, LUA_MINSTACK);
  return lua_gettop(L);
}

/* Fill the initial API window before first entry. Growing the stack must
 * preserve the arguments as well as both links in the close list. */
static void check_stack_growth(lua_State *L) {
  lua_State *co = lua_newthread(L);
  int n;
  lua_pushcfunction(co, grow_with_closers);
  for (int i = 1; i < LUA_MINSTACK; ++i)
    lua_pushinteger(co, i);
  require(lua_resume(co, NULL, LUA_MINSTACK - 1, &n) == LUA_OK);
  require(n == LUA_MINSTACK);
  for (int i = 1; i < LUA_MINSTACK; ++i)
    require(lua_tointeger(co, i) == i);
  require(lua_rawlen(co, -1) == 2);
  require(lua_checkstack(co, 1));
  for (int i = 1; i <= 2; ++i) {
    require(lua_rawgeti(co, -1, i) == LUA_TNUMBER);
    require(lua_tointeger(co, -1) == 3 - i);
    lua_pop(co, 1);
  }
  lua_pop(L, 1);
}

static void check_storage(lua_State *L) {
  unsigned char saved[LUA_EXTRASPACE];
  memcpy(saved, lua_getextraspace(L), sizeof(saved));
  lua_createtable(L, 256, 0);
  for (int i = 1; i <= 256; ++i) {
    memset(lua_getextraspace(L), i, sizeof(saved));
    lua_sethook(L, observe, LUA_MASKCOUNT, 500 + i);
    lua_State *co = lua_newthread(L);
    lua_sethook(L, NULL, 0, 0);
    require(lua_gethook(co) == observe && lua_gethookcount(co) == 500 + i);
    require(lua_gethookmask(co) == LUA_MASKCOUNT);
    require(lua_status(co) == LUA_OK && lua_gettop(co) == 0);
    require(
        !memcmp(lua_getextraspace(L), lua_getextraspace(co), sizeof(saved)));
    lua_sethook(co, NULL, 0, 0);
    lua_pushinteger(co, i);
    if (i % 3 == 0) {
      require(lua_checkstack(co, 500));
      require(lua_checkstack(co, 4096));
    }
    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
    require(lua_rawgeti(L, LUA_REGISTRYINDEX, ref) == LUA_TTHREAD);
    lua_rawseti(L, -2, i);
    luaL_unref(L, LUA_REGISTRYINDEX, ref);
    if (i % 32 == 0)
      lua_gc(L, LUA_GCCOLLECT);
  }
  /* Recycle unreachable inline stacks across automatic cycles while the
   * original children remain reachable only through the table. Interleave
   * grown stacks and suspended frames with captured locals in each batch. */
  memset(lua_getextraspace(L), 0x5a, sizeof(saved));
  require(luaL_dostring(L, "return function(x) "
                           "coroutine.yield(function() return x end) end") ==
          LUA_OK);
  int suspend = luaL_ref(L, LUA_REGISTRYINDEX);
  lua_createtable(L, 256, 0);
  lua_createtable(L, 256, 0);
  lua_createtable(L, 0, 1);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  lua_setmetatable(L, -2);
  for (int i = 0; i < 4096; ++i) {
    lua_State *co = lua_newthread(L);
    require(lua_gettop(co) == 0 && lua_gethook(co) == NULL);
    require(
        !memcmp(lua_getextraspace(L), lua_getextraspace(co), sizeof(saved)));
    if (i % 16 == 0) {
      int n;
      require(lua_rawgeti(co, LUA_REGISTRYINDEX, suspend) == LUA_TFUNCTION);
      lua_pushinteger(co, -i);
      require(lua_resume(co, L, 1, &n) == LUA_YIELD && n == 1);
      lua_xmove(co, L, 1);
      lua_rawseti(L, -4, 1 + i / 16);
    } else {
      if (i % 16 == 1)
        require(lua_checkstack(co, 512));
      lua_pushinteger(co, -i);
    }
    lua_rawseti(L, -2, 1 + i % 256);
  }
  memcpy(lua_getextraspace(L), saved, sizeof(saved));
  luaL_unref(L, LUA_REGISTRYINDEX, suspend);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < 256; ++i) {
    require(lua_rawgeti(L, -2, i + 1) == LUA_TFUNCTION);
    require(lua_pcall(L, 0, 1, 0) == LUA_OK);
    require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == -16 * i);
    lua_pop(L, 1);
  }
  lua_remove(L, -2);
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushnil(L);
  require(lua_next(L, -2) == 0);
  lua_pop(L, 1);
  /* The table remains the only root after each registry reference is freed. */
  for (int i = 1; i <= 256; ++i) {
    require(lua_rawgeti(L, -1, i) == LUA_TTHREAD);
    lua_State *co = lua_tothread(L, -1);
    require(lua_gettop(co) == 1 && lua_tointeger(co, 1) == i);
    require(*(unsigned char *)lua_getextraspace(co) == (unsigned char)i);
    require(lua_closethread(co, NULL) == LUA_OK && lua_gettop(co) == 0);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
}

/* Hand an unresumed stack to another thread midway through construction.
 * The stack is the only root for the chain during collection. */
enum { CHAIN_BATCH = 768 };

static void *extend_chain(void *arg) {
  lua_State *co = arg;
  int start = lua_isnil(co, -1) ? 0 : CHAIN_BATCH;
  for (int i = start; i < start + CHAIN_BATCH; i++) {
    lua_createtable(co, 2, 0);
    *(int *)lua_newuserdatauv(co, sizeof(int), 0) = i;
    lua_rawseti(co, -2, 1);
    lua_pushvalue(co, -2);
    lua_rawseti(co, -2, 2);
    lua_replace(co, -2);
  }
  return NULL;
}

static void check_allocation_handoff(lua_State *L) {
  lua_State *co = lua_newthread(L);
  pthread_t worker;
  lua_pushnil(co);
  for (int pass = 0; pass < 2; pass++) {
    extend_chain(co);
    require(!pthread_create(&worker, NULL, extend_chain, co));
    require(!pthread_join(worker, NULL));
    lua_gc(L, LUA_GCCOLLECT);
    for (int i = 2 * CHAIN_BATCH - 1; i >= 0; i--) {
      require(lua_rawgeti(co, -1, 1) == LUA_TUSERDATA);
      require(*(int *)lua_touserdata(co, -1) == i);
      lua_pop(co, 1);
      require(lua_rawgeti(co, -1, 2) == (i ? LUA_TTABLE : LUA_TNIL));
      lua_replace(co, -2);
    }
    lua_gc(L, LUA_GCCOLLECT);
  }
  lua_pop(L, 1);
}

static int yield_record(lua_State *co) { return lua_yield(co, 1); }

static void push_record(lua_State *co, int value) {
  lua_createtable(co, 1, 0);
  *(int *)lua_newuserdatauv(co, sizeof(int), 0) = value;
  lua_rawseti(co, -2, 1);
}

static void check_record(lua_State *co, int value) {
  require(lua_rawgeti(co, -1, 1) == LUA_TUSERDATA);
  require(*(int *)lua_touserdata(co, -1) == value);
  lua_pop(co, 1);
}

static void *count_requests(void *ud, void *ptr, size_t old, size_t size) {
  if (!ptr && size)
    ++*(unsigned *)ud;
  return luaL_alloc(NULL, ptr, old, size);
}

/* Keep the VM loan on a sibling and every result rooted. Completing each
 * call before building the next one should require fewer allocations
 * than preparing all the arguments before any coroutine finishes. */
static unsigned record_requests(int collector, int finish_early) {
  enum { count = 48 };
  unsigned requests = 0;
  lua_State *L = lua_newstate(count_requests, &requests, 0);
  require(L != NULL);
  lua_gc(L, collector);
  lua_gc(L, LUA_GCSTOP);
  require(lua_checkstack(L, count + 1));
  lua_newthread(L);
  for (int i = 0; i < count; ++i)
    lua_newthread(L);
  requests = 0;
  for (int i = 0; i < count; ++i) {
    lua_State *co = lua_tothread(L, i + 2);
    lua_pushcfunction(co, identity);
    push_record(co, i);
    if (finish_early) {
      int n;
      require(lua_resume(co, NULL, 1, &n) == LUA_OK && n == 1);
    }
  }
  if (!finish_early) {
    for (int i = 0; i < count; ++i) {
      int n;
      require(lua_resume(lua_tothread(L, i + 2), NULL, 1, &n) == LUA_OK &&
              n == 1);
    }
  }
  unsigned total = requests;
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < count; ++i)
    check_record(lua_tothread(L, i + 2), i);
  lua_close(L);
  return total;
}

/* Keep sparse completed stacks while recycling their neighbours. A result
 * must stay alive exactly as long as its stack retains it. */
static void check_recycled_results(lua_State *L) {
  int top = lua_gettop(L);
  require(luaL_dostring(L, "return setmetatable({}, {__mode='v'})") == LUA_OK);
  int weak = lua_gettop(L);
  lua_newtable(L);
  int kept = lua_gettop(L);
  for (int batch = 0; batch < 2; ++batch) {
    for (int i = 1; i <= 256; ++i) {
      int n, id = batch * 256 + i;
      lua_State *co = lua_newthread(L);
      lua_pushcfunction(co, identity);
      push_record(co, id);
      require(lua_resume(co, NULL, 1, &n) == LUA_OK && n == 1);
      require(lua_checkstack(co, 1));
      lua_pushvalue(co, -1);
      lua_xmove(co, L, 1);
      lua_rawseti(L, weak, id);
      if (i % 16 == 0)
        lua_rawseti(L, kept, id);
      else
        lua_pop(L, 1);
    }
    lua_gc(L, LUA_GCCOLLECT);
    for (int id = 1; id <= (batch + 1) * 256; ++id) {
      int type = lua_rawgeti(L, weak, id);
      if (id % 16 == 0) {
        require(type == LUA_TTABLE);
        check_record(L, id);
        require(lua_rawgeti(L, kept, id) == LUA_TTHREAD);
        require(lua_topointer(lua_tothread(L, -1), -1) == lua_topointer(L, -2));
        lua_pop(L, 1);
      } else
        require(type == LUA_TNIL);
      lua_pop(L, 1);
    }
  }
  lua_settop(L, top);
}

/* Collect while one stack is suspended and another has borrowed the
 * pages. Alternate direct results and a capture on the GC object list. */
static void check_suspended_publication(lua_State *L) {
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 0; i < 8; i++) {
    int n;
    lua_State *first = lua_newthread(L);
    lua_pushcfunction(first, yield_record);
    push_record(first, i);
    if (i % 2)
      lua_pushcclosure(first, identity, 1);
    require(lua_resume(first, L, 1, &n) == LUA_YIELD && n == 1);
    lua_State *second = lua_newthread(L);
    lua_pushcfunction(second, identity);
    push_record(second, ~i);
    lua_gc(L, LUA_GCCOLLECT);
    require(lua_resume(second, L, 1, &n) == LUA_OK && n == 1);
    check_record(second, ~i);
    require(lua_resume(first, L, 1, &n) == LUA_OK && n == 1);
    if (i % 2)
      require(lua_getupvalue(first, -1, 1) != NULL);
    check_record(first, i);
    lua_pop(L, 2);
  }
}

/* Race first entry and registry publication with collections on a sibling.
 * The parent keeps the collector and the current child rooted independently. */
struct collection_run {
  lua_State *collector;
  unsigned started, finished;
};

static void *collect_children(void *data) {
  struct collection_run *run = data;
  __atomic_store_n(&run->started, 1, __ATOMIC_RELEASE);
  do {
    lua_gc(run->collector, LUA_GCCOLLECT);
  } while (!__atomic_load_n(&run->finished, __ATOMIC_ACQUIRE));
  return NULL;
}

struct sibling_run {
  lua_State *parent, *child;
  int function, id;
};

static void *resume_sibling(void *data) {
  struct sibling_run *run = data;
  lua_State *co = run->child;
  for (int i = 0; i < 128; i++) {
    int n;
    require(lua_rawgeti(co, LUA_REGISTRYINDEX, run->function) == LUA_TFUNCTION);
    lua_pushinteger(co, run->id + i);
    lua_sethook(co, interrupt_read, LUA_MASKCOUNT, 1);
    require(lua_resume(co, run->parent, 1, &n) == LUA_YIELD && n == 0);
    require(lua_resume(co, run->parent, 0, &n) == LUA_OK && n == 1);
    require(lua_tointeger(co, 1) == run->id + i + 1);
    lua_pop(co, 1);
    require(lua_closethread(co, run->parent) == LUA_OK);
  }
  return NULL;
}

/* The callers share a parent for depth only. Its rooted children and
 * existing stack values must survive sibling resumes and GC handoffs. */
static void check_shared_parent(lua_State *L) {
  int top = lua_gettop(L);
  pthread_t peer, collector;
  lua_pushliteral(L, "sentinel");
  require(luaL_loadstring(L, "local x = ...; return x + 1") == LUA_OK);
  int ref = luaL_ref(L, LUA_REGISTRYINDEX);
  struct collection_run run = {lua_newthread(L), 0, 0};
  struct sibling_run a = {L, lua_newthread(L), ref, 1000};
  struct sibling_run b = {L, lua_newthread(L), ref, 2000};
  require(!pthread_create(&collector, NULL, collect_children, &run));
  while (!__atomic_load_n(&run.started, __ATOMIC_ACQUIRE))
    sched_yield();
  require(!pthread_create(&peer, NULL, resume_sibling, &a));
  resume_sibling(&b);
  require(!pthread_join(peer, NULL));
  __atomic_store_n(&run.finished, 1, __ATOMIC_RELEASE);
  require(!pthread_join(collector, NULL));
  require(lua_gettop(L) == top + 4);
  require(!strcmp(lua_tostring(L, top + 1), "sentinel"));
  require(lua_tothread(L, -2) == a.child && lua_tothread(L, -1) == b.child);
  luaL_unref(L, LUA_REGISTRYINDEX, ref);
  lua_settop(L, top);
}

/* Pop original C arguments with raw stores, then reuse their slots while
 * another thread collects. Argument queries must see the current slots. */
static int complete_record(lua_State *L) {
  int number = (int)luaL_checkinteger(L, 2);
  require(lua_gettop(L) == 4 && lua_type(L, 3) == LUA_TSTRING);
  lua_rawset(L, 1);
  require(lua_type(L, 3) == LUA_TNONE && lua_type(L, 4) == LUA_TNONE);
  lua_rawseti(L, 1, 1);
  require(lua_type(L, 2) == LUA_TNONE);
  lua_createtable(L, 1, 0);
  require(lua_type(L, 2) == LUA_TTABLE);
  *(int *)lua_newuserdatauv(L, sizeof(int), 1) = number;
  require(lua_type(L, 3) == LUA_TUSERDATA);
  lua_rawseti(L, 2, 1);
  return 2;
}

static unsigned released;

static int release_payload(lua_State *L) {
  int *p = lua_touserdata(L, 1);
  require(p && *p == 37);
  *p = 0;
  released++;
  return 0;
}

static int new_payload(lua_State *L) {
  *(int *)lua_newuserdatauv(L, 1024, 0) = 37;
  luaL_setmetatable(L, "host.payload");
  return 1;
}

static void *collect_once(void *data) {
  require(lua_gc(data, LUA_GCCOLLECT) == 0);
  return NULL;
}

static int borrow_during_collection(lua_State *L) {
  pthread_t thread;
  int *p = lua_touserdata(L, 1);
  lua_State *sibling = lua_tothread(L, 2);
  require(p && sibling && *p == 37);
  require(!pthread_create(&thread, NULL, collect_once, sibling));
  require(!pthread_join(thread, NULL));
  require(*p == 37 && lua_touserdata(L, 1) == p);
  return 0;
}

static void check_host_lifetime(lua_State *L) {
  int top = lua_gettop(L), n;
  require(luaL_newmetatable(L, "host.payload"));
  lua_pushcfunction(L, release_payload);
  lua_setfield(L, -2, "__gc");
  lua_pop(L, 1);
  lua_pushcfunction(L, new_payload);
  lua_setglobal(L, "payload");
  /* Hold the shared host cache on a sibling. This coroutine needs its
   * own allocation directory and is never submitted to a scheduler. */
  lua_State *sibling = lua_newthread(L);
  lua_State *co = lua_newthread(L);
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(luaL_loadstring(co, "payload(); return 17") == LUA_OK);
  require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 1);
  require(lua_tointeger(co, 1) == 17 && released == 1);
  lua_pop(co, 1);
  require(luaL_loadstring(co, "local x=payload(); coroutine.yield(x); "
                              "return {x, payload()}") == LUA_OK);
  require(lua_resume(co, NULL, 0, &n) == LUA_YIELD && n == 1);
  int *p = lua_touserdata(co, 1);
  require(p && *p == 37);
  lua_pop(co, 1);
  require(lua_gc(L, LUA_GCCOLLECT) == 0 && released == 1);
  require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 1);
  require(lua_gc(L, LUA_GCCOLLECT) == 0 && released == 1);
  require(lua_rawgeti(co, 1, 1) == LUA_TUSERDATA &&
          lua_touserdata(co, -1) == p);
  require(lua_rawgeti(co, 1, 2) == LUA_TUSERDATA);
  require(*(int *)lua_touserdata(co, -1) == 37);
  lua_settop(co, 0);
  require(lua_gc(L, LUA_GCCOLLECT) == 0 && released == 3);
  require(lua_checkstack(co, 512));
  require(luaL_loadstring(co, "error(payload(),0)") == LUA_OK);
  require(lua_resume(co, NULL, 0, &n) == LUA_ERRRUN);
  require(lua_gc(L, LUA_GCCOLLECT) == 0 && released == 3);
  require(lua_type(co, -1) == LUA_TUSERDATA);
  require(*(int *)lua_touserdata(co, -1) == 37);
  require(lua_closethread(co, NULL) == LUA_ERRRUN);
  require(lua_gc(L, LUA_GCCOLLECT) == 0 && released == 3);
  require(lua_gettop(co) == 1 && lua_type(co, 1) == LUA_TUSERDATA);
  require(*(int *)lua_touserdata(co, 1) == 37);
  lua_settop(co, 0);
  require(lua_gc(L, LUA_GCCOLLECT) == 0 && released == 4);
  require(lua_gc(L, LUA_GCSTOP) == 0);
  require(luaL_loadstring(co, "payload()") == LUA_OK);
  require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 0 && released == 4);
  require(lua_gc(L, LUA_GCRESTART) == 0);
  require(lua_gc(L, LUA_GCCOLLECT) == 0 && released == 5);
  require(luaL_loadstring(
              co, "local collect, other=...; "
                  "local x=payload(); collect(x,other); return x") == LUA_OK);
  lua_pushcfunction(co, borrow_during_collection);
  lua_pushthread(sibling);
  lua_xmove(sibling, co, 1);
  require(lua_resume(co, NULL, 2, &n) == LUA_OK && n == 1 && released == 5);
  require(*(int *)lua_touserdata(co, 1) == 37);
  lua_pop(co, 1);
  require(lua_gc(L, LUA_GCCOLLECT) == 0 && released == 6);
  lua_settop(L, top);
}

static void *step_host_tables(void *data) {
  lua_State *co = data;
  int n;
  require(lua_resume(co, NULL, 2, &n) == LUA_YIELD && n == 1);
  require(lua_istable(co, 1));
  return NULL;
}

/* Preserve an older reference reachable only through a new table across
 * local scans, publication to a sibling, yield and exceptional return. */
static void check_host_table_steps(lua_State *L) {
  int top = lua_gettop(L), n;
  pthread_t peer;
  lua_newthread(L); /* keep the host cache loan off both workers */
  lua_newtable(L);
  int shared = lua_gettop(L);
  lua_State *workers[] = {lua_newthread(L), lua_newthread(L)};
  for (int i = 0; i < 2; i++) {
    lua_State *co = workers[i];
    require(luaL_loadstring(co,
                            "local out,id=... "
                            "local function churn() "
                            "  local last "
                            "  for i=1,96 do last={i,id} end "
                            "  collectgarbage('step',0) "
                            "  return last "
                            "end "
                            "local before=churn() "
                            "local keep={before} "
                            "before=nil "
                            "for i=1,24 do keep.last=churn() end "
                            "assert(keep[1][2]==id and keep.last[1]==96) "
                            "out[id]=keep "
                            "coroutine.yield(keep) "
                            "assert(out[id]==keep and out[3-id].last[2]==3-id) "
                            "churn() "
                            "local result={keep,id} "
                            "if id==2 then error(result,0) end "
                            "return result") == LUA_OK);
    lua_pushvalue(L, shared);
    lua_xmove(L, co, 1);
    lua_pushinteger(co, i + 1);
  }
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  require(!pthread_create(&peer, NULL, step_host_tables, workers[0]));
  step_host_tables(workers[1]);
  require(!pthread_join(peer, NULL));
  require(lua_gc(L, LUA_GCCOLLECT) == 0);
  for (int i = 0; i < 2; i++) {
    lua_State *co = workers[i];
    const void *root = lua_topointer(co, 1);
    lua_pop(co, 1);
    int status = lua_resume(co, NULL, 0, &n);
    require(status == (i == 0 ? LUA_OK : LUA_ERRRUN));
    require(lua_gc(L, LUA_GCCOLLECT) == 0);
    require(lua_checkstack(co, 3));
    require(lua_rawgeti(co, -1, 1) == LUA_TTABLE);
    require(lua_topointer(co, -1) == root);
    require(lua_rawgeti(co, -1, 1) == LUA_TTABLE);
    require(lua_rawgeti(co, -1, 2) == LUA_TNUMBER);
    require(lua_tointeger(co, -1) == i + 1);
    require(lua_closethread(co, NULL) == status);
  }
  lua_settop(L, top);
}

static void check_concurrent_creation(lua_State *L) {
  struct collection_run run = {lua_newthread(L), 0, 0};
  pthread_t thread;
  int results;
  /* Complete the collector's first call so new children can borrow the
   * host cache while the sibling collects. */
  lua_pushcfunction(run.collector, identity);
  require(lua_resume(run.collector, L, 0, &results) == LUA_OK && results == 0);
  require(!pthread_create(&thread, NULL, collect_children, &run));
  while (!__atomic_load_n(&run.started, __ATOMIC_ACQUIRE))
    sched_yield();
  for (int i = 0; i < 512; i++) {
    lua_State *child = lua_newthread(L);
    int n, ref = luaL_ref(L, LUA_REGISTRYINDEX);
    lua_pushcfunction(child, complete_record);
    lua_createtable(child, 1, 2);
    lua_createtable(child, 0, 1);
    lua_pushliteral(child, "payload");
    *(int *)lua_newuserdatauv(child, sizeof(int), 0) = i;
    lua_rawset(child, -3);
    lua_setfield(child, -2, "record");
    lua_pushinteger(child, i);
    lua_pushliteral(child, "serial");
    lua_pushinteger(child, i + 1);
    require(lua_resume(child, L, 4, &n) == LUA_OK && n == 2);
    require(lua_rawgeti(L, LUA_REGISTRYINDEX, ref) == LUA_TTHREAD);
    require(lua_tothread(L, -1) == child);
    require(lua_rawgeti(child, 2, 1) == LUA_TUSERDATA);
    require(*(int *)lua_touserdata(child, -1) == i);
    require(lua_rawgeti(child, 1, 1) == LUA_TNUMBER);
    require(lua_tointeger(child, -1) == i);
    require(lua_getfield(child, 1, "serial") == LUA_TNUMBER);
    require(lua_tointeger(child, -1) == i + 1);
    require(lua_getfield(child, 1, "record") == LUA_TTABLE);
    require(lua_getfield(child, -1, "payload") == LUA_TUSERDATA);
    require(*(int *)lua_touserdata(child, -1) == i);
    lua_pop(L, 1);
    luaL_unref(L, LUA_REGISTRYINDEX, ref);
  }
  __atomic_store_n(&run.finished, 1, __ATOMIC_RELEASE);
  require(!pthread_join(thread, NULL));
  lua_pop(L, 1);
}

/* Runs of live and dead siblings straddle sweep batches. Drop the
 * survivors in a second pass so a lost allocation link cannot hide them. */
static void check_sibling_runs(lua_State *L) {
  enum { count = 257 };
  lua_gc(L, LUA_GCSTOP);
  lua_createtable(L, count, 0);
  lua_createtable(L, 0, 1);
  lua_pushliteral(L, "v");
  lua_setfield(L, -2, "__mode");
  lua_setmetatable(L, -2);
  lua_createtable(L, count, 0);
  for (int i = 1; i <= count; i++) {
    lua_State *child = lua_newthread(L);
    lua_pushcfunction(child, identity);
    lua_pushinteger(child, i);
    if (i % 79 < 9) {
      lua_pushvalue(L, -1);
      lua_rawseti(L, -3, i);
    }
    lua_rawseti(L, -3, i);
  }
  lua_gc(L, LUA_GCRESTART);
  lua_gc(L, LUA_GCCOLLECT);
  for (int i = 1; i <= count; i++) {
    int type = lua_rawgeti(L, -2, i);
    if (i % 79 < 9) {
      int n;
      lua_State *child = lua_tothread(L, -1);
      require(type == LUA_TTHREAD && child != NULL);
      require(lua_resume(child, L, 1, &n) == LUA_OK && n == 1);
      require(lua_tointeger(child, -1) == i);
    } else
      require(type == LUA_TNIL);
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushnil(L);
  require(!lua_next(L, -2));
  lua_pop(L, 1);
}

static int yield_unary(lua_State *L) {
  require(lua_gettop(L) == 1 && lua_isinteger(L, 1));
  if (lua_tointeger(L, 1) % 64 == 0)
    return lua_yield(L, 1);
  return 1;
}

/* A suspended single-result call must consume just the first resume value
 * and continue at the addition, without replaying the callback. */
static void check_unary_resume(lua_State *L) {
  int n;
  lua_State *co = lua_newthread(L);
  require(luaL_loadstring(co, "local f=...; local sum=0; "
                              "for i=1,256 do sum=sum+f(i) end; "
                              "return sum") == LUA_OK);
  lua_pushcfunction(co, yield_unary);
  for (int i = 64; i <= 256; i += 64) {
    require(lua_resume(co, NULL, i == 64 ? 1 : 2, &n) == LUA_YIELD && n == 1);
    require(lua_tointeger(co, -1) == i);
    lua_pop(co, 1);
    lua_gc(L, LUA_GCCOLLECT);
    lua_pushinteger(co, i + 1);
    lua_pushinteger(co, -1);
  }
  require(lua_resume(co, NULL, 2, &n) == LUA_OK && n == 1);
  require(lua_tointeger(co, -1) == 256 * 257 / 2 + 4);
  lua_pop(L, 1);
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  require(argc == 2 && L != NULL);
  require(!strcmp(argv[1], "incremental") || !strcmp(argv[1], "generational"));
  check_refill_failure();
  luaL_openlibs(L);
  int collector = !strcmp(argv[1], "incremental") ? LUA_GCINC : LUA_GCGEN;
  require(record_requests(collector, 1) < record_requests(collector, 0));
  lua_gc(L, collector);
  check_callback_tables(collector);
  check_string_positions(L);
  check_first_entry(L);
  check_replaced_callee(L);
  check_unary_resume(L);
  check_stack_growth(L);
  check_field_calls(L, collector);
  check_method_replacement(L);
  check_forwarded_names(L);
  check_zero_argument_reads(L);
  check_repeated_reads(L);
  check_read_storage(L);
  check_changing_keys(L);
  check_changing_fields(L);
  check_pending_key(L);
  check_parallel_reads(L);
  check_reference_changes(L);
  check_reference_handoff(L);
  check_storage(L);
  check_allocation_handoff(L);
  check_recycled_results(L);
  check_suspended_publication(L);
  check_host_lifetime(L);
  check_host_table_steps(L);
  check_shared_parent(L);
  check_concurrent_creation(L);
  check_sibling_runs(L);
  check_userdata_layouts(L);
  check_sparse_keys(L);
  check_host_hash_growth(L, 0);
  check_host_hash_growth(L, 1);
  check_mixed_tables(L);
  check_reused_arguments(L);
  check_reads(L);
  check_read_frames(L);
  check_array_reads(L);
  check_results(L);
  check_reentry(L);
  check_method_changes(L, NULL);
  check_private_methods(L);
  replace(L, 0);
  for (int i = 0; i < 64; ++i) {
    if (i == 16 || i == 32)
      replace(L, i == 16);
    exercise(L, i, i >= 16 && i < 32);
  }
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCCOLLECT);
  require(writes == 32 && finalized == 32);

  /* Leave a continuation and a large userdata on the first stack while a
   * second one allocates. The first must survive collection and reentry. */
  int n;
  lua_State *co = lua_newthread(L);
  require(luaL_loadstring(co, "local x = ...; coroutine.yield(x); return x") ==
          LUA_OK);
  void *p = lua_newuserdatauv(co, 900, 0);
  require(lua_resume(co, NULL, 1, &n) == LUA_YIELD && n == 1);
  require(lua_touserdata(co, -1) == p);
  lua_pop(co, 1);
  exercise(L, 0, 0);
  require(lua_resume(co, NULL, 0, &n) == LUA_OK && n == 1);
  require(lua_touserdata(co, -1) == p);
  lua_pop(L, 1);

  /* A never-resumed child must also release its cache when swept. */
  lua_pushstring(lua_newthread(L), "unused");
  lua_pop(L, 1);
  lua_gc(L, LUA_GCCOLLECT);
  lua_State *other = lua_newthread(L);
  require(luaL_loadstring(other, "error('expected')") == LUA_OK);
  require(lua_resume(other, NULL, 0, &n) == LUA_ERRRUN);
  require(lua_closethread(other, NULL) == LUA_ERRRUN);
  pthread_t worker;
  require(!pthread_create(&worker, NULL, parallel, other));
  parallel(L);
  require(!pthread_join(worker, NULL));
  lua_close(L);
  require(writes == 32 && finalized == 32);
  return 0;
}
