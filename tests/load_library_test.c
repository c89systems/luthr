#include "private/moving_allocator.h"

#include <fenv.h>
#include <lapi.h>
#include <lauxlib.h>
#include <lstate.h>
#include <lualib.h>
#include <luthr/lua_runtime.h>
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
struct input {
  char *bytes;
  size_t size;
  unsigned released;
};
struct fixture {
  lua_State *state;
  luthr_lua_runtime *runtime;
  const char *mode;
  struct moving_allocator alloc;
  size_t external, external_peak;
  unsigned calls, admissions, produced, released, finalized;
  int armed;
  struct input inputs[3];
  pthread_t carrier;
};
static struct fixture *active;
static int capture(void *state) {
  active->state = state;
  return 0;
}
static void execute(lua_State *state, const char *source) {
  int code = luaL_loadstring(state, source);
  if (code == LUA_OK)
    code = lua_pcall(state, 0, 0, 0);
  if (code != LUA_OK)
    fprintf(stderr, "load library: %s\n", lua_tostring(state, -1));
  require(code == LUA_OK);
}
static int finalize(lua_State *state) {
  (void)state;
  active->finalized++;
  return 0;
}
static void *release_input(void *context, void *bytes, size_t old_size,
                           size_t size) {
  struct input *input = context;
  require(bytes == input->bytes && old_size == input->size && size == 0);
  input->released++;
  free(bytes);
  return NULL;
}
static void input(lua_State *state, unsigned id, size_t len, int fill,
                  const char *prefix, const char *suffix) {
  struct input *input = &active->inputs[id];
  input->size = len + 1;
  input->bytes = malloc(len + 1);
  require(input->bytes != NULL);
  memset(input->bytes, fill, len);
  memcpy(input->bytes, prefix, strlen(prefix));
  memcpy(input->bytes + len - strlen(suffix), suffix, strlen(suffix));
  input->bytes[len] = 0;
  (void)lua_pushexternalstring(state, input->bytes, len, release_input, input);
}
static int fragment(lua_State *state) {
  if (active->calls++ == 0) {
    input(state, 0, 8194, ' ', "--", "\nreturn marker");
    return 1;
  }
  return 0;
}
static void snapshot_poll(lua_State *state, void *context) {
  struct fixture *test = context;
  if (test->armed) {
    LuaWorldScope scope = luaW_detach(state);
    lua_Debug frame;
    int arg;
    test->armed = 0;
    require(lua_getstack(state, 0, &frame));
    for (arg = 1; arg <= 4; ++arg) {
      lua_pushnil(state);
      require(lua_setlocal(state, &frame, arg) != NULL);
    }
    (void)lua_gc(state, LUA_GCCOLLECT);
    (void)lua_gc(state, LUA_GCCOLLECT);
    for (arg = 0; arg < 3; ++arg)
      require(test->inputs[arg].released == 0);
    require(test->finalized == 0);
    luaW_attach(state, scope);
  }
}
static void snapshot(struct fixture *test, int reader, int binary) {
  lua_State *state = test->state;
  lua_getglobal(state, "load");
  if (reader) {
    (void)lua_newuserdatauv(state, 1, 0);
    lua_newtable(state);
    lua_pushcfunction(state, finalize);
    lua_setfield(state, -2, "__gc");
    lua_setmetatable(state, -2);
    lua_pushcclosure(state, fragment, 1);
  } else if (binary) {
    size_t len;
    const char *bytes;
    struct input *input = &test->inputs[0];
    require(luaL_loadstring(
                state,
                "return string.dump(assert(load('return function() return "
                "marker,\"'..string.rep('R',8194)..'\" end'))())") == LUA_OK);
    require(lua_pcall(state, 0, 1, 0) == LUA_OK);
    bytes = lua_tolstring(state, -1, &len);
    require(bytes != NULL && len > 8194);
    input->size = len + 1;
    input->bytes = malloc(len + 1);
    require(input->bytes != NULL);
    memcpy(input->bytes, bytes, len);
    input->bytes[len] = 0;
    lua_pop(state, 1);
    (void)lua_pushexternalstring(state, input->bytes, len, release_input,
                                 input);
  } else
    input(state, 0, 8194, ' ', "--", "\nreturn marker");
  input(state, 1, 2050, 'N', "=original-source", "");
  input(state, 2, 2050, ' ', binary ? "b" : "t", "");
  lua_newtable(state);
  lua_pushinteger(state, 42);
  lua_setfield(state, -2, "marker");
  lua_newtable(state);
  lua_pushcfunction(state, finalize);
  lua_setfield(state, -2, "__gc");
  lua_setmetatable(state, -2);
  test->armed = 1;
  state->state_poll = snapshot_poll;
  state->state_poll_context = test;
  require(lua_pcall(state, 4, 1, 0) == LUA_OK && !test->armed &&
          lua_isfunction(state, 1));
  state->state_poll = NULL;
  require(lua_pcall(state, 0, 1, 0) == LUA_OK && lua_tointeger(state, 1) == 42);
  lua_settop(state, 0);
  (void)lua_gc(state, LUA_GCCOLLECT);
  (void)lua_gc(state, LUA_GCCOLLECT);
  for (unsigned i = 0; i < 3; ++i)
    require(test->inputs[i].released == 1);
  require(test->finalized == (reader ? 2u : 1u));
  if (reader)
    require(test->calls == 2);
}
static void *release_fragment(void *context, void *bytes, size_t old_size,
                              size_t size) {
  struct fixture *test = context;
  require(old_size == 2049 && size == 0);
  test->released++;
  test->external -= old_size;
  free(bytes);
  return NULL;
}
static int stream_reader(lua_State *state) {
  struct fixture *test = active;
  if (test->calls++ < 512) {
    char *bytes;
    (void)lua_gc(state, LUA_GCCOLLECT);
    require(test->produced - test->released <= 1);
    bytes = malloc(2049);
    require(bytes != NULL);
    memset(bytes, 'a', 2048);
    bytes[0] = bytes[1] = '-';
    bytes[2047] = '\n';
    bytes[2048] = 0;
    test->produced++;
    test->external += 2049;
    if (test->external > test->external_peak)
      test->external_peak = test->external;
    (void)lua_pushexternalstring(state, bytes, 2048, release_fragment, test);
    return 1;
  }
  if (test->calls == 514)
    return 0;
  lua_pushliteral(state, "return 42");
  return 1;
}
static void stream(struct fixture *test) {
  lua_State *state = test->state;
  test->alloc.limit = 128u * 1024u;
  lua_getglobal(state, "load");
  lua_pushcfunction(state, stream_reader);
  require(lua_pcall(state, 1, 1, 0) == LUA_OK && lua_isfunction(state, 1));
  require(lua_pcall(state, 0, 1, 0) == LUA_OK && lua_tointeger(state, 1) == 42);
  lua_settop(state, 0);
  (void)lua_gc(state, LUA_GCCOLLECT);
  (void)lua_gc(state, LUA_GCCOLLECT);
  require(test->produced == 512 && test->released == 512 &&
          test->external == 0 && test->external_peak <= 4098);
  require(test->alloc.failures == 0 && test->alloc.peak <= test->alloc.limit);
}
static const char *public_reader(lua_State *state, void *context,
                                 size_t *size) {
  (void)state;
  struct fixture *test = context;
  LuaExecution *execution = luaQ_current();
  require(execution != NULL && execution->native_depth != 0 &&
          pthread_equal(test->carrier, pthread_self()));
  test->calls++;
  if (test->calls == 1) {
    *size = 9;
    return "return 42";
  }
  *size = 0;
  return NULL;
}
static int native_reader(lua_State *state) {
  require(luaQ_current() != NULL && luaQ_current()->native_depth != 0);
  active->calls++;
  if (active->calls == 1) {
    lua_pushliteral(state, "return 42");
    return 1;
  }
  return 0;
}
static void native_enter(LuaExecution *execution, lua_State *state) {
  (void)state;
  ((struct fixture *)execution->context)->admissions++;
}
static void admission(struct fixture *test) {
  static union {
    lua_Integer alignment;
    char bytes[1024];
  } fixed;
  lua_State *state = test->state;
  size_t size;
  const char *dump;
  LuaExecution execution = {0};
  NativeStackContext *previous = luaE_getnativestackcontext(),
                     context = *previous;
  execute(state, "function owned() return assert(load('return 42'))() end; "
                 "function scripted() local n=0; return assert(load(function() "
                 "n=n+1; if n==1 then return 'return 42' end end))() end; "
                 "fixed_image=string.dump(function() return 42 end)");
  execution.context = test;
  execution.native_enter = native_enter;
  context.execution = &execution;
  (void)luaE_setnativestackcontext(&context);
  test->carrier = pthread_self();
  for (int i = 0; i < 2; ++i) {
    lua_getglobal(state, i ? "scripted" : "owned");
    require(lua_pcall(state, 0, 1, 0) == LUA_OK &&
            lua_tointeger(state, -1) == 42);
    lua_pop(state, 1);
    require(test->admissions == 0);
  }
  require(luaL_loadbufferx(state, "", 0, "=empty", "t") == LUA_OK);
  require(lua_pcall(state, 0, 0, 0) == LUA_OK);
  lua_getglobal(state, "fixed_image");
  dump = lua_tolstring(state, -1, &size);
  require(dump != NULL && size <= sizeof(fixed.bytes));
  memcpy(fixed.bytes, dump, size);
  lua_pop(state, 1);
  require(luaL_loadbufferx(state, fixed.bytes, size, "=fixed", "B") == LUA_OK);
  require(lua_pcall(state, 0, 1, 0) == LUA_OK &&
          lua_tointeger(state, -1) == 42 && test->admissions == 0);
  lua_pop(state, 1);
  lua_getglobal(state, "load");
  lua_pushcfunction(state, native_reader);
  require(lua_pcall(state, 1, 1, 0) == LUA_OK && lua_isfunction(state, -1));
  lua_pop(state, 1);
  require(test->calls == 2 && test->admissions == 2);
  test->calls = test->admissions = 0;
  require(lua_load(state, public_reader, test, "=public", "t") == LUA_OK);
  require(test->calls == 2 && test->admissions == 2 &&
          execution.native_depth == 0 && execution.managed_depth == 0);
  lua_pop(state, 1);
  (void)luaE_setnativestackcontext(previous);
}
static void oom(struct fixture *test) {
  lua_State *state = test->state;
  execute(
      state,
      "source='local n=0; '..string.rep('n=n+1; ',128)..'return n'; "
      "binary=string.dump(assert(load(source))); "
      "wide_source='local a,b,c,d,e,f,g,h,i,j=0,0,0,0,0,0,0,0,0,0; '"
      "..source; "
      "local names={}; for i=1,24 do names[i]=('%q'):format('name-'..i) end; "
      "many_binary=string.dump(assert(load('local names={'.."
      "table.concat(names,',')..'}; '..source))); "
      "function text_load() return load(source,'=text','t') end; "
      "function wide_load() return load(wide_source,'=wide','t') end; "
      "function binary_load() return load(binary,'=binary','b') end; "
      "function many_load() return load(many_binary,'=many','b') end; "
      "function reader_load() local n=0; return load(function() n=n+1; if "
      "n==1 then return source end end) end");
  const char *const loaders[] = {"text_load", "binary_load", "reader_load",
                                 "wide_load", "many_load"};
  for (size_t kind = 0; kind < sizeof(loaders) / sizeof(loaders[0]); ++kind) {
    int complete = 0;
    for (unsigned budget = 0; budget < 160 && !complete; ++budget) {
      int status;
      lua_getglobal(state, loaders[kind]);
      test->alloc.remaining = budget;
      test->alloc.failures = 0;
      test->alloc.deny = 1;
      status = lua_pcall(state, 0, 2, 0);
      test->alloc.deny = 0;
      if (status == LUA_OK && lua_isfunction(state, 1)) {
        lua_pop(state, 1);
        require(lua_pcall(state, 0, 1, 0) == LUA_OK &&
                lua_tointeger(state, 1) == 128);
        complete = 1;
      } else {
        require(status == LUA_ERRMEM ||
                (status == LUA_OK && lua_isnil(state, 1)));
        require(test->alloc.failures > 0);
      }
      require(state->native_roots == NULL && state->object_scopes == NULL);
      lua_settop(state, 0);
      (void)lua_gc(state, LUA_GCCOLLECT);
    }
    require(complete);
  }
}

static void streamed_tokens(lua_State *state) {
  execute(state,
          "local name=('long_identifier'):rep(5); "
          "for _,parts in ipairs({"
          " {'local retained=41; ', 'return retained+1'}, "
          " {'local retained=41; ',"
          "  'local a,b,c,d,e,f,g,h,i,j=1,2,3,4,5,6,7,8,9,10; ',"
          "  'return retained+a+j-10'}, "
          " {'local retained=41; ', 'local '..name..'=retained; ',"
          "  'return '..name..'+1'} "
          "}) do "
          "  local function reader(fail) "
          "    local part=0; return function() "
          "      part=part+1; collectgarbage('collect'); "
          "      assert(assert(load('local inner=23; return inner'))()==23); "
          "      if fail and part>#parts then error(fail,0) end; "
          "      return parts[part] "
          "    end "
          "  end; "
          "  local failure={}; local fn,err=load(reader(failure)); "
          "  assert(fn==nil and err==failure); collectgarbage('collect'); "
          "  assert(assert(load(reader()))()==42) "
          "end");
  require(state->native_roots == NULL);
}

static void source_lines(lua_State *state) {
  execute(state, "local parts={"
                 " 'return function(x)\\nlocal sum=x\\n',"
                 " ('sum=sum+1\\n'):rep(20), ('sum=sum+1\\n'):rep(59),"
                 " ('\\n'):rep(170)..'sum=sum+2\\nreturn sum\\nend\\n' "
                 "}; local nextpart=0; "
                 "local fn=assert(load(function() "
                 "  collectgarbage('collect'); nextpart=nextpart+1; "
                 "  return parts[nextpart] "
                 "end,'=source-lines','t'))(); "
                 "local function verify(f) "
                 "  local lines=debug.getinfo(f,'L').activelines; "
                 "  for i=2,81 do assert(lines[i],i) end; "
                 "  for i=82,251 do assert(not lines[i],i) end; "
                 "  assert(lines[252] and lines[253]); assert(f(9)==90) "
                 "end; verify(fn); "
                 "verify(assert(load(string.dump(fn),'=roundtrip','b')))");
}

static void active_lines_retry(struct fixture *test) {
  lua_State *state = test->state;
  lua_Debug info;
  unsigned failures = test->alloc.failures;
  lua_gc(state, LUA_GCSTOP);
  require(luaL_dostring(state,
                        "return setmetatable({assert(load('local n=0\\n'.."
                        "('n=n+1\\n'):rep(256)..'return n', '=active-lines'))},"
                        "{__mode='v'})") == LUA_OK);
  /* Leave enough garbage to satisfy a retry during line table growth. */
  lua_newuserdatauv(state, 65536, 0);
  lua_pop(state, 1);
  require(lua_rawgeti(state, 1, 1) == LUA_TFUNCTION);
  test->alloc.limit = test->alloc.live;
  require(lua_getinfo(state, ">SL", &info));
  test->alloc.limit = 0;
  require(test->alloc.failures > failures && lua_gettop(state) == 2);
  require(lua_rawgeti(state, 1, 1) == LUA_TFUNCTION);
  lua_pop(state, 1);
  require(strcmp(info.source, "=active-lines") == 0);
  for (int line = 1; line <= 258; ++line) {
    require(lua_rawgeti(state, 2, line) == LUA_TBOOLEAN);
    require(lua_toboolean(state, -1));
    lua_pop(state, 1);
  }
  /* The C API processes valid options even if another option is invalid. */
  require(lua_rawgeti(state, 1, 1) == LUA_TFUNCTION);
  require(!lua_getinfo(state, ">L?f", &info));
  require(lua_gettop(state) == 4 && lua_isfunction(state, 3));
  require(lua_rawgeti(state, 4, 258) == LUA_TBOOLEAN);
  lua_settop(state, 2);
  lua_gc(state, LUA_GCCOLLECT);
  require(lua_rawgeti(state, 1, 1) == LUA_TNIL);
  lua_settop(state, 0);
  lua_gc(state, LUA_GCRESTART);
}

static void binary_string_references(lua_State *state) {
  execute(
      state,
      "local source,expected={'return {'},{}; "
      "for i=1,40 do "
      "  local text=('value-%d'):format(i); "
      "  if i%2==0 then text=text..string.rep('x',60) end; "
      "  expected[i]=text; "
      "  source[#source+1]=('function() return %q end,%q,'):format(text,text) "
      "end; source[#source+1]='}'; "
      "local bytes=string.dump(assert(load(table.concat(source),'=strings'))); "
      "local offset=1; "
      "local restored=assert(load(function() "
      "  collectgarbage('collect'); "
      "  if offset>#bytes then return nil end; "
      "  local chunk=bytes:sub(offset,offset+47); offset=offset+#chunk; "
      "  return chunk "
      "end,'=fragmented-strings','b'))(); "
      "for i,text in ipairs(expected) do "
      "  assert(restored[i*2-1]()==text and restored[i*2]==text) "
      "end");
}

static void changing_rounding(lua_State *state) {
  const char *const sources[] = {"return 0.1", "return 1/10"};
  const int modes[] = {FE_DOWNWARD, FE_UPWARD};
  int original = fegetround();
  require(luaL_loadstring(state, "return assert(load(...))()") == LUA_OK);
  for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
    lua_pushstring(state, sources[i]);
    for (size_t j = 0; j < sizeof(modes) / sizeof(modes[0]); j++) {
      lua_Number expected;
      require(fesetround(modes[j]) == 0);
      /* Use the uncached C loader as the reference for this FP environment. */
      require(luaL_loadstring(state, sources[i]) == LUA_OK);
      require(lua_pcall(state, 0, 1, 0) == LUA_OK);
      expected = lua_tonumber(state, -1);
      lua_pop(state, 1);
      lua_pushvalue(state, -2);
      lua_pushvalue(state, -2);
      require(lua_pcall(state, 1, 1, 0) == LUA_OK);
      require(lua_tonumber(state, -1) == expected);
      lua_pop(state, 1);
    }
    lua_pop(state, 1);
  }
  lua_pop(state, 1);
  require(fesetround(original) == 0);
}

static void *run(void *context) {
  struct fixture *test = context;
  lua_State *state;
  int facade = strstr(test->mode, "facade") != NULL;
  if (facade) {
    static const unsigned char src[] = "require('fixture')";
    luthr_lua_runtime_allocator_config config = moving_config(&test->alloc);
    require(luthr_lua_runtime_new_with_allocator(&test->runtime, &config) ==
            LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_runtime_openlibs(test->runtime) == LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_runtime_register_c_module(
                test->runtime, "fixture", capture) == LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_runtime_run_buffer(test->runtime, src, sizeof(src) - 1,
                                         "load-library", 0, NULL,
                                         0) == LUTHR_LUA_RUNTIME_OK);
  } else {
    test->state = lua_newstate(moving_realloc, &test->alloc, 0);
    require(test->state != NULL);
    luaL_openlibs(test->state);
  }
  state = test->state;
  if (strstr(test->mode, "generational"))
    (void)lua_gc(state, LUA_GCGEN);
  if (strstr(test->mode, "semantics")) {
    execute(state,
            "assert(assert(load('return 42'))()==42); local "
            "a,b=assert(load('return marker,_ENV','=name','t',{marker=42}))(); "
            "assert(a==42 and b.marker==42); "
            "assert(assert(load('return _ENV','=nil','t',nil))()==nil); "
            "local n=0; assert(assert(load(function() n=n+1; if n==1 then "
            "return 'return ' elseif n==2 then return 42 end end))()==42); "
            "local binary=string.dump(function() return 42 end); "
            "assert(assert(load(binary,'=binary','b'))()==42); "
            "local i=0; assert(assert(load(function() i=i+1; return i<=#binary "
            "and binary:sub(i,i) or nil end,'=pieces','b'))()==42); "
            "local token={}; local f,e=load(function() error(token) end); "
            "assert(f==nil and e==token); "
            "local s='return \"a\\0b\"'; "
            "assert(assert(load(s))()=='a'..string.char(0)..'b'); "
            "assert(type(assert(load('return 1','=source')))=='function'); "
            "local before=load; local base=assert(package.loaded._G); "
            "assert(base.load==before)");
    streamed_tokens(state);
    source_lines(state);
    active_lines_retry(test);
    binary_string_references(state);
    changing_rounding(state);
  } else if (strstr(test->mode, "errors"))
    execute(
        state,
        "for _,f in ipairs({function() load({}) end,function() load('return "
        "1',{}) end,function() load('return 1','n',{}) end,function() "
        "load('return 1','n','B') end}) do assert(not pcall(f)) end; "
        "for _,f in ipairs({function() return load('return {') end,function() "
        "return load('return 1','n','b') end,function() return "
        "load(string.dump(function() end),'n','t') end,function() return "
        "load(function() return {} end) end}) do local v,e=f(); assert(v==nil "
        "and type(e)=='string') end; "
        "assert(select('#',load(function() return nil end))==1); "
        "local binary=string.dump(function() return function(x) return x+1 "
        "end end,true); "
        "for i=1,#binary-1 do "
        "local fn,err=load(binary:sub(1,i),'=truncated','b'); "
        "assert(fn==nil and type(err)=='string'); collectgarbage('collect') "
        "end; "
        "local restored=assert(load(binary,'=restored','b')); "
        "assert(restored()(41)==42 and string.dump(restored,true)==binary)");
  else if (strstr(test->mode, "reader_snapshot"))
    snapshot(test, 1, 0);
  else if (strstr(test->mode, "binary_snapshot"))
    snapshot(test, 0, 1);
  else if (strstr(test->mode, "snapshot"))
    snapshot(test, 0, 0);
  else if (strstr(test->mode, "admission"))
    admission(test);
  else if (strstr(test->mode, "stream"))
    stream(test);
  else
    oom(test);
  require(state->native_roots == NULL && state->object_scopes == NULL);
  if (facade)
    luthr_lua_runtime_free(test->runtime);
  else
    lua_close(state);
  require(test->alloc.live == 0);
  return NULL;
}
int main(int argc, char **argv) {
  struct fixture *test = calloc(1, sizeof(*test));
  pthread_t worker;
  require(test != NULL && argc == 2);
  active = test;
  test->mode = argv[1];
  require(pthread_create(&worker, NULL, run, test) == 0);
  require(pthread_join(worker, NULL) == 0);
  free(test);
  return 0;
}
