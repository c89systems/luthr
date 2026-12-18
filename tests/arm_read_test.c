/* Exercise shared reads through the normal Lua call boundary. */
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
  run(L, 4096, 17);
  *loop = site;
  return L;
}

int main(int argc, char **argv) {
  int timed = argc == 2 && !strcmp(argv[1], "--measure");
  int denied = argc == 2 && !strcmp(argv[1], "--deny");
#if defined(__linux__)
  deny = denied;
#else
  require(!denied);
  fprintf(stderr, "Apple JIT protection: %s\n",
          pthread_jit_write_protect_supported_np() ? "per-thread" : "per-page");
#endif
  LuaLoopSite *site;
  lua_State *L = warmup(&site);
#if defined(__linux__)
  require(attempts == 1);
#endif
  if (denied) {
    require(site->entry == (uintptr_t)luaJ_readloop && !site->allocation);
  } else {
    require(site->codesize && site->allocation &&
            site->entry > (uintptr_t)LUA_LOOP_UNAVAILABLE);
    require(site->entry != (uintptr_t)luaJ_readloop);
  }
#if defined(__APPLE__)
  /* Recycle code pages while the original entry remains callable. */
  lua_Integer expected = run(L, 8192, 17);
  for (int i = 0; i < 2; ++i) {
    LuaLoopSite *other;
    lua_State *second = warmup(&other);
    require(other->allocation && other->allocation != site->allocation);
    require(run(second, 8192, 17) == expected);
    lua_close(second);
    require(run(L, 8192, 17) == expected);
  }
#endif
  compare(L, site, timed);
  lua_settop(L, 0);
  lua_gc(L, LUA_GCCOLLECT);
  require(G(L)->native_loop_bytes == 0);
  lua_close(L);
  return 0;
}
