/* Apple Silicon executable storage for guarded loops and callbacks. See lua.h. */
#define LUA_CORE
#include "lprefix.h"

#include "ljit.h"

#if LUA_ARM_JIT
#if LUA_DARWIN_JIT_SLOTS > 0
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

/* A hardened process can have just one MAP_JIT mapping. Share it across
** states, keep the metadata outside executable storage and return it when
** the last prototype is freed. Exhaustion leaves the portable path live. */
enum { SLOT_BYTES = 16384, SLOTS = LUA_DARWIN_JIT_SLOTS };
static pthread_mutex_t arena_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char *arena;
static unsigned live;
static unsigned char used[SLOTS];

typedef struct WriteRequest {
  const Proto *proto;
  const LuaLoopSite *site;
  unsigned slot;
} WriteRequest;

static _Thread_local const WriteRequest *pending;

/* Accept only the current compiler's request. The callback has no caller-
** supplied destination or instruction bytes. Only the bounded emitter
** writes to the reserved slot, without allocation or calls into Lua. */
static int writecode (void *context) {
  const WriteRequest *request = pending;
  pending = NULL;
  if (request == NULL || request != context || request->slot >= SLOTS ||
      !used[request->slot] ||
      __atomic_load_n(&request->site->entry, __ATOMIC_RELAXED) != LUA_LOOP_BUILDING)
    return 0;
  return luaJ_emitcode(request->proto, request->site,
                       arena + request->slot * SLOT_BYTES, SLOT_BYTES);
}
PTHREAD_JIT_WRITE_ALLOW_CALLBACKS_NP(writecode);

static void release (unsigned slot) {
  lua_assert(slot < SLOTS && used[slot] && live > 0);
  used[slot] = 0;
  if (--live == 0 && munmap(arena, SLOTS * SLOT_BYTES) == 0)
    arena = NULL;
}

uintptr_t luaJ_publishcode (const Proto *p, LuaLoopSite *site) {
  WriteRequest request = {p, site, 0};
  uintptr_t result = LUA_LOOP_UNAVAILABLE;
  int perthread = pthread_jit_write_protect_supported_np();
  unsigned char *code;
  if (pending != NULL) return result;
  pthread_mutex_lock(&arena_lock);
  if (arena == NULL) {
    int prot = PROT_READ | PROT_WRITE;
    void *base;
    if (perthread) prot |= PROT_EXEC;
    else {
      long page = sysconf(_SC_PAGESIZE);
      if (page <= 0 || SLOT_BYTES % page != 0) goto done;
    }
    base = mmap(NULL, SLOTS * SLOT_BYTES, prot,
                MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (base == MAP_FAILED) goto done;
    arena = base;
  }
  if (live == SLOTS) goto done;
  while (used[request.slot]) request.slot++;
  code = arena + request.slot * SLOT_BYTES;
  used[request.slot] = 1;
  live++;
  /* Without per-thread protection the callback is an ordinary call.
  ** Only change permissions on whole, unoccupied pages. Reused slots
  ** may still be executable from their last publication. */
  if (!perthread && mprotect(code, SLOT_BYTES, PROT_READ | PROT_WRITE) != 0) {
    release(request.slot);
    goto done;
  }
  pending = &request;
  if (pthread_jit_write_with_callback_np(writecode, &request) &&
      (perthread || mprotect(code, SLOT_BYTES, PROT_READ | PROT_EXEC) == 0)) {
    sys_icache_invalidate(code, SLOT_BYTES);
    site->allocation = code;
    site->codesize = SLOT_BYTES;
    result = cast(uintptr_t, code);
  }
  else release(request.slot);
  pending = NULL;
 done:
  pthread_mutex_unlock(&arena_lock);
  return result;
}

void luaJ_releasecode (void *code) {
  pthread_mutex_lock(&arena_lock);
  release(cast_uint((cast(unsigned char *, code) - arena) / SLOT_BYTES));
  pthread_mutex_unlock(&arena_lock);
}
#else
uintptr_t luaJ_publishcode (const Proto *p, LuaLoopSite *site) {
  UNUSED(p);
  UNUSED(site);
  return LUA_LOOP_UNAVAILABLE;
}

void luaJ_releasecode (void *code) {
  lua_assert(code == NULL);
  UNUSED(code);
}
#endif
#endif
