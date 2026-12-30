#ifndef LUTHR_BENCH_WORKLOAD_H
#define LUTHR_BENCH_WORKLOAD_H

#include "../../src/cpu_capacity.h"
#include <errno.h>
#include <inttypes.h>
#include <lauxlib.h>
#include <lualib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef LUTHR_BENCH_GC_PROBE
#include "gc_probe.h"
#endif

#define require(c)                                                             \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                  \
      abort();                                                                 \
    }                                                                          \
  } while (0)

struct memory {
  uint64_t live, peak;
};

static uint64_t now(clockid_t clock) {
  struct timespec stamp;
  require(clock_gettime(clock, &stamp) == 0);
  return (uint64_t)stamp.tv_sec * 1000000000 + (uint64_t)stamp.tv_nsec;
}

static void *allocate(void *context, void *old, size_t old_size, size_t size) {
  struct memory *memory = context;
  uint64_t live, peak;
  void *result;
  if (old == NULL)
    old_size = 0;
  if (size == 0) {
    free(old);
    __atomic_fetch_sub(&memory->live, old_size, __ATOMIC_RELAXED);
    return NULL;
  }
  result = realloc(old, size);
  if (result == NULL)
    return NULL;
  if (size >= old_size)
    live =
        __atomic_fetch_add(&memory->live, size - old_size, __ATOMIC_RELAXED) +
        size - old_size;
  else
    live =
        __atomic_fetch_sub(&memory->live, old_size - size, __ATOMIC_RELAXED) -
        (old_size - size);
  peak = __atomic_load_n(&memory->peak, __ATOMIC_RELAXED);
  while (peak < live &&
         !__atomic_compare_exchange_n(&memory->peak, &peak, live, 0,
                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
  }
#ifdef LUTHR_BENCH_GC_PROBE
  gc_probe_allocation(live);
#endif
  return result;
}

static int number(const char *text, unsigned minimum, unsigned maximum,
                  unsigned *out) {
  char *end;
  unsigned long value;
  errno = 0;
  value = strtoul(text, &end, 10);
  if (errno || end == text || *end || value < minimum || value > maximum)
    return 0;
  *out = (unsigned)value;
  return 1;
}

static const char *error_text(lua_State *L) {
  const char *message = lua_tostring(L, -1);
  return message != NULL ? message : "non-string Lua error";
}

static int call(lua_State *L, int index) {
  lua_pushvalue(L, index);
  if (lua_pcall(L, 0, 0, 0) == LUA_OK)
    return 0;
  fprintf(stderr, "benchmark control: %s\n", error_text(L));
  lua_pop(L, 1);
  return 1;
}

static int compare_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static void print_affinity(const struct luthr_capacity *cpus) {
  printf("{\"affinity_cpus\":[");
#if defined(__linux__)
  unsigned count = 0;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
    if (CPU_ISSET(cpu, &cpus->affinity))
      printf("%s%d", count++ ? "," : "", cpu);
#else
  (void)cpus;
#endif
  printf("]");
}

static int valid_collector(const char *collector) {
  return strcmp(collector, "automatic") == 0 ||
         strcmp(collector, "incremental") == 0 ||
         strcmp(collector, "generational") == 0;
}

/* Leave run, reset, validate and the positive checksum rooted on the host
 * stack. The caller owns the state and closes it on setup failure. */
static lua_Integer load_workload(lua_State *L, const char *script,
                                 const char *workload, const char *collector,
                                 unsigned iterations, unsigned tasks) {
  lua_Integer expected;
  if (strcmp(collector, "automatic") != 0)
    lua_gc(L, strcmp(collector, "generational") == 0 ? LUA_GCGEN : LUA_GCINC);
  if (luaL_loadfile(L, script) != LUA_OK) {
    fprintf(stderr, "benchmark source: %s\n", error_text(L));
    return 0;
  }
  lua_pushstring(L, workload);
  lua_pushinteger(L, iterations);
  lua_pushinteger(L, tasks);
  if (lua_pcall(L, 3, 4, 0) != LUA_OK) {
    fprintf(stderr, "benchmark setup: %s\n", error_text(L));
    return 0;
  }
  require(lua_isfunction(L, 1) && lua_isfunction(L, 2) &&
          lua_isfunction(L, 3) && lua_isinteger(L, 4));
  expected = lua_tointeger(L, 4);
  require(expected > 0 && lua_checkstack(L, (int)tasks + 8));
  return expected;
}

static void prepare_job(lua_State *L, lua_State *child, unsigned id) {
  require(lua_gettop(child) == 0);
  lua_pushvalue(L, 1);
  lua_xmove(L, child, 1);
  lua_pushinteger(child, id);
}

#endif
