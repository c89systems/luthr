#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef union BlockHeader {
  size_t size;
  long double alignment;
  void *pointer_alignment;
} BlockHeader;

typedef struct Accounting {
  size_t live;
  int reject_growth;
  size_t largest_request;
  unsigned growth_until_failure;
} Accounting;

#define check(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "serial allocator:%d: %s\n", __LINE__, #condition);      \
      abort();                                                                 \
    }                                                                          \
  } while (0)

static void *allocate(void *context, void *memory, size_t oldsize,
                      size_t size) {
  Accounting *account = context;
  BlockHeader *block = memory ? (BlockHeader *)memory - 1 : NULL;
  if (block)
    check(block->size == oldsize);
  else
    oldsize = 0;
  if (!size) {
    check(account->live >= oldsize);
    account->live -= oldsize;
    free(block);
    return NULL;
  }
  if ((account->reject_growth && size > oldsize) ||
      (account->largest_request != 0 && size > account->largest_request))
    return NULL;
  if (size > oldsize && account->growth_until_failure != 0) {
    if (account->growth_until_failure == 1)
      return NULL;
    --account->growth_until_failure;
  }
  BlockHeader *grown = realloc(block, sizeof(*block) + size);
  if (!grown)
    return NULL;
  check(account->live >= oldsize);
  account->live = account->live - oldsize + size;
  grown->size = size;
  return grown + 1;
}

static int newtable(lua_State *L) {
  lua_createtable(L, 256, 2);
  return 1;
}

static int close_value(lua_State *L) {
  int *closed = lua_touserdata(L, lua_upvalueindex(1));
  ++*closed;
  return 0;
}

static int find_named_metatable(lua_State *L) {
  int *lookups = lua_touserdata(L, lua_upvalueindex(1));
  ++*lookups;
  check(lua_checkstack(L, 2048));
  lua_gc(L, LUA_GCCOLLECT);
  lua_pushvalue(L, lua_upvalueindex(2));
  return 1;
}

static void check_named_metatable(void) {
  const char *name = "serial named userdata";
  const char *alias = "serial metatable resolved through __index";
  lua_State *L = luaL_newstate();
  check(L != NULL);

  int closed = 0;
  check(luaL_newmetatable(L, name) == 1);
  lua_pushlightuserdata(L, &closed);
  lua_pushcclosure(L, close_value, 1);
  lua_setfield(L, 1, "__close");

  int lookups = 0;
  lua_newtable(L);
  lua_pushlightuserdata(L, &lookups);
  lua_pushvalue(L, 1);
  lua_pushcclosure(L, find_named_metatable, 2);
  lua_setfield(L, 2, "__index");
  lua_setmetatable(L, LUA_REGISTRYINDEX);

  void *value = lua_newuserdatauv(L, 1, 0);
  luaL_setmetatable(L, alias);
  check(lua_gettop(L) == 2 && lookups == 1);
  check(luaL_testudata(L, 2, name) == value);
  check(luaL_testudata(L, -1, alias) == value && lookups == 2);
  check(lua_type(L, 3) == LUA_TNONE && lua_touserdata(L, 3) == NULL);
  size_t length = 99;
  check(lua_tolstring(L, 3, &length) == NULL && length == 0);

  lua_pushboolean(L, 0);
  lua_setfield(L, LUA_REGISTRYINDEX, alias);
  check(luaL_testudata(L, 2, alias) == NULL && lookups == 2);

  lua_toclose(L, 2);
  luaL_setmetatable(L, name);
  check(lua_gettop(L) == 2);
  lua_pop(L, 1);
  check(closed == 1);
  lua_close(L);
}

static void check_lookup_results(void) {
  lua_State *L = luaL_newstate();
  check(L != NULL);
  luaL_openlibs(L);
  const char program[] =
      "local first, second = {}, {}\n"
      "local current = {first, second, field = first, [first] = second}\n"
      "local owner = {current = current}\n"
      "local function read(key)\n"
      "  local t = owner.current\n"
      "  return t[2], t[key], t.field\n"
      "end\n"
      "local a,b,c,d = read(first)\n"
      "assert(a == second and b == second and c == first and d == nil)\n"
      "assert((read(first)) == second and select('#', read(first)) == 3)\n"
      "current[first], current[2], current.field = first, first, second\n"
      "a,b,c = read(first)\n"
      "assert(a == first and b == first and c == second)\n"
      "local misses = 0\n"
      "owner.current = setmetatable({[2] = second, field = first}, {\n"
      "  __index = function(t, key)\n"
      "    misses = misses + 1\n"
      "    if key == 'fault' then error('lookup fault') end\n"
      "    if key == 'yield' then return coroutine.yield(first) end\n"
      "    return key\n"
      "  end})\n"
      "a,b,c = read('missing')\n"
      "assert(a == second and b == 'missing' and c == first and misses == 1)\n"
      "local ok, err = pcall(read, 'fault')\n"
      "assert(not ok and err:find('lookup fault', 1, true) and misses == 2)\n"
      "local co = coroutine.create(read)\n"
      "ok,a = coroutine.resume(co, 'yield')\n"
      "assert(ok and a == first and misses == 3)\n"
      "ok,a,b,c = coroutine.resume(co, second)\n"
      "assert(ok and a == second and b == second and c == first and misses == 3)\n"
      "local binary = assert(load(string.dump(read), nil, 'b'))\n"
      "assert(debug.setupvalue(binary, 1, owner) == 'owner')\n"
      "owner.current = {first, first, field = second, [second] = first}\n"
      "collectgarbage('collect')\n"
      "ok,a,b,c = pcall(binary, second)\n"
      "assert(ok and a == first and b == first and c == second and misses == 3)";
  int status = luaL_dostring(L, program);
  if (status != LUA_OK)
    fprintf(stderr, "%s\n", lua_tostring(L, -1));
  check(status == LUA_OK);
  lua_close(L);
}

static int return_with_close(lua_State *L) {
  lua_newtable(L);
  lua_newtable(L);
  lua_pushvalue(L, lua_upvalueindex(1));
  lua_pushcclosure(L, close_value, 1);
  lua_setfield(L, -2, "__close");
  lua_setmetatable(L, -2);
  lua_toclose(L, -1);
  lua_pushinteger(L, 42);
  return 1;
}

static void *forward_malloc(void *context, void *memory, size_t oldsize,
                            size_t size) {
  unsigned *allocations = context;
  if (size != 0 && memory == NULL)
    ++*allocations;
  return luaL_alloc(NULL, memory, oldsize, size);
}

static void check_allocator_switch(void) {
  lua_State *L = luaL_newstate();
  check(L != NULL);
  lua_gc(L, LUA_GCGEN);
  lua_newtable(L);
  enum { objects = 8192 };
  int *first = NULL;
  for (int i = 1; i <= objects; ++i) {
    int *value = lua_newuserdatauv(L, 32, 0);
    *value = i;
    if (i == 1)
      first = value;
    lua_rawseti(L, -2, i);
  }
  lua_State *child = lua_newthread(L);
  unsigned allocations = 0;
  lua_setallocf(L, forward_malloc, &allocations);
  lua_gc(L, LUA_GCCOLLECT);
  check(lua_tothread(L, -1) == child);
  lua_pop(L, 1);
  check(lua_rawgeti(L, -1, 1) == LUA_TUSERDATA);
  check(lua_touserdata(L, -1) == first && *first == 1);
  lua_pop(L, 1);
  check(lua_rawgeti(L, -1, objects) == LUA_TUSERDATA);
  check(*(int *)lua_touserdata(L, -1) == objects);
  lua_pop(L, 1);
  unsigned before = allocations;
  lua_newuserdatauv(L, 32, 0);
  check(allocations > before);
  lua_pop(L, 2);
  lua_gc(L, LUA_GCCOLLECT);
  lua_close(L);
}

typedef struct SwitchedAllocator {
  Accounting *account;
  size_t calls;
} SwitchedAllocator;

static void *allocate_after_switch(void *context, void *memory, size_t oldsize,
                                   size_t size) {
  SwitchedAllocator *switched = context;
  ++switched->calls;
  return allocate(switched->account, memory, oldsize, size);
}

static void check_host_pages(void) {
  Accounting account = {.largest_request = 2048};
  lua_State *L = lua_newstate(allocate, &account, 0);
  check(L != NULL);

  /* The host refuses backing pages while accepting the individual objects. */
  lua_gc(L, LUA_GCSTOP);
  for (int i = 0; i < 1024; ++i) {
    int *value = lua_newuserdatauv(L, 40, 0);
    *value = i;
    lua_pop(L, 1);
  }
  size_t allocated = account.live;
  check(allocated > 32 * 1024);
  lua_gc(L, LUA_GCCOLLECT);
  check(account.live < allocated);

  account.largest_request = 0;
  lua_gc(L, LUA_GCSTOP);
  for (int i = 0; i < 1024; ++i) {
    lua_newuserdatauv(L, 40, 0);
    lua_pop(L, 1);
  }
  int *retained = lua_newuserdatauv(L, 40, 0);
  *retained = 42;
  char text[32];
  for (int i = 0; i < 2048; ++i) {
    int size = snprintf(text, sizeof(text), "page string %d", i);
    check(size > 0 && (size_t)size < sizeof(text));
    lua_pushlstring(L, text, (size_t)size);
    lua_pop(L, 1);
  }
  const char *short_string = lua_pushliteral(L, "retained page string");
  enum { length = 96 };
  char *external = allocate(&account, NULL, 0, length + 1);
  check(external != NULL);
  memset(external, 'a', length);
  external[length] = '\0';
  check(lua_pushexternalstring(L, external, length, allocate, &account) ==
        external);
  lua_pop(L, 1);
  SwitchedAllocator switched = {&account, 0};
  lua_setallocf(L, allocate_after_switch, &switched);
  void *context = NULL;
  check(lua_getallocf(L, &context) == allocate_after_switch &&
        context == &switched);
  lua_gc(L, LUA_GCCOLLECT);
  check(lua_touserdata(L, -2) == retained && *retained == 42);
  check(lua_tostring(L, -1) == short_string);
  check(lua_pushliteral(L, "retained page string") == short_string);
  check(lua_rawequal(L, -1, -2));
  check(switched.calls != 0);
  lua_pop(L, 3);
  lua_close(L);
  check(account.live == 0);
}

typedef struct FinalizerTrace {
  int next;
  int closed;
  unsigned warnings;
  unsigned hooks;
} FinalizerTrace;

static void finalizer_warning(void *context, const char *part, int continued) {
  FinalizerTrace *trace = context;
  (void)part;
  if (!continued)
    ++trace->warnings;
}

static void finalizer_hook(lua_State *L, lua_Debug *event) {
  FinalizerTrace *trace;
  (void)event;
  memcpy(&trace, lua_getextraspace(L), sizeof(trace));
  ++trace->hooks;
}

static int finish_userdata(lua_State *L) {
  FinalizerTrace *trace = lua_touserdata(L, lua_upvalueindex(1));
  int id = *(const int *)lua_touserdata(L, 1);
  check(id == trace->next--);
  check(lua_gc(L, LUA_GCCOUNT) == -1);
  if (id == 3 || id == 2) {
    check(lua_checkstack(L, 2048));
    lua_newtable(L);
    lua_newtable(L);
    lua_pushlightuserdata(L, &trace->closed);
    lua_pushcclosure(L, close_value, 1);
    lua_setfield(L, -2, "__close");
    lua_setmetatable(L, -2);
    lua_toclose(L, -1);
    if (id == 2)
      return luaL_error(L, "failed finalizer");
  }
  lua_pushinteger(L, id);
  return 1;
}

static void check_finalizer_recovery(void) {
  for (int generation = 0; generation < 2; ++generation) {
    lua_State *L = luaL_newstate();
    check(L != NULL);
    lua_gc(L, generation ? LUA_GCGEN : LUA_GCINC);
    lua_gc(L, LUA_GCSTOP);
    FinalizerTrace trace = {.next = 4};
    FinalizerTrace *context = &trace;
    memcpy(lua_getextraspace(L), &context, sizeof(context));
    lua_setwarnf(L, finalizer_warning, &trace);
    lua_newtable(L);
    lua_pushlightuserdata(L, &trace);
    lua_pushcclosure(L, finish_userdata, 1);
    lua_setfield(L, -2, "__gc");
    for (int id = 1; id <= 4; ++id) {
      int *data = lua_newuserdatauv(L, sizeof(*data), 0);
      *data = id;
      lua_pushvalue(L, 1);
      lua_setmetatable(L, -2);
      lua_pop(L, 1);
    }

    lua_sethook(L, finalizer_hook, LUA_MASKCALL | LUA_MASKRET, 0);
    lua_gc(L, LUA_GCCOLLECT);
    check(lua_gettop(L) == 1 && lua_istable(L, 1));
    check(trace.next == 0 && trace.closed == 2 && trace.warnings == 1);
    check(trace.hooks == 0);
    lua_pushcfunction(L, newtable);
    check(lua_pcall(L, 0, 1, 0) == LUA_OK && lua_istable(L, -1));
    check(trace.hooks != 0);
    lua_close(L);
  }
}

static void check_reference_lists(void) {
  lua_State *L = luaL_newstate();
  check(L != NULL);
  for (int array = 0; array <= 16; array += 16) {
    lua_createtable(L, array, 4);
    lua_pushinteger(L, 11);
    int first = luaL_ref(L, -2);
    lua_pushinteger(L, 22);
    int second = luaL_ref(L, -2);
    check(first == 2 && second == 3 && lua_gettop(L) == 1);
    luaL_unref(L, -1, first);
    luaL_unref(L, -1, second);
    lua_pushnil(L);
    check(luaL_ref(L, -2) == LUA_REFNIL);

    lua_newtable(L);
    const void *value = lua_topointer(L, -1);
    check(luaL_ref(L, -2) == second);
    lua_pushinteger(L, 33);
    check(luaL_ref(L, -2) == first);
    lua_gc(L, LUA_GCCOLLECT);
    check(lua_rawgeti(L, -1, second) == LUA_TTABLE);
    check(lua_topointer(L, -1) == value);
    lua_pop(L, 1);
    check(lua_rawgeti(L, -1, first) == LUA_TNUMBER);
    check(lua_tointeger(L, -1) == 33);
    lua_pop(L, 2);
  }
  lua_close(L);
}

typedef struct CountTrace {
  unsigned events;
  unsigned lines;
  unsigned yields;
  int changed_value;
  lua_Integer result;
} CountTrace;

static void count_integer_loop(lua_State *L, lua_Debug *event) {
  if (event->event != LUA_HOOKCOUNT)
    return;
  CountTrace *trace;
  memcpy(&trace, lua_getextraspace(L), sizeof(trace));
  check(lua_getinfo(L, "l", event));
  ++trace->events;
  trace->lines = trace->lines * 33u + (unsigned)event->currentline;
  if (!trace->changed_value && event->currentline == 3) {
    const char *name = lua_getlocal(L, event, 1);
    check(name != NULL && strcmp(name, "value") == 0);
    lua_pop(L, 1);
    lua_pushinteger(L, -123);
    check(lua_setlocal(L, event, 1) != NULL);
    trace->changed_value = 1;
  }
  if (trace->events % 4 == 0)
    lua_yield(L, 0);
}

static CountTrace run_integer_loop(lua_State *L, const char *program,
                                   lua_Integer initial, int mask, int budget) {
  CountTrace trace = {0};
  CountTrace *context = &trace;
  lua_State *co = lua_newthread(L);
  memcpy(lua_getextraspace(co), &context, sizeof(context));
  check(luaL_loadstring(co, program) == LUA_OK);
  lua_pushinteger(co, initial);
  lua_sethook(co, count_integer_loop, mask, budget);
  int results;
  int status = lua_resume(co, L, 1, &results);
  while (status == LUA_YIELD) {
    check(results == 0 && trace.yields < 4096);
    ++trace.yields;
    status = lua_resume(co, L, 0, &results);
  }
  check(status == LUA_OK && results == 1 && lua_isinteger(co, -1));
  trace.result = lua_tointeger(co, -1);
  lua_sethook(co, NULL, 0, 0);
  lua_pop(L, 1);
  return trace;
}

static void check_integer_hooks(lua_State *L) {
  static const char wrapped[] = "local value = ...\n"
                                "for i = -600, 600, 3 do\n"
                                "  value = (value * 13 + i) % -97\n"
                                "end\n"
                                "return value";
  static const char affine[] = "local value = ...\n"
                               "for i = 1800, -1800, -2 do\n"
                               "  value = (value * 29 - i + 73) % 4099\n"
                               "end\n"
                               "return value";
  static const struct {
    const char *program;
    lua_Integer initial;
    int budget;
    lua_Integer low;
    lua_Integer high;
  } cases[] = {{wrapped, LUA_MININTEGER, 1, -96, 0},
               {wrapped, LUA_MININTEGER, 17, -96, 0},
               {wrapped, LUA_MININTEGER, 257, -96, 0},
               {affine, 31, 1, 0, 4098},
               {affine, 31, 509, 0, 4098},
               {affine, 31, 1021, 0, 4098}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
    CountTrace counted = run_integer_loop(L, cases[i].program, cases[i].initial,
                                          LUA_MASKCOUNT, cases[i].budget);
    CountTrace traced =
        run_integer_loop(L, cases[i].program, cases[i].initial,
                         LUA_MASKCOUNT | LUA_MASKLINE, cases[i].budget);
    check(counted.changed_value && traced.changed_value);
    check(counted.events == traced.events && counted.lines == traced.lines);
    check(counted.yields != 0 && counted.yields == traced.yields);
    check(counted.result == traced.result);
    check(counted.result >= cases[i].low && counted.result <= cases[i].high);
  }
}

static void check_affine_loops(void) {
  const char program[] =
      "local function fold(value, first, last, step)\n"
      "  for i = first, last, step do\n"
      "    value = (value * 37 + i * 11 - 7) % 4099\n"
      "  end\n"
      "  return value\n"
      "end\n"
      "local function reference(value, first, last, step, mod)\n"
      "  for i = first, last, step do\n"
      "    value = (value * 37 + i * 11 - 7) % mod\n"
      "  end\n"
      "  return value\n"
      "end\n"
      "for _, value in ipairs({-1234, 0, 7324, math.mininteger, "
      "math.maxinteger}) do\n"
      "  assert(fold(value, -1531, 1400, 5) == reference(value, -1531, 1400, "
      "5, 4099))\n"
      "  assert(fold(value, 731, -432, -3) == reference(value, 731, -432, -3, "
      "4099))\n"
      "end\n"
      "local edge = math.maxinteger\n"
      "assert(fold(31, edge - 499, edge, 1) == reference(31, edge - 499, edge, "
      "1, 4099))\n"
      "local current\n"
      "local function field(value, first, last, step)\n"
      "  local scale, term\n"
      "  for i = first, last, step do\n"
      "    scale = current.scale\n"
      "    term = current.inner.shift + i\n"
      "    value = value * scale + term\n"
      "  end\n"
      "  return value, scale, term\n"
      "end\n"
      "for _, stride in ipairs({1, -3}) do\n"
      "  local first = stride == 1 and edge - 300 or math.mininteger + 900\n"
      "  local last = first + stride * 300\n"
      "  for _, factor in ipairs({-2, 0, 1, 3, 0.5}) do\n"
      "    for _, shift in ipairs({math.mininteger, 19}) do\n"
      "      current = {scale = factor, inner = {shift = shift}}\n"
      "      collectgarbage('collect')\n"
      "      local expected = edge\n"
      "      for i = first, last, stride do\n"
      "        expected = expected * factor + (shift + i)\n"
      "      end\n"
      "      local result, scale, term = field(edge, first, last, stride)\n"
      "      assert(result == expected and math.type(result) == math.type(expected))\n"
      "      assert(scale == factor and term == shift + last)\n"
      "    end\n"
      "  end\n"
      "end\n"
      "local misses = 0\n"
      "current = {scale = 1, inner = setmetatable({}, {__index = function()\n"
      "  misses = misses + 1\n"
      "  return misses\n"
      "end})}\n"
      "local result, scale, term = field(0, 1, 200, 1)\n"
      "assert(result == 40200 and scale == 1 and term == 400 and misses == 200)\n"
      "current = {scale = 1, inner = {shift = 0}}\n"
      "local hooks = 0\n"
      "debug.sethook(function()\n"
      "  hooks = hooks + 1\n"
      "  current.inner.shift = hooks\n"
      "end, '', 1)\n"
      "result, scale, term = field(0, 1, 200, 1)\n"
      "debug.sethook()\n"
      "assert(hooks > 200 and result > 20100 and scale == 1 and term > 200)";
  Accounting account = {0};
  lua_State *L = lua_newstate(allocate, &account, 0);
  check(L != NULL);
  luaL_openlibs(L);
  for (int generation = 0; generation < 2; ++generation) {
    lua_gc(L, generation ? LUA_GCGEN : LUA_GCINC);
    int status = luaL_dostring(L, program);
    if (status != LUA_OK)
      fprintf(stderr, "%s\n", lua_tostring(L, -1));
    check(status == LUA_OK);
  }
  lua_close(L);
  check(account.live == 0);
}

static void check_integer_leaves(lua_State *L) {
  check(luaL_loadstring(L, "return function(a) return a+1 end, "
                           "function(a,b) return a%b end, "
                           "function(a) return (a*3)~5 end") == LUA_OK);
  lua_call(L, 0, 3);

  lua_pushvalue(L, 1);
  lua_pushinteger(L, LUA_MAXINTEGER);
  lua_call(L, 1, 2);
  check(lua_isinteger(L, -2) && lua_tointeger(L, -2) == LUA_MININTEGER);
  check(lua_isnil(L, -1));
  lua_pop(L, 2);

  lua_pushvalue(L, 1);
  lua_pushnumber(L, 2.5);
  lua_call(L, 1, 1);
  check(lua_type(L, -1) == LUA_TNUMBER && lua_tonumber(L, -1) == 3.5);
  lua_pop(L, 1);

  lua_pushvalue(L, 2);
  lua_pushinteger(L, -7);
  lua_pushinteger(L, 5);
  check(lua_pcall(L, 2, LUA_MULTRET, 0) == LUA_OK);
  check(lua_gettop(L) == 4 && lua_tointeger(L, -1) == 3);
  lua_pop(L, 1);

  lua_pushvalue(L, 2);
  lua_pushinteger(L, LUA_MININTEGER);
  lua_pushinteger(L, 0);
  check(lua_pcall(L, 2, 1, 0) == LUA_ERRRUN);
  check(lua_type(L, -1) == LUA_TSTRING &&
        strstr(lua_tostring(L, -1), "n%0") != NULL);
  lua_pop(L, 1);

  lua_State *co = lua_newthread(L);
  lua_pushvalue(L, 3);
  lua_xmove(L, co, 1);
  lua_pushinteger(co, 7);
  int results;
  check(lua_resume(co, L, 1, &results) == LUA_OK && results == 1);
  check(lua_isinteger(co, -1) && lua_tointeger(co, -1) == (21 ^ 5));
  lua_settop(L, 0);
}

static void check_date_retry(void) {
  for (unsigned seed = 0; seed < 8; ++seed) {
    Accounting account = {0};
    lua_State *L = lua_newstate(allocate, &account, seed);
    check(L != NULL);
    luaL_requiref(L, "os", luaopen_os, 1);
    lua_pop(L, 1);
    check(luaL_loadstring(L, "return os.date('!*t', ...)") == LUA_OK);
    lua_pushvalue(L, -1);
    lua_pushinteger(L, 0);
    account.growth_until_failure = 4;
    check(lua_pcall(L, 1, 1, 0) == LUA_ERRMEM);
    account.growth_until_failure = 0;
    lua_pop(L, 1);
    lua_gc(L, LUA_GCCOLLECT);
    for (int hour = 0; hour < 6; ++hour) {
      lua_pushvalue(L, -1);
      lua_pushinteger(L, hour * 3600);
      check(lua_pcall(L, 1, 1, 0) == LUA_OK);
      check(lua_getfield(L, -1, "year") == LUA_TNUMBER);
      check(lua_tointeger(L, -1) == 1970);
      lua_pop(L, 1);
      check(lua_getfield(L, -1, "hour") == LUA_TNUMBER);
      check(lua_tointeger(L, -1) == hour);
      lua_pop(L, 2);
      if (hour == 2)
        lua_gc(L, LUA_GCCOLLECT);
    }
    lua_close(L);
    check(account.live == 0);
  }
}

static void check_load_retry(void) {
  const char prefix[] = "local a,b,c = 'first','second','third'; return #'";
  const size_t payload = 4096;
  const size_t length = sizeof(prefix) + payload;
  char *source = malloc(length);
  check(source != NULL);
  memcpy(source, prefix, sizeof(prefix) - 1);
  memset(source + sizeof(prefix) - 1, 'x', payload);
  source[length - 1] = '\'';
  for (int generation = 0; generation < 2; ++generation) {
    unsigned failures = 0;
    for (unsigned budget = 1; budget <= 8; ++budget) {
      Accounting account = {0};
      lua_State *L = lua_newstate(allocate, &account, 0);
      check(L != NULL);
      lua_gc(L, generation ? LUA_GCGEN : LUA_GCINC);
      account.growth_until_failure = budget;
      int status = luaL_loadbufferx(L, source, length, "=load retry", "t");
      account.growth_until_failure = 0;
      check(status == LUA_OK || status == LUA_ERRMEM);
      failures += status == LUA_ERRMEM;
      lua_pop(L, 1);
      lua_gc(L, LUA_GCCOLLECT);
      check(luaL_loadbufferx(L, source, length, "=load retry", "t") == LUA_OK);
      check(lua_pcall(L, 0, 1, 0) == LUA_OK);
      check((size_t)lua_tointeger(L, -1) == payload);
      lua_close(L);
      check(account.live == 0);
    }
    check(failures > 0);
  }
  free(source);
}

static void check_record_fill_retry(void) {
  enum { count = 64 };
  for (int generation = 0; generation < 2; ++generation) {
    Accounting account = {0};
    lua_State *L = lua_newstate(allocate, &account, 0);
    check(L != NULL);
    lua_gc(L, generation ? LUA_GCGEN : LUA_GCINC);
    check(luaL_loadstring(L, "local rows,n=...; for i=1,n do "
                             "rows[i]={value=i, scaled=i*2} end") == LUA_OK);
    lua_createtable(L, count, 0);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_pushinteger(L, count);
    account.growth_until_failure = 6;
    check(lua_pcall(L, 2, 0, 0) == LUA_ERRMEM);
    account.growth_until_failure = 0;
    lua_pop(L, 1);
    unsigned length = (unsigned)lua_rawlen(L, 2);
    check(length > 0 && length < count);
    for (unsigned i = 1; i <= length; ++i) {
      check(lua_rawgeti(L, 2, i) == LUA_TTABLE);
      check(lua_getfield(L, -1, "scaled") == LUA_TNUMBER);
      check(lua_tointeger(L, -1) == 2 * i);
      lua_pop(L, 2);
    }
    check(lua_rawgeti(L, 2, length + 1) == LUA_TNIL);
    lua_pop(L, 1);
    lua_gc(L, LUA_GCCOLLECT);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_pushinteger(L, count);
    check(lua_pcall(L, 2, 0, 0) == LUA_OK);
    check(lua_rawlen(L, 2) == count);
    lua_close(L);
    check(account.live == 0);
  }
}

int main(void) {
  check_named_metatable();
  check_lookup_results();
  check_allocator_switch();
  check_host_pages();
  check_finalizer_recovery();
  check_reference_lists();
  check_date_retry();
  check_load_retry();
  check_affine_loops();
  check_record_fill_retry();
  Accounting account = {0};
  lua_State *L = lua_newstate(allocate, &account, 0);
  check(L != NULL);
  int closed = 0;
  lua_pushlightuserdata(L, &closed);
  lua_pushcclosure(L, return_with_close, 1);
  lua_call(L, 0, 1);
  check(closed == 1 && lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
  check(luaL_loadstring(L, "local function sum(n) if n==0 then return 0 end "
                           "return n+sum(n-1) end "
                           "return sum(96)") == LUA_OK);
  int body = luaL_ref(L, LUA_REGISTRYINDEX);
  for (int generation = 0; generation < 2; ++generation) {
    lua_gc(L, generation ? LUA_GCGEN : LUA_GCINC);
    check_integer_leaves(L);
    check_integer_hooks(L);
    lua_newtable(L);
    lua_pushliteral(L, "zero");
    lua_rawseti(L, -2, 0);
    lua_pushliteral(L, "one");
    lua_rawseti(L, -2, 1);
    check(lua_rawlen(L, -1) == 1);
    check(lua_rawgeti(L, -1, 0) == LUA_TSTRING);
    check(lua_rawlen(L, -1) == 4);
    lua_pop(L, 2);

    lua_createtable(L, 1, 8);
    /* Fill colliding entries, then force the inline hash to grow. */
    for (int key = 1; key <= 9; ++key) {
      lua_pushinteger(L, key);
      lua_rawseti(L, -2, -7 * key);
    }
    for (int key = 1; key <= 9; ++key) {
      check(lua_rawgeti(L, -1, -7 * key) == LUA_TNUMBER);
      check(lua_tointeger(L, -1) == key);
      lua_pop(L, 1);
    }
    lua_pop(L, 1);
    for (int i = 0; i < 32; ++i) {
      lua_State *co = lua_newthread(L);
      check(lua_checkstack(co, 2048));
      check(lua_rawgeti(co, LUA_REGISTRYINDEX, body) == LUA_TFUNCTION);
      int results;
      check(lua_resume(co, L, 0, &results) == LUA_OK && results == 1);
      check(lua_tointeger(co, -1) == 4656);
      check(lua_closethread(co, L) == LUA_OK);
      lua_pop(L, 1);

      lua_createtable(L, 1, 1);
      lua_pushinteger(L, i);
      lua_rawseti(L, -2, 1);
      for (int key = 2; key <= 128; ++key) {
        lua_pushinteger(L, key);
        lua_rawseti(L, -2, key);
        lua_pushfstring(L, "key%d", key);
        lua_pushinteger(L, -key);
        lua_rawset(L, -3);
      }
      check(lua_rawlen(L, -1) == 128);
      check(lua_rawgeti(L, -1, 1) == LUA_TNUMBER);
      check(lua_tointeger(L, -1) == i);
      lua_pop(L, 1);
      lua_pushliteral(L, "key128");
      check(lua_rawget(L, -2) == LUA_TNUMBER);
      check(lua_tointeger(L, -1) == -128);
      lua_pop(L, 2);
      lua_gc(L, LUA_GCCOLLECT);
    }
  }

  lua_pushcfunction(L, newtable);
  account.reject_growth = 1;
  check(lua_pcall(L, 0, 1, 0) == LUA_ERRMEM);
  account.reject_growth = 0;
  lua_pop(L, 1);
  lua_pushcfunction(L, newtable);
  check(lua_pcall(L, 0, 1, 0) == LUA_OK && lua_istable(L, -1));
  lua_close(L);
  check(account.live == 0);
  return 0;
}
