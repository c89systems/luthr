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

static void *read_pair(void *data) {
  lua_State *L = data;
  size_t len;
  const char *text = lua_tolstring(L, -1, &len);
  if (!text || len != 3 || memcmp(text, "a\0b", 3) || lua_tointeger(L, -2) != 4)
    return data;
  return append_result_probe(L);
}

/* Check negative indices before any operation that could reacquire the
 * stack. Both direct hosts and registered providers use this sequence. */
static void check_returns(lua_State *L, void *data) {
  int function = lua_gettop(L);
  int *failed = data;
  for (int i = 1; i <= 16; ++i) {
    size_t length;
    lua_pushvalue(L, function);
    lua_pushinteger(L, i);
    if (i % 2 == 0) {
      if (lua_pcall(L, 1, 2, 0) != LUA_OK)
        return;
    } else
      lua_call(L, 1, 2);
    if (!lua_isinteger(L, -2) || lua_tointeger(L, -2) != i)
      return;
    const char *text = lua_tolstring(L, -1, &length);
    if (!text || length != 3 || memcmp(text, "a\0b", 3))
      return;
    if (i == 4) {
      pthread_t writer;
      void *failure;
      if (pthread_create(&writer, NULL, read_pair, L) ||
          pthread_join(writer, &failure) || failure)
        return;
    } else {
      if (i == 8)
        lua_gc(L, LUA_GCCOLLECT);
      lua_pushinteger(L, 42);
    }
    if (lua_tointeger(L, -1) != 42 || lua_type(L, -2) != LUA_TSTRING)
      return;
    lua_pop(L, 3);
    lua_pushvalue(L, function);
    lua_pushinteger(L, -i);
    if (lua_pcall(L, 1, 1, 0) || lua_tointeger(L, -1) != -i ||
        lua_type(L, -2) != LUA_TFUNCTION)
      return;
    lua_copy(L, -2, -1);
    if (lua_type(L, -1) != LUA_TFUNCTION)
      return;
    lua_pop(L, 1);
  }
  lua_pushvalue(L, function);
  lua_pushinteger(L, 0);
  if (lua_pcall(L, 1, 2, 0) != LUA_ERRRUN || lua_type(L, -1) != LUA_TSTRING ||
      lua_type(L, -2) != LUA_TFUNCTION)
    return;
  lua_pop(L, 1);
  *failed = 0;
}

static unsigned read_events;

static void count_reads(lua_State *L, lua_Debug *ar) {
  if (ar->event == LUA_HOOKCOUNT) {
    if (!lua_getinfo(L, "l", ar))
      luaL_error(L, "missing callback line");
    read_events = read_events * 131u + (unsigned)ar->currentline + 1u;
  }
}

static void check_reads(lua_State *L, void *data) {
  int function = lua_gettop(L);
  int expected = *(int *)data;
  int requests[] = {LUA_MULTRET, 0, 1, 3};
  for (int interval = 0; interval <= 7; ++interval) {
    unsigned ordinary = 0;
    for (int full = 1; full >= 0; --full) {
      read_events = 0;
      if (interval)
        lua_sethook(L, count_reads, LUA_MASKCOUNT | (full ? LUA_MASKRET : 0),
                    interval);
      for (int i = 0; i < 12; ++i) {
        int wanted = requests[i % 4];
        int n = wanted == LUA_MULTRET ? 2 : wanted;
        lua_pushvalue(L, function);
        lua_pushliteral(L, "key");
        if (i % 3 == 0) {
          if (lua_pcall(L, 1, wanted, 0) != LUA_OK)
            lua_error(L);
        } else
          lua_call(L, 1, wanted);
        if (lua_gettop(L) != function + n ||
            (n && lua_tointeger(L, function + 1) != expected) ||
            (n >= 2 && (lua_type(L, function + 2) != LUA_TSTRING ||
                        strcmp(lua_tostring(L, function + 2), "key"))) ||
            (n == 3 && !lua_isnil(L, -1)))
          luaL_error(L, "invalid registered read results");
        lua_settop(L, function);
      }
      lua_sethook(L, NULL, 0, 0);
      if (full)
        ordinary = read_events;
      else if (ordinary != read_events || (interval && !read_events))
        luaL_error(L, "registered read count events changed");
    }
  }
}

static int callback_reads(lua_State *L, luthr_lua_scheduler *scheduler) {
  luthr_lua_callback *callback;
  char error[128];
  if (luaL_dostring(L, "local t = {key=41}\n"
                       "return t, function(k)\n return t[k], k\n end") ||
      luthr_lua_callback_new(scheduler, L, 1, NULL, &callback) !=
          LUTHR_LUA_RUNTIME_OK)
    return 16;
  lua_pop(L, 1);
  /* Change a live slot, then make the same lookup require __index. */
  for (int expected = 41; expected <= 43; ++expected) {
    if (expected == 42) {
      lua_pushinteger(L, expected);
      lua_setfield(L, -2, "key");
    } else if (expected == 43) {
      lua_pushnil(L);
      lua_setfield(L, -2, "key");
      lua_newtable(L);
      lua_newtable(L);
      lua_pushinteger(L, expected);
      lua_setfield(L, -2, "key");
      lua_setfield(L, -2, "__index");
      lua_setmetatable(L, -2);
      lua_gc(L, LUA_GCCOLLECT);
    }
    if (luthr_lua_callback_call(callback, check_reads, &expected, NULL, error,
                                sizeof(error)) != LUTHR_LUA_RUNTIME_OK) {
      fprintf(stderr, "registered read %d failed: %s\n", expected, error);
      return 17;
    }
  }
  lua_pop(L, 1);
  return luthr_lua_callback_revoke(callback) != LUTHR_LUA_RUNTIME_OK ||
         luthr_lua_callback_free(callback) != LUTHR_LUA_RUNTIME_OK;
}

static int callback_returns(lua_State *L, luthr_lua_scheduler *scheduler) {
  luthr_lua_callback *callback;
  char error[128];
  int failed = 1;
  if (luaL_loadstring(L, "local n=...; if n==0 then return n() end; "
                         "return n, 'a\\0b'"))
    return 13;
  check_returns(L, &failed);
  if (failed || luthr_lua_callback_new(scheduler, L, 1, NULL, &callback) !=
                    LUTHR_LUA_RUNTIME_OK)
    return 14;
  lua_pop(L, 1);
  failed = 1;
  if (luthr_lua_callback_call(callback, check_returns, &failed, NULL, error,
                              sizeof(error)) != LUTHR_LUA_RUNTIME_OK ||
      failed || luthr_lua_callback_revoke(callback) != LUTHR_LUA_RUNTIME_OK ||
      luthr_lua_callback_free(callback) != LUTHR_LUA_RUNTIME_OK)
    return 15;
  return callback_reads(L, scheduler);
}

/* Exercise unhinted tables on both a borrowed host stack and a registered
 * provider. Keep the userdata reachable only through its integer key. */
static void build_tables(lua_State *L, void *data) {
  const lua_Integer keys[] = {0, 1, -3, 2, LUA_MAXINTEGER, 6, LUA_MININTEGER};
  int function = lua_gettop(L);
  int *failed = data;
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
    lua_Integer key = keys[i];
    int field_first = key == -3;
    lua_pushvalue(L, function);
    lua_newtable(L);
    lua_pushnil(L);
    lua_rawseti(L, -2, 1);
    if (lua_rawgeti(L, -1, key) != LUA_TNIL)
      return;
    lua_pop(L, 1);
    if (field_first) {
      lua_pushinteger(L, 17);
      lua_setfield(L, -2, "field");
    }
    unsigned char *p = lua_newuserdatauv(L, 1, 0);
    *p = (unsigned char)i;
    lua_rawseti(L, -2, key);
    if (lua_rawgeti(L, -1, key) != LUA_TUSERDATA ||
        lua_touserdata(L, -1) != p || lua_type(L, -1) != LUA_TUSERDATA)
      return;
    lua_copy(L, -2, -1);
    if (lua_touserdata(L, -1) != NULL || !lua_rawequal(L, -1, -2))
      return;
    lua_pop(L, 1);
    /* A second integer may collide in the first hash or grow the table. */
    lua_pushinteger(L, 19);
    lua_rawseti(L, -2, 8);
    /* A second read replaces the top observation. The previous userdata
     * must still be readable at its shifted stack index. */
    if (lua_rawgeti(L, -1, key) != LUA_TUSERDATA ||
        lua_touserdata(L, -1) != p || lua_rawgeti(L, -2, 8) != LUA_TNUMBER ||
        lua_tointeger(L, -1) != 19 || lua_touserdata(L, -1) != NULL ||
        lua_touserdata(L, -2) != p)
      return;
    lua_pop(L, 1);
    if (lua_touserdata(L, -1) != p)
      return;
    lua_pop(L, 1);
    if (!field_first) {
      lua_pushinteger(L, 17);
      lua_setfield(L, -2, "field");
    }
    lua_pushinteger(L, key);
    lua_call(L, 2, 2);
    if (lua_tointeger(L, -1) != 17)
      return;
    lua_pop(L, 1);
    for (int j = 1; j <= 64; ++j) {
      if (j == key)
        continue;
      lua_pushinteger(L, j);
      lua_rawseti(L, -2, j);
    }
    lua_gc(L, LUA_GCCOLLECT);
    if (lua_rawlen(L, -1) != 64 || lua_rawgeti(L, -1, key) != LUA_TUSERDATA ||
        lua_touserdata(L, -1) != p || *p != i)
      return;
    lua_pop(L, 1);
    lua_pushnil(L);
    lua_rawseti(L, -2, key);
    if (lua_rawgeti(L, -1, key) != LUA_TNIL)
      return;
    lua_pop(L, 2);
  }
  *failed = 0;
}

static int callback_tables(lua_State *L, luthr_lua_scheduler *scheduler) {
  luthr_lua_callback *callback;
  lua_State *host = lua_newthread(L);
  char error[128];
  int failed = 1;
  if (luaL_loadstring(host, "local t,k=...; if t[k] then return t,t.field end"))
    return 16;
  build_tables(host, &failed);
  if (failed || luthr_lua_callback_new(scheduler, host, 1, NULL, &callback) !=
                    LUTHR_LUA_RUNTIME_OK)
    return 17;
  lua_pop(L, 1);
  failed = 1;
  if (luthr_lua_callback_call(callback, build_tables, &failed, NULL, error,
                              sizeof(error)) != LUTHR_LUA_RUNTIME_OK ||
      failed || luthr_lua_callback_revoke(callback) != LUTHR_LUA_RUNTIME_OK ||
      luthr_lua_callback_free(callback) != LUTHR_LUA_RUNTIME_OK)
    return 18;
  return 0;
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

/* Change the bytes at one name address, including names with the same
 * prefix. Check the metatable actually installed on each fresh table. */
static void build_rows(lua_State *L, void *data) {
  int round = *(int *)data;
  int count = round % 2 == 0 ? 80 : 7;
  char name[] = "row.0";
  lua_createtable(L, 0, 0);
  for (int i = 1; i <= count; i++) {
    int id = i % 4;
    size_t size = round % 4 == 3 ? 1024 : 16;
    name[4] = (char)('0' + id);
    lua_createtable(L, 1, round % 3);
    unsigned char *p = lua_newuserdatauv(L, size, 1);
    p[0] = (unsigned char)round;
    p[size - 1] = (unsigned char)i;
    if (lua_getiuservalue(L, -1, 1) != LUA_TNIL)
      luaL_error(L, "stale user value");
    lua_pop(L, 1);
    lua_pushinteger(L, i);
    lua_setiuservalue(L, -2, 1);
    lua_rawseti(L, -2, 1);
    luaL_setmetatable(L, name);
    lua_getfield(L, -1, "id");
    if (lua_tointeger(L, -1) != 4 * (round / 8) + id + 1)
      luaL_error(L, "stale registry binding");
    lua_pop(L, 1);
    lua_rawseti(L, -2, i);
  }
  lua_pushinteger(L, round);
  lua_call(L, 2, 0);
}

static int callback_pages(lua_State *L, luthr_lua_scheduler *scheduler) {
  luthr_lua_callback *callback;
  char error[128];
  if (luaL_loadstring(L, "local rows,n=...; if n==6 then saved=rows end") ||
      luthr_lua_callback_new(scheduler, L, 1, NULL, &callback) !=
          LUTHR_LUA_RUNTIME_OK)
    return 8;
  lua_pop(L, 1);
  for (int round = 0; round < 24; round++) {
    if (round % 8 == 0) {
      char name[] = "row.0";
      for (int id = 0; id < 4; id++) {
        name[4] = (char)('0' + id);
        lua_newtable(L);
        lua_pushinteger(L, 4 * (round / 8) + id + 1);
        lua_setfield(L, -2, "id");
        lua_pushvalue(L, -1);
        lua_setfield(L, -2, "__index");
        lua_setfield(L, LUA_REGISTRYINDEX, name);
      }
      lua_gc(L, LUA_GCCOLLECT);
    }
    if (luthr_lua_callback_call(callback, build_rows, &round, NULL, error,
                                sizeof(error)) != LUTHR_LUA_RUNTIME_OK) {
      fprintf(stderr, "callback round %d failed: %s\n", round, error);
      return 9;
    }
  }
  if (luthr_lua_callback_revoke(callback) != LUTHR_LUA_RUNTIME_OK ||
      luthr_lua_callback_free(callback) != LUTHR_LUA_RUNTIME_OK)
    return 10;
  lua_gc(L, LUA_GCCOLLECT);
  lua_getglobal(L, "saved");
  for (int i = 1; i <= 80; i++) {
    lua_rawgeti(L, -1, i);
    lua_getfield(L, -1, "id");
    if (lua_tointeger(L, -1) != i % 4 + 1)
      return 11;
    lua_pop(L, 1);
    lua_rawgeti(L, -1, 1);
    unsigned char *p = lua_touserdata(L, -1);
    if (!p || lua_rawlen(L, -1) != 16 || p[0] != 6 || p[15] != i ||
        lua_getiuservalue(L, -1, 1) != LUA_TNUMBER || lua_tointeger(L, -1) != i)
      return 12;
    lua_pop(L, 3);
  }
  lua_pop(L, 1);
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
  if (argc >= 2) {
    binding = exercise_stack;
    lua_pushcfunction(L, exercise_result);
    lua_setglobal(L, "exercise_result");
    if (strcmp(argv[1], "generational") == 0)
      lua_gc(L, LUA_GCGEN);
    else if (strcmp(argv[1], "incremental") == 0)
      lua_gc(L, LUA_GCINC);
    else {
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
  if (argc == 3) {
    int status = 7;
    if (strcmp(argv[2], "pages") == 0)
      status = callback_pages(L, scheduler);
    else if (strcmp(argv[2], "returns") == 0)
      status = callback_returns(L, scheduler);
    else if (strcmp(argv[2], "tables") == 0)
      status = callback_tables(L, scheduler);
    if (status || luthr_lua_scheduler_free(scheduler) != LUTHR_LUA_RUNTIME_OK)
      return status ? status : 6;
    lua_close(L);
    return 0;
  }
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
