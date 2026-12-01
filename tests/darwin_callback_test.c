#include "lprefix.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "lauxlib.h"
#include "ljit.h"
#include "lualib.h"

static int deny_executable;
static unsigned executable_requests, executable_grants;

/* Linked into this test only. Exercise a host that refuses executable memory.
 */
int mprotect(void *memory, size_t size, int protection) {
  typedef int (*Protect)(void *, size_t, int);
  Protect protect;
  int executable = (protection & PROT_EXEC) != 0;
  int result;
  if (executable) {
    ++executable_requests;
    if (deny_executable) {
      errno = EACCES;
      return -1;
    }
  }
  protect = (Protect)dlsym(RTLD_NEXT, "mprotect");
  if (protect == NULL)
    abort();
  result = protect(memory, size, protection);
  if (executable && result == 0)
    ++executable_grants;
  return result;
}

static void require(int condition, const char *reason) {
  if (!condition) {
    fprintf(stderr, "%s\n", reason);
    exit(1);
  }
}

static int invoke(lua_State *L) {
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  lua_call(L, 1, 1);
  return 1;
}

typedef struct CarrierProbe {
  lua_State *state;
  uint64_t generation;
} CarrierProbe;

static void *run_published_callback(void *context) {
  CarrierProbe *probe = context;
  NativeStackContext *native = luaE_getnativestackcontext();
  lua_State *L = probe->state;
  require(native->synced_code == 0,
          "fresh carrier inherited code synchronization");
  for (int i = 0; i < 8; ++i) {
    lua_pushcfunction(L, invoke);
    lua_pushvalue(L, 1);
    lua_pushinteger(L, i);
    require(lua_pcall(L, 2, 1, 0) == LUA_OK &&
                lua_tointeger(L, -1) == 515 + 2 * i,
            "published callback produced the wrong result on a fresh carrier");
    lua_pop(L, 1);
  }
  require(native->synced_code == probe->generation,
          "callback did not synchronize code on the executing carrier");
  return NULL;
}

int main(int argc, char **argv) {
  const LClosure *closure;
  const LuaLoopSite *site;
  size_t native_bytes;
  pthread_t carrier;
  CarrierProbe probe;
  lua_State *L = luaL_newstate();
  require(L != NULL && argc == 3,
          "expected a collector and an executable policy");
  deny_executable = strcmp(argv[2], "denied") == 0;
  require(deny_executable || strcmp(argv[2], "allowed") == 0,
          "unknown executable policy");
  if (strcmp(argv[1], "generational") == 0)
    lua_gc(L, LUA_GCGEN);
  else
    require(strcmp(argv[1], "incremental") == 0, "unknown collector");
  luaL_openlibs(L);
  lua_pushcfunction(L, invoke);
  lua_setglobal(L, "invoke");
  if (luaL_dostring(
          L, "local calls = 0\n"
             "local function add(x) calls = calls + 1; return calls + x end\n"
             "for i = 1, 512 do assert(invoke(add, i) == 2*i) end\n"
             "assert(not pcall(invoke, add, {}) and calls == 513)\n"
             "assert(invoke(add, 99) == 613)\n"
             "return add") != LUA_OK) {
    const char *message = lua_tostring(L, -1);
    require(0, message != NULL ? message : "callback failed");
  }
  closure = lua_topointer(L, -1);
  require(closure != NULL && closure->p->nativecall != NULL,
          "callback site missing");
  site = closure->p->nativecall;
  require(executable_requests == 1,
          "callback did not request exactly one executable allocation");
  require(site->entry > LUA_LOOP_UNAVAILABLE,
          "callback body was not published");
  native_bytes = __atomic_load_n(&G(L)->native_loop_bytes, __ATOMIC_RELAXED);
  if (executable_grants != 0) {
    require(!deny_executable && site->codesize != 0 && site->allocsize > 0 &&
                native_bytes == site->allocsize,
            "executable allocation was not accounted");
  } else {
    require(
        site->entry == (uintptr_t)luaJ_portablecall && native_bytes == 0,
        "portable callback was not installed after executable memory refusal");
  }
  probe = (CarrierProbe){lua_newthread(L), site->code_generation};
  lua_pushvalue(L, -2);
  lua_xmove(L, probe.state, 1);
  require(pthread_create(&carrier, NULL, run_published_callback, &probe) == 0,
          "could not start a fresh carrier");
  require(pthread_join(carrier, NULL) == 0, "could not join the fresh carrier");
  lua_pop(L, 2);
  lua_gc(L, LUA_GCCOLLECT);
  lua_gc(L, LUA_GCCOLLECT);
  require(__atomic_load_n(&G(L)->native_loop_bytes, __ATOMIC_RELAXED) == 0,
          "callback executable allocation survived collection");
  lua_close(L);
  puts(executable_grants != 0 ? "Emitted callback verified"
                              : "Portable callback verified");
  return 0;
}
