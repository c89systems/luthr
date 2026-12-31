/* Exercise native dispatch through the ordinary Lua API on every target. */
#include <lauxlib.h>
#include <lstring.h>
#include <lua.h>
#include <lualib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define require(condition)                                                     \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      abort();                                                                 \
    }                                                                          \
  } while (0)

static void first_native_keys(lua_State *state) {
  const lua_Integer keys[] = {0, -1, LUA_MININTEGER, LUA_MAXINTEGER};
  for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
    for (int first = 0; first < 2; ++first) {
      lua_newtable(state);
      for (int j = 0; j < 2; ++j) {
        if (j == first) {
          lua_pushinteger(state, 17);
          lua_rawseti(state, -2, keys[i]);
        } else {
          lua_pushliteral(state, "key");
          lua_pushinteger(state, 23);
          lua_rawset(state, -3);
        }
      }
      for (int pass = 0; pass < 2; ++pass) {
        require(lua_rawgeti(state, -1, keys[i]) == LUA_TNUMBER);
        require(lua_tointeger(state, -1) == 17);
        lua_pop(state, 1);
        require(lua_getfield(state, -1, "key") == LUA_TNUMBER);
        require(lua_tointeger(state, -1) == 23);
        lua_pop(state, 1);
        if (!pass) {
          for (int k = 1; k <= 32; ++k) {
            lua_pushinteger(state, k);
            lua_rawseti(state, -2, k);
          }
        }
      }
      lua_pop(state, 1);
    }
  }
}

static void registry_hint_collisions(lua_State *L) {
  /* The row stride makes every name select the same primary entry. */
  char names[20][256];
  for (int i = 0; i < 20; i++) {
    snprintf(names[i], sizeof(names[i]), "dispatch.registry.%d", i);
    lua_pushinteger(L, i);
    lua_setfield(L, LUA_REGISTRYINDEX, names[i]);
  }
  for (int pass = 0; pass < 3; pass++) {
    for (int warm = 0; warm < 2; warm++) {
      for (int i = 0; i < 20; i++) {
        require(lua_getfield(L, LUA_REGISTRYINDEX, names[i]) == LUA_TNUMBER);
        require(lua_tointeger(L, -1) == 20 * pass + i);
        lua_pop(L, 1);
      }
    }
    for (int i = 0; i < 20; i++) {
      lua_pushinteger(L, 20 * (pass + 1) + i);
      lua_setfield(L, LUA_REGISTRYINDEX, names[i]);
    }
    lua_gc(L, LUA_GCCOLLECT);
  }
  for (int i = 0; i < 20; i++) {
    lua_pushnil(L);
    lua_setfield(L, LUA_REGISTRYINDEX, names[i]);
    require(lua_getfield(L, LUA_REGISTRYINDEX, names[i]) == LUA_TNIL);
    lua_pop(L, 1);
  }
}

static int yield_index(lua_State *state) {
  require(lua_gettop(state) == 2 && lua_istable(state, 1));
  require(lua_checkstack(state, 2048));
  return lua_yield(state, 1);
}

static int resumed_method(lua_State *state) {
  require(lua_gettop(state) == 1 && lua_istable(state, 1));
  require(lua_rawgeti(state, 1, 0) == LUA_TNUMBER);
  return 1;
}

static int new_method(lua_State *state) {
  require(lua_gettop(state) == 1 && lua_istable(state, 1));
  lua_pushinteger(state, 99);
  return 1;
}

static void suspended_index(lua_State *state) {
  lua_State *children[2];
  int results;
  lua_newtable(state);
  lua_pushcfunction(state, yield_index);
  lua_setfield(state, 1, "__index");
  for (int i = 0; i < 2; ++i) {
    lua_State *child = children[i] = lua_newthread(state);
    require(luaL_loadstring(child, "local t=...; local function call(x) "
                                   "return x:answer() end; "
                                   "return call(t), call(t)") == LUA_OK);
    lua_newtable(child);
    lua_pushinteger(child, 40 + i);
    lua_rawseti(child, -2, 0);
    lua_pushvalue(state, 1);
    lua_xmove(state, child, 1);
    require(lua_setmetatable(child, -2));
    require(lua_resume(child, NULL, 1, &results) == LUA_YIELD && results == 1);
    require(strcmp(luaL_checkstring(child, -1), "answer") == 0);
    lua_pop(child, 1);
  }
  /* Resume in reverse order. Only the next SELF sees the new binding. */
  lua_newtable(state);
  lua_pushcfunction(state, new_method);
  lua_setfield(state, -2, "answer");
  lua_setfield(state, 1, "__index");
  lua_gc(state, LUA_GCCOLLECT);
  for (int i = 1; i >= 0; --i) {
    lua_State *child = children[i];
    lua_pushcfunction(child, resumed_method);
    require(lua_resume(child, NULL, 1, &results) == LUA_OK && results == 2);
    require(lua_tointeger(child, -2) == 40 + i);
    require(lua_tointeger(child, -1) == 99);
  }
  lua_settop(state, 0);
}

static void string_lengths(lua_State *state) {
  lua_State *other = lua_newthread(state);
  /* Reuse one address across the short-string boundary. A cached longer
   * value must never satisfy the next prefix, even after a collection. */
  char source[LUAI_MAXSHORTLEN + 2];
  for (unsigned pass = 0; pass < 2; pass++) {
    for (size_t i = 0; i < sizeof(source); i++) {
      size_t n = pass ? i : sizeof(source) - 1 - i;
      size_t actual;
      memset(source, 'x', sizeof(source));
      source[n] = '\0';
      const char *value = lua_pushstring(other, source);
      require(lua_tolstring(other, -1, &actual) == value);
      require(actual == n && memcmp(value, source, n + 1) == 0);
      require(lua_pushstring(other, source) == value);
      lua_pop(other, 2);
    }
    lua_gc(state, LUA_GCCOLLECT);
  }

  lua_pop(state, 1);
}

/* Compare count-event positions with the same code under a return hook.
 * The latter always takes ordinary dispatch, including on loop back edges. */
static struct {
  int mask, calls, ticks;
  int events[4096];
} counted;

static void count_native_hook(lua_State *L, lua_Debug *ar) {
  if (ar->event != LUA_HOOKCOUNT)
    return;
  require(lua_getinfo(L, "l", ar));
  require(counted.ticks < 4096);
  counted.events[counted.ticks++] = counted.calls * 1000 + ar->currentline;
  if (counted.ticks == 5)
    lua_yield(L, 0);
}

static int count_native_step(lua_State *L) {
  int n = ++counted.calls;
  if (lua_gettop(L))
    require(luaL_checkinteger(L, 1) == n);
  if (n == 61) {
    require(lua_checkstack(L, 4096));
    lua_gc(L, LUA_GCCOLLECT);
  }
  if (n == 108) {
    require(luaL_loadstring(L, "return 6 * 7") == LUA_OK);
    lua_call(L, 0, 1);
    require(lua_tointeger(L, -1) == 42);
  }
  if (n == 171)
    lua_sethook(L, count_native_hook, counted.mask, 13);
  if (n == 286)
    lua_sethook(L, count_native_hook, counted.mask | LUA_MASKRET, 11);
  if (n == 344)
    lua_sethook(L, count_native_hook, counted.mask, 23);
  lua_pushinteger(L, n);
  if (n == 237)
    return lua_yield(L, 1);
  return 1;
}

static void check_counted_calls(lua_State *L, const char *script,
                                int interval) {
  int reference[4096], ticks = 0;
  for (int pass = 0; pass < 2; ++pass) {
    lua_State *child = lua_newthread(L);
    int status, results, yields = 0;
    require(luaL_loadstring(child, script) == LUA_OK);
    lua_pushcfunction(child, count_native_step);
    counted.calls = counted.ticks = 0;
    counted.mask = LUA_MASKCOUNT | (pass ? 0 : LUA_MASKRET);
    lua_sethook(child, count_native_hook, counted.mask, interval);
    status = lua_resume(child, L, 1, &results);
    while (status == LUA_YIELD) {
      require(++yields <= 2);
      if (results)
        require(results == 1 && lua_tointeger(child, -1) == 237);
      else
        require(counted.ticks == 5);
      lua_gc(L, LUA_GCCOLLECT);
      status = lua_resume(child, L, results, &results);
    }
    require(status == LUA_OK && results == 1 && yields == 2);
    require(counted.calls == 600 && lua_tointeger(child, -1) == 600);
    if (!pass) {
      ticks = counted.ticks;
      memcpy(reference, counted.events, ticks * sizeof(int));
    } else {
      require(counted.ticks == ticks);
      require(memcmp(reference, counted.events, ticks * sizeof(int)) == 0);
    }
    lua_pop(L, 1);
  }
}

static int zero_arg_step(lua_State *L) {
  require(lua_gettop(L) == 0);
  lua_pushinteger(L, 42);
  return 1;
}

static int sequence_step(lua_State *L) {
  int step = (int)luaL_checkinteger(L, 1);
  if (step == -1)
    return luaL_error(L, "sequence stopped");
  lua_pushinteger(L, step + 1);
  return 1;
}

static int rebind_callback(lua_State *L) {
  lua_Integer i = luaL_checkinteger(L, 1);
  require(i <= 300);
  if (i == 300) {
    lua_Debug caller;
    require(lua_getstack(L, 1, &caller) && lua_getinfo(L, "f", &caller));
    lua_upvaluejoin(L, -1, 1, 2, 1);
    require(lua_checkstack(L, 2048));
  }
  lua_pushinteger(L, i);
  return 1;
}

/* Switch the running loop's first capture to another cell from inside C.
 * The current call returns i, and the next call must return i + 1.
 * Run once with the enclosing frame live and once after it returns. */
static void check_callback_binding(lua_State *L) {
  require(luaL_loadstring(
              L, "local function make(first,second,open) "
                 "local function donor() return second end "
                 "local function run() local n=0 "
                 "for i=1,600 do n=n+first(i,donor) end "
                 "return n end "
                 "if open then return (run()) end return run end "
                 "local a,b=... return make(a,b,true),make(a,b,false)()") ==
          LUA_OK);
  lua_pushcfunction(L, rebind_callback);
  lua_pushcfunction(L, sequence_step);
  require(lua_pcall(L, 2, 2, 0) == LUA_OK);
  require(lua_tointeger(L, -2) == 180600 && lua_tointeger(L, -1) == 180600);
  lua_pop(L, 2);
}

static void check_call_sequence(lua_State *L) {
  luaL_Buffer source;
  luaL_buffinit(L, &source);
  luaL_addstring(&source, "local f=...; local x\n");
  for (int i = 1; i <= 600; ++i) {
    char line[32];
    snprintf(line, sizeof(line), "x=f(%d)\n", i);
    luaL_addstring(&source, line);
  }
  luaL_addstring(&source, "return x");
  luaL_pushresult(&source);
  check_counted_calls(L, lua_tostring(L, -1), 7);
  lua_pop(L, 1);

  /* The second target can change. Resume at that call with the first
   * result intact, including after an error on the previous invocation. */
  require(luaL_dostring(L,
                        "return function(f,g,n) "
                        "local x=f(n); local y=g(x); "
                        "local z=f(y); local w=f(z); return w end") == LUA_OK);
  lua_pushvalue(L, -1);
  lua_pushcfunction(L, sequence_step);
  lua_pushcfunction(L, sequence_step);
  lua_pushinteger(L, -2);
  require(lua_pcall(L, 3, 1, 0) == LUA_ERRRUN);
  require(strstr(lua_tostring(L, -1), "sequence stopped") != NULL);
  lua_pop(L, 1);
  lua_pushcfunction(L, sequence_step);
  require(luaL_dostring(L, "return function(n) return 2*n end") == LUA_OK);
  lua_pushinteger(L, 19);
  require(lua_pcall(L, 3, 1, 0) == LUA_OK && lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
}

static int check_function_arguments(lua_State *L) {
  require(lua_iscfunction(L, 1) && lua_iscfunction(L, 2));
  require(lua_isfunction(L, 3) && !lua_iscfunction(L, 3));
  require(lua_isuserdata(L, 4) && !lua_isstring(L, 4));
  require(!lua_toboolean(L, 5) && lua_type(L, 5) == LUA_TNONE);
  lua_pushvalue(L, 1);
  require(lua_iscfunction(L, -1) && lua_type(L, -1) == LUA_TFUNCTION);
  lua_copy(L, 3, 1);
  require(!lua_iscfunction(L, 1) && lua_isfunction(L, 1));
  return 0;
}

static int check_boolean_argument(lua_State *L) {
  int value = lua_toboolean(L, 1);
  require(lua_isboolean(L, 1) && lua_isboolean(L, 2));
  require(value == lua_toboolean(L, 2));
  require(lua_tointeger(L, 3) == 1);
  if (lua_gettop(L) != 3)
    require(lua_gettop(L) == 5 && lua_tointeger(L, 4) == 2 &&
            lua_tointeger(L, 5) == 3);
  return 0;
}

static int check_moved_arguments(lua_State *L) {
  lua_settop(L, 8);
  require(lua_gettop(L) == 8);
  require(lua_isinteger(L, 1) && lua_tointeger(L, 1) == 41);
  require(lua_isinteger(L, 3) && lua_tointeger(L, 3) > 0 &&
          lua_tointeger(L, 3) <= 600);
  require(lua_isinteger(L, 2) &&
          lua_tointeger(L, 2) == lua_tointeger(L, 3) + 1);
  require(lua_isstring(L, 4) && strcmp(lua_tostring(L, 4), "word") == 0);
  require(lua_isboolean(L, 5) && lua_toboolean(L, 5));
  require(lua_isboolean(L, 6) && !lua_toboolean(L, 6));
  require(lua_tonumber(L, 7) == 2.5);
  require(lua_isinteger(L, 8) && lua_tointeger(L, 8) == 41);
  lua_pushvalue(L, -1);
  require(lua_isinteger(L, -1) && lua_tointeger(L, -1) == 41);
  lua_pushvalue(L, 7);
  require(lua_type(L, -1) == LUA_TNUMBER && !lua_isinteger(L, -1));
  lua_pushvalue(L, 6);
  require(lua_type(L, -1) == LUA_TBOOLEAN && !lua_toboolean(L, -1));
  lua_copy(L, 4, -1);
  require(lua_type(L, -1) == LUA_TSTRING &&
          !strcmp(lua_tostring(L, -1), "word"));
  lua_pop(L, 3);
  require(lua_isinteger(L, -1));
  lua_pushvalue(L, 9);
  require(lua_isnil(L, -1) && !lua_toboolean(L, -1));
  lua_pop(L, 1);
  /* The original depth must stop matching as soon as the stack changes. */
  lua_pushinteger(L, 99);
  lua_settop(L, 8);
  require(lua_gettop(L) == 8 && lua_tointeger(L, -1) == 41);
  lua_settop(L, 7);
  lua_settop(L, 8);
  require(lua_gettop(L) == 8 && lua_isnil(L, -1));
  lua_pushinteger(L, 1);
  return 1;
}

/* A repeated userdata lookup can append an integer under the same lease
 * after copying the key. Neither relative index may retain the old type. */
static int copy_key(lua_State *L) {
  lua_pushvalue(L, 2);
  require(lua_type(L, -1) == LUA_TSTRING);
  lua_pushinteger(L, 7);
  require(lua_isinteger(L, -1) && lua_type(L, -2) == LUA_TSTRING);
  require(lua_tointeger(L, -1) == 7 && !strcmp(lua_tostring(L, -2), "value"));
  return 1;
}

static int read_payload(lua_State *L) {
  require(lua_getmetatable(L, 1));
  require(lua_rawgeti(L, -1, 1) == LUA_TUSERDATA);
  void *payload = lua_touserdata(L, -1);
  require(payload != NULL);
  lua_pushinteger(L, 7);
  require(lua_isinteger(L, -1) && lua_type(L, -2) == LUA_TUSERDATA);
  require(lua_touserdata(L, -1) == NULL && lua_touserdata(L, -2) == payload);
  /* A copy publishes only the type. Resolve the address from the stack
   * and keep the previous number distinct from the new top. */
  lua_pushvalue(L, -2);
  require(lua_type(L, -1) == LUA_TUSERDATA && lua_touserdata(L, -1) == payload);
  require(lua_touserdata(L, -2) == NULL && lua_tointeger(L, -2) == 7);
  lua_pop(L, 1);
  require(lua_touserdata(L, -1) == NULL);
  return 1;
}

static void check_index_append(lua_State *L, lua_CFunction method) {
  require(luaL_loadstring(L,
                          "local u=...; local n=0 "
                          "for i=1,600 do n=n+u.value end return n") == LUA_OK);
  lua_newuserdatauv(L, 1, 0);
  lua_createtable(L, 1, 1);
  lua_newuserdatauv(L, 1, 0);
  lua_rawseti(L, -2, 1);
  lua_pushcfunction(L, method);
  lua_setfield(L, -2, "__index");
  require(lua_setmetatable(L, -2));
  require(lua_pcall(L, 1, 1, 0) == LUA_OK && lua_tointeger(L, -1) == 4200);
  lua_pop(L, 1);
}

static int rebind_loop_fields(lua_State *L) {
  int *calls = lua_touserdata(L, 1);
  require(calls != NULL && lua_gettop(L) == 2);
  require(strcmp(luaL_checkstring(L, 2), "value") == 0);
  if (++*calls == 300) {
    /* Reenter Lua and grow the stack while a mixed loop is suspended.
     * The next field read must use the relocated frame and new method. */
    require(lua_checkstack(L, 2048));
    require(luaL_loadstring(L, "local row = ...; return row.value") == LUA_OK);
    lua_pushvalue(L, 1);
    require(lua_pcall(L, 1, 1, 0) == LUA_OK);
    require(*calls == 301 && lua_tointeger(L, -1) == 2);
    lua_pop(L, 1);
    require(lua_getiuservalue(L, 1, 1) == LUA_TTABLE);
    lua_pushcfunction(L, sequence_step);
    lua_setfield(L, -2, "accept");
    require(lua_getmetatable(L, 1));
    lua_pushcfunction(L, copy_key);
    lua_setfield(L, -2, "__index");
    lua_gc(L, LUA_GCCOLLECT);
  }
  lua_pushinteger(L, 2);
  return 1;
}

/* The captured consumer and userdata method change in the same call.
 * The following iteration must reload both, including the call kind. */
static void check_loop_bindings(lua_State *L) {
  require(luaL_dostring(L, "local sink={accept=assert} "
                           "return sink, function(produce,row) "
                           "  local sum=0; for i=1,600 do "
                           "    sum=sum+sink.accept(produce(i))+row.value "
                           "  end return sum end") == LUA_OK);
  lua_pushcfunction(L, sequence_step);
  *(int *)lua_newuserdatauv(L, sizeof(int), 1) = 0;
  lua_pushvalue(L, -4);
  require(lua_setiuservalue(L, -2, 1));
  lua_createtable(L, 0, 1);
  lua_pushcfunction(L, rebind_loop_fields);
  lua_setfield(L, -2, "__index");
  require(lua_setmetatable(L, -2));
  require(lua_pcall(L, 2, 1, 0) == LUA_OK);
  require(lua_tointeger(L, -1) == 600 * 601 / 2 + 300 * 3 + 300 * 9);
  lua_pop(L, 2);
}

static int pop_copies(lua_State *L) {
  require(lua_gettop(L) == 4 && lua_isstring(L, 3) && lua_isboolean(L, 4));
  lua_pop(L, 2);
  require(lua_isnone(L, 3) && lua_isnone(L, 4));
  lua_pushvalue(L, 3);
  require(lua_isnil(L, -1) && lua_isnil(L, 3));
  lua_pushvalue(L, LUA_REGISTRYINDEX);
  require(lua_istable(L, -1));
  lua_pop(L, 2);
  lua_toclose(L, 2);
  lua_pushvalue(L, -2);
  require(lua_isinteger(L, -1));
  lua_pop(L, 2); /* run __close, which can reenter Lua or raise */
  require(lua_gettop(L) == 1 && lua_isinteger(L, -1));
  return 1;
}

static void check_calls(lua_State *L) {
  require(luaL_loadstring(L, "local f,u=...; local function g() end; "
                             "for i=1,600 do f(math.abs,f,g,u) end") == LUA_OK);
  lua_pushcfunction(L, check_function_arguments);
  lua_newuserdatauv(L, 1, 0);
  require(lua_pcall(L, 2, 0, 0) == LUA_OK);
  check_callback_binding(L);
  check_loop_bindings(L);
  check_index_append(L, copy_key);
  check_index_append(L, read_payload);
  require(luaL_loadstring(
              L, "local f=...; local n=0; "
                 "local h=setmetatable({}, {__close=function() "
                 "  n=n+1; if n==601 then error('close failed') end end}); "
                 "for i=1,600 do assert(f(i,h,'text',true)==i) end; "
                 "local ok,msg=pcall(f,0,h,'text',false); "
                 "assert(not ok and msg:find('close failed')); "
                 "assert(f(42,h,'text',true)==42 and n==602)") == LUA_OK);
  lua_pushcfunction(L, pop_copies);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  /* The move retains its original literal when the source becomes dynamic. */
  require(luaL_loadstring(L, "local f=...; local n=0 "
                             "for i=1,600 do local x=41; local y=x; x=i+1; "
                             "n=n+f(y,x,i,'word',true,false,2.5,y) end "
                             "return n") == LUA_OK);
  lua_pushcfunction(L, check_moved_arguments);
  require(lua_pcall(L, 1, 1, 0) == LUA_OK && lua_tointeger(L, -1) == 600);
  lua_pop(L, 1);
  /* Exercise both outcomes at the same hot call sites, with the comparison
   * in different slots, a short fallback call and a literal-only suffix. */
  require(luaL_loadstring(
              L, "local f=...; local function run(m,n,expected) "
                 "for i=1,600 do f(m==n,expected,1,2,3) end "
                 "for i=1,600 do f(expected,m==n,1,2,3) end "
                 "for i=1,600 do f(m==n,expected,1) end end "
                 "run(2,-1,false); run(2,2,true); run(2,-1,false); "
                 "local m,n=2,-1; for i=1,600 do f(m==n,false,1,2,3) end") ==
          LUA_OK);
  lua_pushcfunction(L, check_boolean_argument);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  require(luaL_loadstring(L, "local function run(f) local x; "
                             "for i=1,600 do x=f() end; return x end; "
                             "assert(run(...) == 42); "
                             "assert(run(function() return 7 end) == 7)") ==
          LUA_OK);
  lua_pushcfunction(L, zero_arg_step);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  check_counted_calls(L,
                      "local f=...; local x\nfor i=1,600 do\n"
                      "  x=f(i)\nend\nreturn x",
                      7);
  check_counted_calls(L,
                      "local f=...; local x\nfor i=1,600 do\n"
                      "  x=f()\nend\nreturn x",
                      1024);
  check_counted_calls(L,
                      "local f=...; local x=0\nfor i=1,300 do\n"
                      "  f(x+1)\n  x=f(x+2)\nend\nreturn x",
                      1);
  check_call_sequence(L);
}

/* Reenter from an ordinary C frame. A change of callee or argument type
 * must invalidate any assumptions made by the preceding integer calls. */
static int reenter(lua_State *L) {
  for (int i = 1; i <= 600; ++i) {
    int alternate = i % 17 == 0;
    lua_pushvalue(L, alternate ? 2 : 1);
    if (i % 23 == 0)
      lua_pushnumber(L, i + 0.5);
    else
      lua_pushinteger(L, i);
    lua_call(L, 1, 1);
    lua_Number input = i + (i % 23 == 0 ? 0.5 : 0);
    require(lua_isinteger(L, -1) == (i % 23 != 0));
    require(lua_tonumber(L, -1) == (alternate ? input - 1 : 2 * input + 1));
    lua_pop(L, 1);
  }
  return 0;
}

/* Vary the requested count after both Lua bodies have warmed up. A
 * discarded result still commits the captured update exactly once. */
static int reenter_results(lua_State *L) {
  const int requests[] = {1, 0, 3, LUA_MULTRET};
  for (int i = 1; i <= 600; ++i) {
    for (int body = 1; body <= 2; ++body) {
      int wanted = requests[i % 4];
      int count = wanted == LUA_MULTRET ? body - 1 : wanted;
      lua_pushvalue(L, body);
      lua_pushinteger(L, i);
      lua_call(L, 1, wanted);
      require(lua_gettop(L) == 2 + count);
      for (int j = 1; j <= count; ++j) {
        if (body == 2 && j == 1) {
          require(lua_isinteger(L, 3));
          require(lua_tointeger(L, 3) == i * (i + 1));
        } else
          require(lua_isnil(L, 2 + j));
      }
      lua_settop(L, 2);
    }
  }
  return 0;
}

/* A protected C call repeatedly invokes a Lua callback. Its first argument
 * escapes, a registry replacement raises an error, and the original
 * function must still run once per call after recovery. */
static int deliver(lua_State *L) {
  char *data = lua_touserdata(L, 1);
  require(data != NULL);
  lua_rawgetp(L, LUA_REGISTRYINDEX, data);
  lua_remove(L, -2);
  lua_pushlstring(L, data, 80);
  lua_call(L, 1, 0);
  return 0;
}

static int dispatch(lua_State *L) {
  char data[80];
  for (int i = 1; i <= 600; i++) {
    int fail = i == 401;
    if (i == 1 || fail || i == 402 || i == 600) {
      lua_pushvalue(L, fail ? 2 : (i == 600 ? 4 : 1));
      lua_rawsetp(L, LUA_REGISTRYINDEX, data);
    }
    memset(data, i == 1 ? 'a' : 'b', sizeof(data));
    lua_pushcfunction(L, deliver);
    lua_pushlightuserdata(L, data);
    int status = lua_pcall(L, 1, 0, 0);
    if (fail) {
      require(status == LUA_ERRRUN && lua_rawequal(L, -1, 3));
      lua_pop(L, 1);
    } else
      require(status == LUA_OK);
    require(lua_gettop(L) == 4);
  }
  lua_pushnil(L);
  lua_rawsetp(L, LUA_REGISTRYINDEX, data);
  return 0;
}

static void check_protected_callback(lua_State *L) {
  require(luaL_loadstring(L, "local run=...; local err={} "
                             "local first,last; local seen=0 "
                             "run(function(s) seen=seen+#s; "
                             "if not first then first=s end end, "
                             "function() error(err) end,err, "
                             "function(s) last=s end) "
                             "assert(seen==598*80 and first==('a'):rep(80) "
                             "and last==('b'):rep(80))") == LUA_OK);
  lua_pushcfunction(L, dispatch);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
}

static void check_arithmetic(lua_State *L) {
  require(luaL_loadstring(L, "local run=...; local n=0 "
                             "run(function(x) n=n+x end, "
                             "function(x) n=n+x; return n end) "
                             "assert(n==360600)") == LUA_OK);
  lua_pushcfunction(L, reenter_results);
  require(lua_pcall(L, 1, 0, 0) == LUA_OK);
  lua_pushcfunction(L, reenter);
  lua_setglobal(L, "reenter");
  require(
      luaL_dostring(
          L,
          "reenter(function(x) return 2*x+1 end, function(x) return x-1 end) "
          "local function sum(x) for i=1,600 do x=x+i end; return x end "
          "assert(sum(0)==180300 and sum(0.5)==180300.5) "
          "assert(sum(math.maxinteger)==math.mininteger+180299) "
          "local x=0; local function add(i) x=x+i end "
          "for i=1,600 do add(i) end; assert(x==180300) "
          "local y=0.0; for i=1,600 do y=y+i*0.5 end; assert(y==90150.0) "
          "assert(math.floor(7.5)==7 and math.sqrt(81)==9)") == LUA_OK);
}

int main(int argc, char **argv) {
  lua_State *L = luaL_newstate();
  require(L != NULL && argc == 2);
  luaL_openlibs(L);
  lua_gc(L, strcmp(argv[1], "incremental") == 0 ? LUA_GCINC : LUA_GCGEN);
  first_native_keys(L);
  registry_hint_collisions(L);
  lua_State *child = lua_newthread(L);
  lua_pushstring(child, "registry cache");
  lua_pop(child, 1);
  registry_hint_collisions(child);
  lua_pop(L, 1);
  suspended_index(L);
  string_lengths(L);
  check_calls(L);
  check_protected_callback(L);
  check_arithmetic(L);
  require(lua_gettop(L) == 0);
  lua_close(L);
  return 0;
}
