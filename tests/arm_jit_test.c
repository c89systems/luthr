/* Exercise native bodies and loops through the normal Lua call boundary. */
#include "laccess.h"
#include "lapi.h"
#include "lauxlib.h"
#include "ljit.h"
#include "lualib.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__APPLE__)
#include <pthread.h>
#endif

#define require(x)                                                             \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                  \
      abort();                                                                 \
    }                                                                          \
  } while (0)

#if defined(__linux__)
#include <sys/mman.h>
static int deny, attempts;
int __real_mprotect(void *, size_t, int);
int __wrap_mprotect(void *memory, size_t bytes, int protection) {
  if (protection & PROT_EXEC) {
    require(!(protection & PROT_WRITE));
    attempts++;
    if (deny) {
      errno = EPERM;
      return -1;
    }
  }
  return __real_mprotect(memory, bytes, protection);
}
#endif

static const char program[] =
    "local a={} for i=1,4096 do a[i]=i-2121 end "
    "return function(row,n,d) "
    "local sum, low, high = 0, math.mininteger, math.maxinteger "
    "for i=1,n do "
    "local k=((i*7919) & 4095)+1 "
    "local v=row.data[k] * row.multiplier + row.offset "
    "local q=v//d "
    "if q<low or high<=q then error('range') end "
    "sum=sum+((q ~ i) | 2) "
    "end return sum end, "
    "{data=a,multiplier=0x100000003,offset=-7919}";

static lua_Integer run(lua_State *L, int n, lua_Integer divisor) {
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  lua_pushinteger(L, n);
  lua_pushinteger(L, divisor);
  if (lua_pcall(L, 3, 1, 0) != LUA_OK) {
    fprintf(stderr, "%s\n", lua_tostring(L, -1));
    abort();
  }
  require(lua_isinteger(L, -1));
  lua_Integer value = lua_tointeger(L, -1);
  lua_pop(L, 1);
  return value;
}

static double now(void) {
  struct timespec t;
  require(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
  return (double)t.tv_sec + 1e-9 * t.tv_nsec;
}

static int order(const void *x, const void *y) {
  double a = *(const double *)x, b = *(const double *)y;
  return (a > b) - (a < b);
}

/* Both entries run the same prototype in the same single-threaded state.
 * Restore the published entry before dropping the only root. */
static void compare(lua_State *L, LuaLoopSite *site, int timed) {
  uintptr_t generated = site->entry;
  const lua_Integer divisors[] = {-1,           2, -3, 7919, LUA_MININTEGER,
                                  0x100000003LL};
  for (size_t i = 0; i < sizeof(divisors) / sizeof(*divisors); ++i) {
    site->entry = (uintptr_t)luaJ_readloop;
    lua_Integer expected = run(L, 8192, divisors[i]);
    site->entry = generated;
    require(run(L, 8192, divisors[i]) == expected);
  }
  if (!timed)
    return;
  enum { samples = 9, count = 524288 };
  double times[2][samples];
  for (int i = 0; i < samples; ++i) {
    lua_Integer sums[2];
    for (int j = 0; j < 2; ++j) {
      int which = (i + j) % 2;
      site->entry = which ? generated : (uintptr_t)luaJ_readloop;
      double start = now();
      sums[which] = run(L, count, 17);
      times[which][i] = now() - start;
    }
    require(sums[0] == sums[1]);
  }
  site->entry = generated;
  for (int i = 0; i < 2; ++i)
    qsort(times[i], samples, sizeof(double), order);
  double portable = times[0][samples / 2], jit = times[1][samples / 2];
  printf("read loop, %d pairs of %d iterations, portable %.3f ms, JIT %.3f ms, "
         "speedup %.3fx\n",
         samples, count, portable * 1000, jit * 1000, portable / jit);
}

static lua_State *warmup(LuaLoopSite **loop) {
  lua_State *L = luaL_newstate();
  require(L != NULL);
  luaL_openlibs(L);
  require(luaL_dostring(L, program) == LUA_OK);
  luaX_lockstate(L);
  luaA_sharevalue(L, s2v(L->top.p - 1));
  luaX_unlockstate(L);
  const LClosure *closure = lua_topointer(L, 1);
  require(closure && closure->p->sizeloops == 1);
  LuaLoopSite *site = closure->p->loops;
  require(site->flags == LUA_LOOP_READ);
  lua_gc(L, LUA_GCCOLLECT);
#if defined(__linux__)
  attempts = 0; /* The fixture construction loop can compile too. */
#endif
  run(L, 4096, 17);
  *loop = site;
  return L;
}

#if defined(__APPLE__)
static void checkpool(void) {
  enum { slots = LUA_DARWIN_JIT_SLOTS };
  lua_State *states[slots + 1];
  LuaLoopSite *sites[slots + 1];
  for (int i = 0; i <= slots; i++) {
    states[i] = warmup(&sites[i]);
    if (i < slots) {
      require(sites[i]->allocation && sites[i]->codesize == 16384);
      for (int j = 0; j < i; j++)
        require(sites[i]->allocation != sites[j]->allocation);
    } else {
      require(sites[i]->entry == (uintptr_t)luaJ_readloop);
      require(!sites[i]->allocation && !sites[i]->codesize);
    }
  }
  lua_Integer expected = run(states[slots], 8192, 17);
  require(luaL_dostring(states[slots], "debug.sethook(function() end, '', 19)") == LUA_OK);
  require(run(states[slots], 8192, 17) == expected);
#if LUA_DARWIN_JIT_SLOTS > 0
  require(run(states[0], 8192, 17) == expected);
  uintptr_t freed = (uintptr_t)sites[slots - 1]->allocation;
  lua_close(states[slots - 1]);
  states[slots - 1] = warmup(&sites[slots - 1]);
  require(sites[slots - 1]->allocation);
  if (slots > 1) {
    require((uintptr_t)sites[slots - 1]->allocation == freed);
    require(run(states[0], 8192, 17) == expected);
  }
  require(run(states[slots - 1], 8192, 17) == expected);
#endif
  for (int i = 0; i <= slots; i++)
    lua_close(states[i]);
}
#endif

/* Compare independent copies so that a fallback plan and native code
 * never share ownership of the same site. Each body takes the number of
 * iterations and a C callback, and produces an exactly representable sum. */
static int checkarguments(lua_State *L) {
  require(lua_gettop(L) == 5 && lua_isinteger(L, 1));
  require(lua_tointeger(L, 2) == 17 && lua_toboolean(L, 3));
  require(strcmp(lua_tostring(L, 4), "literal") == 0);
  require(lua_tointeger(L, 5) == -73);
  lua_pushvalue(L, 1);
  return 1;
}

typedef struct {
  const char *name;
  const char *source;
  int callback;
} Case;

static const Case cases[] = {
    {"closure",
     "return function(n) local f,s=nil,0 for i=1,n do "
     "f=function() return 7 end s=s+i end return s+f() end",
     0},
    {"mixed read",
     "return function(n) local row={x=1.5} local sum,one=0.0,1 "
     "for i=1,n do local v=(i & 7)%3 "
     "local sign=(v==one and -v or v) "
     "sum=sum+row.x*sign end return sum end",
     0},
    {"integer",
     "return function(n) local s=0 for i=1,n do s=s+i end return s end", 0},
    {"float",
     "return function(n) local s=0.0 for i=1,n do s=s+i*0.5 end return s end",
     0},
    {"mixed",
     "return function(n) local s,x=0.0,1.5 for i=1,n do s=s+x*i-i end return s "
     "end",
     0},
    {"conditional",
     "return function(n) local i,s=0,0 while i<n do i=i+1 s=s+i end return s "
     "end",
     0},
    {"field",
     "return function(n) local t={a=0} for i=1,n do t.a=t.a+i end return t.a "
     "end",
     0},
    {"indexed",
     "return function(n) local t={0} local k=1 for i=1,n do t[k]=t[k]+i end "
     "return t[k] end",
     0},
    {"indexed with captured fields",
     "local step={value=1} return function(n) local t={0}; local k=1 "
     "for i=1,n do "
     "t[k]=t[k]+step.value; t[k]=t[k]+step.value; t[k]=t[k]+step.value; "
     "t[k]=t[k]+step.value; t[k]=t[k]+step.value; t[k]=t[k]+step.value; "
     "t[k]=t[k]+step.value; t[k]=t[k]+step.value; t[k]=t[k]+step.value "
     "end return t[k] end",
     0},
    {"constructor",
     "return function(n) local s=0 for i=1,n do local t={a=i,b=9} s=s+t.a end "
     "return s end",
     0},
    {"C calls",
     "return function(n,f) local s=0 for i=1,n do "
     "s=s+f(i,17,true,'literal',-73) end return s end",
     0},
    {"managed body",
     "local t={a=7} return function(n) local v=t return v.a*0.5+n end", 1},
    {"table arithmetic",
     "local t={a=3.5,b=1} return function(n) local v=t return n*v.a-v.b end",
     1},
    {"capture body", "local s=0 return function(n) s=s+n return s end", 1},
};

static lua_Number exercise(lua_State *L, int index, int n, int callback) {
  lua_Number result = 0;
  for (int i = 1; i <= (callback ? n : 1); ++i) {
    lua_pushvalue(L, index);
    lua_pushinteger(L, callback ? i : n);
    lua_pushcfunction(L, checkarguments);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK) {
      fprintf(stderr, "%s\n", lua_tostring(L, -1));
      abort();
    }
    require(lua_isnumber(L, -1));
    result += lua_tonumber(L, -1);
    lua_pop(L, 1);
  }
  return result;
}

/* A truncated entry must be rejected even when the last instruction
 * emitted was a branch whose target still needs to be resolved. */
static void check_capacity(const Proto *p, const LuaLoopSite *site) {
  unsigned char buffer[128];
  for (size_t capacity = 0; capacity < sizeof(buffer); ++capacity) {
    memset(buffer, 0xa5, sizeof(buffer));
    require(!luaJ_emitcode(p, site, buffer, capacity));
    for (size_t i = capacity; i < sizeof(buffer); ++i)
      require(buffer[i] == 0xa5);
  }
}

static LuaLoopSite *loadcase(lua_State *L, const Case *test, int reference,
                             const char **mode) {
  require(luaL_dostring(L, test->source) == LUA_OK);
  const LClosure *closure = lua_topointer(L, -1);
  Proto *p = closure->p;
  LuaLoopSite *site = p->nativecall ? p->nativecall : p->loops;
  require(site && (p->nativecall || p->sizeloops == 1));
  if (!reference) {
    check_capacity(p, site);
    return site;
  }
  *mode = "portable";
  if (test->callback) {
    site->captureadds = luaJ_portableincrements(p);
    site->entry = (uintptr_t)luaJ_portablecall;
  } else if (site->flags == LUA_LOOP_READ) {
    site->entry = (uintptr_t)luaJ_readloop;
  } else if (site->flags && !(site->flags & ~LUA_LOOP_NUMERIC)) {
#if LUA_PORTABLE_FLOAT_PLAN
    luaX_lockstate(L);
    require(luaJ_bindnumeric(L, p, site));
    luaX_unlockstate(L);
#endif
    site->entry = (uintptr_t)luaJ_numericloop;
  } else if (site->flags & LUA_LOOP_FIELDS) {
    site->entry = (uintptr_t)luaJ_fieldloop;
#if LUA_PORTABLE_NATIVE_LOOPS
  } else if (site->flags & LUA_LOOP_NATIVE_CALLS) {
    site->entry = (uintptr_t)luaJ_nativecallloop;
#endif
  } else {
    *mode = "VM";
    site->entry = LUA_LOOP_UNAVAILABLE;
  }
  return site;
}

static void checkcase(lua_State *L, const Case *test, int timed, int denied) {
  const char *mode = NULL;
  fprintf(stderr, "Checking %s\n", test->name);
  loadcase(L, test, 1, &mode);
  LuaLoopSite *compiled = loadcase(L, test, 0, &mode);
  require(exercise(L, 1, 512, test->callback) ==
          exercise(L, 2, 512, test->callback));
  if (denied) {
    require(!compiled->codesize && compiled->entry >= LUA_LOOP_UNAVAILABLE);
  } else {
    require(compiled->codesize && compiled->allocation &&
            compiled->entry > LUA_LOOP_UNAVAILABLE);
  }
  enum { samples = 9 };
  double times[2][samples];
  int count = timed ? (test->callback ? 32768 : 131072) : 1024;
  for (int i = 0; i < (timed ? samples : 1); ++i) {
    lua_Number results[2];
    for (int j = 0; j < 2; ++j) {
      int which = (i + j) % 2;
      double start = now();
      results[which] = exercise(L, which + 1, count, test->callback);
      times[which][i] = now() - start;
    }
    require(results[0] == results[1]);
  }
  if (timed) {
    for (int i = 0; i < 2; ++i)
      qsort(times[i], samples, sizeof(double), order);
    double ref = times[0][samples / 2], jit = times[1][samples / 2];
    printf("%s, %d pairs of %d iterations, %s %.3f ms, JIT %.3f ms, speedup "
           "%.3fx\n",
           test->name, samples, count, mode, ref * 1000, jit * 1000, ref / jit);
  }
  lua_settop(L, 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(G(L)->native_loop_bytes == 0);
}

/* Check the poll boundary, wrapped counters, long steps, and rebinding
 * of an indexed operand against the same code under a count hook. */
static void boundaries(lua_State *L) {
  const char *checks =
      "local function run(first,limit,step,s) "
      " for i=first,limit,step do s=s+i*7-3 end return s end "
      "local function fraction(first,limit,step,s) "
      " for i=first,limit,step do s=s+i*0.25-1.0 end return s end "
      "local function compare(f,a,b,d,v) "
      " local x=f(a,b,d,v) "
      " debug.sethook(function() end,'',19) "
      " local y=f(a,b,d,v) debug.sethook() "
      " assert(x==y and math.type(x)==math.type(y)) end "
      "for _,n in ipairs{513,3,4,127,128,129,255,256,257,16385} do "
      " compare(run,n,1,-1,math.maxinteger) "
      " compare(run,math.mininteger,math.mininteger+n,1,1) "
      " compare(fraction,0,n,1,-0.5) "
      " compare(fraction,0x7ffffff0,0x7ffffff0+n,1,0.0) "
      " compare(fraction,-0x80000000,-0x80000000-n,-1,0.0) "
      " compare(fraction,0,n<<34,1<<34,0.0) "
      "end "
      "local function update(t,k,n) "
      " for i=1,n do t[k]=t[k]+i end return t[k] end "
      "local t={1,2} "
      "assert(update(t,1,512)==131329 and update(t,2,512)==131330) "
      "assert(update({x=3},'x',512)==131331) "
      "local writes=0 "
      "local proxy=setmetatable({},{__index=function() return 1 end,"
      " __newindex=function(_,k,v) writes=writes+1 assert(v==writes+1) end}) "
      "assert(update(proxy,1,512)==1 and writes==512) "
      "local k=1 local r={1,1} "
      "for i=1,512 do r[k]=r[k]+i k=3-k end "
      "assert(r[1]==65537 and r[2]==65793)";
  if (luaL_dostring(L, checks) != LUA_OK) {
    fprintf(stderr, "%s\n", lua_tostring(L, -1));
    abort();
  }
}

#include "read_jit.h"
#include "recursive_jit.h"

int main(int argc, char **argv) {
  int timed = argc == 2 && !strcmp(argv[1], "--measure");
  int denied = argc == 2 && !strcmp(argv[1], "--deny");
#if defined(__linux__)
  int disabled = 0;
#if defined(__arm__)
  disabled = LUA_ARMHF_JIT_BYTES == 0;
#endif
  denied |= disabled;
  deny = denied;
#else
  require(!denied);
  fprintf(stderr, "Apple JIT protection: %s\n",
          pthread_jit_write_protect_supported_np() ? "per-thread" : "per-page");
  if (!timed || LUA_DARWIN_JIT_SLOTS < 128)
    checkpool();
  if (LUA_DARWIN_JIT_SLOTS < 128)
    return 0;
#endif
  LuaLoopSite *site;
  lua_State *L = warmup(&site);
#if defined(__linux__)
  require(attempts == !disabled);
#endif
  if (denied) {
    require(site->entry == (uintptr_t)luaJ_readloop && !site->allocation);
  } else {
    require(site->codesize && site->allocation &&
            site->entry > (uintptr_t)LUA_LOOP_UNAVAILABLE);
    require(site->entry != (uintptr_t)luaJ_readloop);
  }
  compare(L, site, timed);
  lua_settop(L, 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(G(L)->native_loop_bytes == 0);
  for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i)
    checkcase(L, &cases[i], timed, denied);
  boundaries(L);
  check_recursive(L, denied);
  check_read_scan(L, denied);
  lua_close(L);
  return 0;
}
