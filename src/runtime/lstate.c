/*
** $Id: lstate.c $
** Global State
** See Copyright Notice in lua.h
*/

#define lstate_c
#define LUA_CORE

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "lprefix.h"


#include <stddef.h>
#include <string.h>
#include <pthread.h>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif
#if defined(__linux__) && !defined(__GLIBC__)
#include <inttypes.h>
#include <stdio.h>
#include <sys/auxv.h>
#include <sys/resource.h>
#endif

#include "lua.h"

#include "lapi.h"
#include "laccess.h"
#include "lcallback.h"
#include "lcli.h"
#include "ldebug.h"
#include "ldo.h"
#include "lfunc.h"
#include "lgc.h"
#include "llex.h"
#include "lmem.h"
#include "lmempage.h"
#include "lprocess.h"
#include "lscheduler.h"
#include "lspawn.h"
#include "lstackapi.h"
#include "lstate.h"
#include "ltablestorage.h"
#include "lstring.h"
#include "ltable.h"
#include "ltm.h"



#define fromstate(L)	(cast(LX *, cast(lu_byte *, (L)) - offsetof(LX, l)))


/*
** these macros allow user-specific actions when a thread is
** created/deleted
*/
#if !defined(luai_userstateopen)
#define luai_userstateopen(L)		((void)L)
#endif

#if !defined(luai_userstateclose)
#define luai_userstateclose(L)		((void)L)
#endif

#if !defined(luai_userstatethread) && !defined(luai_userstatefree) && \
    !defined(luai_userstateresume) && !defined(luai_userstateyield)
#define LUA_PRIVATE_SPAWN
#endif

#if !defined(luai_userstatethread)
#define luai_userstatethread(L,L1)	((void)L)
#endif

#if !defined(luai_userstatefree)
#define luai_userstatefree(L,L1)	((void)L)
#endif


/* Pacing and charged storage are independent. Rebasing a work allowance never
** rewrites physical accounting or consumes another worker's return credits. */
void luaE_setdebt (global_State *g, l_mem debt) {
  l_mem used = getgcbytes(g);
  l_mem step = debt > MAX_LMEM - used ? MAX_LMEM : used + debt;
  __atomic_store_n(&g->GCstep, step, __ATOMIC_RELAXED);
}

/* Keep active frames at stable addresses, including their debug handles and
** continuations. Two frames live with the thread. Split the warm reserve
** into two blocks that each fit the 256-byte pool on 64-bit hosts. */
typedef struct LuaCallBlock {
  struct LuaCallBlock *previous;
  unsigned count;
  CallInfo frames[];
} LuaCallBlock;

enum { CALL_WARM_FRAMES = 3, CALL_BLOCK_FRAMES = 2 * CALL_WARM_FRAMES };
#define callblockbytes(n) \
  (offsetof(LuaCallBlock, frames) + (n) * sizeof(CallInfo))
#define CALL_CACHE_BYTES (2 * callblockbytes(CALL_WARM_FRAMES))

_Static_assert(callblockbytes(CALL_BLOCK_FRAMES) <= LUA_ALLOC_MAX,
               "call blocks must use the dedicated frame pool");

static void linkframes (CallInfo *previous, CallInfo *frames, unsigned count) {
  unsigned i;
  for (i = 0; i < count; i++) {
    CallInfo *ci = &frames[i];
    previous->next = ci;
    ci->previous = previous;
    ci->u.l.trap = 0;
    previous = ci;
  }
  previous->next = NULL;
}

/* A host stack starts with just its C base frame. Bounded API operations
** write every slot they push and the collector only scans below top.
** Before a managed call can expose a register window beyond top,
** link both spare frames and clear only the unused suffix under the
** gate or a host entry ticket. Live slots can hold links in
** the to-be-closed list. */
void luaE_prepareframes (lua_State *L) {
  StkId slot;
  lua_assert(luaE_hostinline(L) && L->ci == &L->base_ci &&
             L->base_ci.next == NULL && L->call_blocks == NULL);
  _Static_assert(LUA_VNIL == 0, "a cleared slot must be nil");
  linkframes(&L->base_ci, L->frames, 2);
  slot = L->top.p;
  lua_assert(L->stack.p <= slot && slot <= L->stack_last.p + EXTRA_STACK);
  memset(slot, 0, cast_sizet(L->stack_last.p + EXTRA_STACK - slot) *
                  sizeof(*slot));
}

/* Keep one loop for both block sizes. The inline pair used during stack
** initialization still has a constant count. */
static void __attribute__((noinline)) linkblock (CallInfo *previous,
                                                LuaCallBlock *block) {
  linkframes(previous, block->frames, block->count);
}

CallInfo *luaE_extendCI (lua_State *L, int err) {
  unsigned count = L->call_bytes < CALL_CACHE_BYTES
                   ? CALL_WARM_FRAMES : CALL_BLOCK_FRAMES;
  size_t bytes = callblockbytes(count);
  LuaCallBlock *block = NULL;
  CallInfo *previous;
  /* A shallow host stack without a loan need not pin a private page
  ** and directory for its first block. The pool still handles deeper
  ** calls and allocation pressure, including the emergency retry. */
  if (luaE_hostinline(L) && !L->call_blocks && !L->host_cache &&
      L->allocation == NULL && luaX_execution(L) == NULL)
    block = cast(LuaCallBlock *, luaM_tryalloc(L, bytes));
  if (block == NULL)
    block = cast(LuaCallBlock *, luaM_allocframes(L, bytes));
  if (l_unlikely(block == NULL)) {
    if (err)
      luaM_error(L);  /* raise the error */
    return NULL;  /* else only report it */
  }
  /* Allocation may service a collection. Find the retained tail after it. */
  block->previous = L->call_blocks;
  block->count = count;
  previous = block->previous == NULL ? &L->frames[1]
    : &block->previous->frames[block->previous->count - 1];
  linkblock(previous, block);
  L->call_blocks = block;
  L->call_bytes += bytes;
  return L->ci->next;
}


static void freecallblock (lua_State *owner, lua_State *L) {
  LuaCallBlock *block = L->call_blocks;
  size_t bytes = callblockbytes(block->count);
  block->frames[0].previous->next = NULL;
  L->call_blocks = block->previous;
  L->call_bytes -= bytes;
  luaM_freemem(owner, block, bytes);
}


static int canfreecallblock (lua_State *L, CallInfo *reserve, size_t keep) {
  LuaCallBlock *block = L->call_blocks;
  return reserve != NULL && block != NULL &&
    L->call_bytes - callblockbytes(block->count) >= keep &&
    cast(uintptr_t, reserve) - cast(uintptr_t, block->frames) >=
      block->count * sizeof(CallInfo);
}

/* A closed stack can be reused before GC. If it is empty when trimmed,
** its inline pair covers the finalizer reserve. Keep the usual gradual
** trim for deeper chains until only the two small blocks remain. */
static size_t callreserve (lua_State *L) {
  if (L->trim_calls && L->call_bytes <= CALL_CACHE_BYTES &&
      L->ci == &L->base_ci && L->top.p == L->stack.p + 1)
    return 0;
  return L->call_bytes / 2 > CALL_CACHE_BYTES ? L->call_bytes / 2
                                              : CALL_CACHE_BYTES;
}

int luaE_cantrimCI (lua_State *L) {
  size_t keep = callreserve(L);
  return L->call_bytes > keep &&
         canfreecallblock(L, luaE_cireserve(L->ci), keep);
}

void luaE_shrinkCI (lua_State *L, lua_State *owner) {
  CallInfo *reserve = luaE_cireserve(L->ci);
  size_t keep = callreserve(L);
  if (L->ci != &L->base_ci || keep == 0) L->trim_calls = 0;
  while (canfreecallblock(L, reserve, keep))
    freecallblock(owner, L);
}


#if defined(__linux__) && !defined(__GLIBC__)
/* Find the initial stack without musl's page-by-page mremap probe. AT_RANDOM
** belongs to the initial stack even when a worker forks or a runner omits
** the stack label. Only a labelled Linux stack can grow below its mapping. */
static int mainstackbounds (uintptr_t *base, size_t *size) {
  FILE *maps;
  char line[128];
  uintptr_t previous = 0, initial;
  uintptr_t position = luaD_nativeposition();
  int result = 0;
  if (syscall(SYS_gettid) != getpid()) return 0;
  initial = cast(uintptr_t, getauxval(AT_RANDOM));
  if (initial == 0) return 0;
  maps = fopen("/proc/self/maps", "re");
  if (maps == NULL) return 0;
  while (fgets(line, sizeof(line), maps) != NULL) {
    uintptr_t from, to;
    int valid = sscanf(line, "%" SCNxPTR "-%" SCNxPTR, &from, &to) == 2;
    int mainstack = strstr(line, "[stack]") != NULL;
    if (strchr(line, '\n') == NULL) {
      int c;
      do { c = fgetc(maps); } while (c != '\n' && c != EOF);
    }
    if (!valid)
      continue;
    if (from <= position && position < to) {
      if (from <= initial && initial < to) {
        struct rlimit limit;
        if (mainstack && getrlimit(RLIMIT_STACK, &limit) == 0) {
          uintptr_t low = limit.rlim_cur >= to ? 0 : to - limit.rlim_cur;
          if (low < previous) low = previous;
          if (low < from) from = low;
        }
        *base = from;
        *size = to - from;
        result = 1;
      }
      break;
    }
    previous = to;
  }
  fclose(maps);
  return result;
}
#endif

uintptr_t luaE_initnativestack (void) {
  uintptr_t low = 0;
  size_t size = 0;
#if defined(__linux__)
#if !defined(__GLIBC__)
  if (!mainstackbounds(&low, &size))
#endif
  {
    pthread_attr_t attributes;
    void *base = NULL;
    if (pthread_getattr_np(pthread_self(), &attributes) == 0) {
      int status = pthread_attr_getstack(&attributes, &base, &size);
      pthread_attr_destroy(&attributes);
      if (status == 0)
        low = cast(uintptr_t, base);
      else
        size = 0;
    }
  }
#elif defined(__APPLE__)
  uintptr_t high = cast(uintptr_t, pthread_get_stackaddr_np(pthread_self()));
  size = pthread_get_stacksize_np(pthread_self());
  if (high >= size)
    low = high - size;
  else
    size = 0;
#else
#error Unsupported Luthr Lua native stack platform
#endif
  if (low <= UINTPTR_MAX - size && size > 32768) {
#if defined(__linux__) && defined(__GLIBC__)
    /* Check against the same budget as a default musl worker. */
    if (size > 128 * 1024 && syscall(SYS_gettid) != getpid())
      low += size - 128 * 1024;
#endif
    return low + 32768;
  }
  return UINTPTR_MAX;  /* retry failed discovery on the next outer entry */
}

void luaE_nativestackerror (lua_State *L, NativeStackContext *context,
                            uintptr_t position) {
  if (context->limit == UINTPTR_MAX) {
    if (!completestate(G(L)))
      luaD_throw(L, LUA_ERRMEM);
    luaD_checkstack(L, LUA_MINSTACK);
    setsvalue2s(L, L->top.p, luaS_newliteral(L, "native stack bounds unavailable"));
    L->top.p++;
    luaD_throw(L, LUA_ERRRUN);
  }
  /* A recursive error handler may consume a large C frame between checks.
  ** Leave half the 32 KiB reserve for that frame and the protected unwind.
  ** A first entry on a small caller stack still gets a normal error. */
  if (position <= context->limit - (context->overflow ? 16384 : 24576)) {
    luaD_checkstack(L, LUA_MINSTACK);
    luaD_errerr(L);
  }
  if (!context->overflow) {
    context->overflow = 1;
    luaD_checkstack(L, LUA_MINSTACK);
    luaG_runerror(L, "C stack overflow");
  }
}

/*
** Called when 'getCcalls(L)' larger or equal to LUAI_MAXCCALLS.
** If equal, raises an overflow error. If value is larger than
** LUAI_MAXCCALLS (which means it is handling an overflow) but
** not much larger, does not report an error (to allow overflow
** handling to work).
*/
void luaE_checkcstack (lua_State *L) {
  if (getCcalls(L) == LUAI_MAXCCALLS)
    luaG_runerror(L, "C stack overflow");
  else if (getCcalls(L) >= (LUAI_MAXCCALLS / 10 * 11))
    luaD_errerr(L);  /* error while handling stack error */
}


LUAI_FUNC void luaE_incCstack (lua_State *L) {
  l_uint32 calls = luaE_adjustcalls(L, 1);
  luaD_checknativestack(L);
  if (l_unlikely(calls >= LUAI_MAXCCALLS))
    luaE_checkcstack(L);
}


static void resetCI (lua_State *L) {
  CallInfo *ci = L->ci = &L->base_ci;
  ci->func.p = L->stack.p;
  setnilvalue2s(ci->func.p);  /* 'function' entry for basic 'ci' */
  ci->top.p = ci->func.p + 1 + LUA_MINSTACK;  /* +1 for 'function' entry */
  ci->u.c.k = NULL;
  ci->callstatus = CIST_C;
  L->status = LUA_OK;
  L->errfunc = 0;  /* stack unwind can "throw away" the error function */
}


l_sinline int initialstacksize (lua_State *L, int entries) {
  return entries < BASIC_STACK_SIZE - 1 ? BASIC_STACK_SIZE
                                        : luaD_initialstack(L, entries);
}

l_sinline void installstack (lua_State *L1, StkId stack, int size,
                              int entries, int embedded) {
  L1->stack.p = stack;
  if (!embedded) {
    for (int i = 0; i < size + EXTRA_STACK; i++) setnilvalue2s(stack + i);
    if (size > BASIC_STACK_SIZE) L1->gc_check_pending = 1;
  }
  L1->tbclist.p = L1->stack.p;
  L1->stack_last.p = L1->stack.p + size;
  /* initialize first ci */
  resetCI(L1);
  L1->top.p = L1->stack.p + 1;  /* +1 for 'function' entry */
  if (entries > LUA_MINSTACK) L1->ci->top.p = L1->top.p + entries;
}

l_sinline void stack_init (lua_State *L1, lua_State *L, int entries) {
  int size = initialstacksize(L, entries);
  StkId stack = cast(StkId, luaM_allocstack(L,
                           (size + EXTRA_STACK) * sizeof(StackValue), 1));
  if (l_unlikely(stack == NULL)) luaM_error(L);
  installstack(L1, stack, size, entries, 0);
}


static size_t stackbytes (lua_State *L) {
  if (L->stack.p == NULL || luaE_inlinestack(L, L->stack.p)) return 0;
  return cast_sizet(stacksize(L) + EXTRA_STACK) * sizeof(StackValue);
}


static void freestack (lua_State *owner, lua_State *L) {
  size_t bytes = stackbytes(L);
  if (L->stack.p == NULL)
    return;  /* stack not completely built yet */
  L->ci = &L->base_ci;  /* free the entire 'ci' list */
  while (L->call_blocks != NULL) freecallblock(owner, L);
  lua_assert(L->call_bytes == 0);
  if (bytes != 0) luaM_freemem(owner, L->stack.p, bytes);
}


/*
** Create registry table and its predefined values
*/
static void init_registry (lua_State *L, global_State *g) {
  /* create registry */
  TValue aux;
  Table *registry = luaH_new(L, LUA_RIDX_LAST, 0);
  sethvalue(L, &g->l_registry, registry);
  /* registry[1] = false */
  setbfvalue(&aux);
  luaH_setint(L, registry, 1, &aux);
  /* registry[LUA_RIDX_MAINTHREAD] = L */
  setthvalue(L, &aux, L);
  luaH_setint(L, registry, LUA_RIDX_MAINTHREAD, &aux);
  /* registry[LUA_RIDX_GLOBALS] = new table (table of globals) */
  sethvalue(L, &aux, luaH_new(L, 0, 0));
  luaH_setint(L, registry, LUA_RIDX_GLOBALS, &aux);
  luaH_initrefs(L, registry);
  luaA_share(L, obj2gco(registry));
}


/*
** open parts of the state that may cause memory-allocation errors.
*/
static void f_luaopen (lua_State *L, void *ud) {
  global_State *g = G(L);
  UNUSED(ud);
  stack_init(L, L, 0);  /* init stack */
  init_registry(L, g);
  luaS_init(L);
  luaX_init(L);
  luaT_init(L);
  g->operation_error = luaS_newliteral(L, "cannot close a coroutine with active operations");
  luaC_fix(L, obj2gco(g->operation_error));
  g->gcstp = 0;  /* allow gc */
  setnilvalue(&g->nilvalue);  /* now state is complete */
  luai_userstateopen(L);
}


/* Work from the pointer-aligned gate and frame boundaries so that
** the byte fields after the allocation header do not misalign every
** fixed-size store. Clear the remaining prefix last. */
l_sinline void clearstate (lua_State *L, size_t start, size_t end) {
  while (end - start >= 64) {
    end -= 64;
    memset(cast_charp(L) + end, 0, 64);
  }
  memset(cast_charp(L) + start, 0, end - start);
}


/*
** preinitialize a thread with consistent values without allocating
** any memory (to avoid errors)
*/
l_sinline void preinit_thread (lua_State *L, global_State *g, int dormant,
                               lu_byte storage) {
  /* Preserve the allocation header. The gate has its own initializer,
  ** and the inline frames are initialized when they are linked. */
  clearstate(L, offsetof(lua_State, allowhook), offsetof(lua_State, stack_gate));
  clearstate(L, offsetof(lua_State, stack_gate) + sizeof(L->stack_gate),
             offsetof(lua_State, frames));
  G(L) = g;
  L->allowhook = 1;
  L->status = LUA_OK;
  L->nursery_epoch = NURSERY_TAG;
  L->task_root_capacity = LUA_TASK_INLINE_ROOTS;
  L->task_nursery = LUA_NURSERY_INACTIVE;
  L->stack_storage = storage;
  L->participation.thread = L;
  L->admission = &L->participation;
  L->poll_remaining = 1024;
  if (storage != LUA_STACK_HOST) linkframes(&L->base_ci, L->frames, 2);
  luaX_initgate(&L->stack_gate, dormant);
}


static size_t threadbytes (lua_State *L) {
  return L->stack_storage == LUA_STACK_SEPARATE ? sizeof(LX)
       : luaE_inlinebytes(cast_sizet(luaE_inlinecapacity(L)));
}

lu_mem luaE_threadsize (lua_State *L) {
  lu_mem sz = cast(lu_mem, threadbytes(L)) + L->call_bytes + stackbytes(L)
              + luaC_taskrootbytes(L);
  if (L->strcache != NULL) sz += luaE_cachesize(L->strcache);
  if (L->allocation != NULL) {
    sz += sizeof(*L->allocation);
    if (L->allocation->userdata != NULL) sz += sizeof(*L->allocation->userdata);
  }
  return sz;
}


static void freestrcache (lua_State *L, LuaStringCache *cache) {
  if (cache != NULL) luaM_freemem(L, cache, luaE_cachesize(cache));
}

/* The emergency collector has joined managed owners and bounded readers.
** The enrollment list excludes threads already queued for destruction. */
void luaE_trimstringcaches (lua_State *L) {
  LuaParticipation *part;
  lua_assert(luaW_iscollector(L));
  freestrcache(L, G(L)->host_strings);
  G(L)->host_strings = NULL;
  for (part = G(L)->world.participants; part != NULL; part = part->next) {
    lua_State *thread = part->thread;
    LuaStringCache *cache = thread->strcache;
    thread->strcache = NULL;
    freestrcache(L, cache);
  }
}


static void close_state (lua_State *L, int owns_gate) {
  global_State *g = G(L);
  int i;
  if (owns_gate)
    luaW_stop(L);
  else
    luaC_publish(L);  /* exclusive cleanup of a partially constructed VM */
  if (!completestate(g))  /* closing a partially built state? */
    luaC_freeallobjects(L);  /* just collect its objects */
  else {  /* closing a fully built state */
    LuaWorldScope depth;
    resetCI(L);
    depth = luaW_suspend(L);
    luaD_closeprotected(L, 1, LUA_OK);  /* close all upvalues */
    luaW_restore(L, depth, L->native_depth);
    L->top.p = L->stack.p + 1;  /* empty the stack to run finalizers */
    luaC_freeallobjects(L);  /* collect all objects */
#if defined(LUA_USE_POSIX)
    luaPR_closeall(L);
#endif
    luai_userstateclose(L);
  }
  for (i = 0; i < LUA_STRING_SHARDS; i++)
    luaS_freeindex(L, g->strt[i].index);
  freestack(L, L);
  freestrcache(L, g->host_strings);
  freestrcache(L, L->strcache);
  luaCP_bind(L, NULL);
  luaHS_reclaim(L, LUAHS_DRAIN);
  luaM_reclaimpages(L);
  if (L->allocation->userdata != NULL) luaM_free(L, L->allocation->userdata);
  if (g->host_allocation.userdata != NULL)
    luaM_free(L, g->host_allocation.userdata);
  luaM_destroypools(L);
  lua_assert(gettotalbytes(g) == sizeof(global_State) &&
             getgcbytes(g) == sizeof(global_State) && g->GCretired == 0);
  if (owns_gate) {
    luaW_start(L);
    /* A native call closing the state never returns through its handoff. */
    luaX_endnativevalues(&L->stack_gate);
    lua_unlock(L);
  }
  luaX_checkidlegate(&L->stack_gate);
  luaW_unregister(L);
  luaW_destroy(g);
  luaAL_destroy(&g->allocator);
  (*g->allocator.function)(g->allocator.context, g, sizeof(global_State), 0);
}


static void copyentries (lua_State *L, lua_State *thread, int entries) {
  for (int i = 1; i <= entries; i++) {
    StkId source = L->ci->func.p + i;
    if (iscollectable(s2v(source))) luaC_tracevalue(L, s2v(source));
    setobjs2s(thread, thread->top.p, source);
    thread->top.p++;
  }
}

/* A native coroutine can outlive its creating carrier. Lend the cache
** to the stack itself. Overlapping calls use private pages. */
static void lendhostcache (lua_State *L) {
  global_State *g = G(L);
  void *idle = NULL;
  lua_assert(!L->host_cache && L->strcache == NULL);
  if (__atomic_compare_exchange_n(&g->host_permission, &idle, L, 0,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    /* A stack that already linked its call frames has been reused. */
    lu_byte loan = L->base_ci.next ? LUA_HOST_REUSED : LUA_HOST_INITIAL;
    __atomic_store_n(&L->host_cache, loan, __ATOMIC_RELAXED);
    L->strcache = g->host_strings;
    g->host_strings = NULL;
  }
}

/* A completed coroutine may receive another function and arguments.
** Reborrow on demand without replacing a private cache or interfering
** with a suspended call, callback registration or managed activation. */
void luaE_reborrowhostcache (lua_State *L) {
  lua_assert(luaE_hostinline(L) && !L->host_cache);
  if (L->strcache == NULL && L->ci == &L->base_ci &&
      L->status == LUA_OK && !L->native_depth && !L->resume_active &&
      !L->close_active && !L->reclaiming && L->errorJmp == NULL &&
      L->task_owner == NULL && L->callback_owner == NULL && L->policy == NULL &&
      luaX_execution(L) == NULL && !luaW_iscollector(L))
    lendhostcache(L);
}

/* Inherit creation settings before invoking any configured thread hook. */
l_sinline void inheritthread (lua_State *L, lua_State *thread, int unpublished) {
  if (thread->participation.collector)
    lua_sethook(thread, NULL, 0, 0);
  else {
    lua_Hook hook = gethook(L);
    const LuthrCliInterrupt *interrupt = G(L)->cli_interrupt;
    if (L->policy != NULL) luaCP_bind(thread, L->policy);
    /* Only the interpreter thread should consume its private interrupt. */
    if (interrupt != NULL && hook == interrupt->hook)
      hook = NULL;
    if (unpublished) {
      int mask = gethookmask(L);
      thread->hookmask = hook == NULL ? 0 : cast_byte(mask);
      thread->hook = mask == 0 ? NULL : hook;
      thread->basehookcount = getbasehookcount(L);
      thread->hookcount = cast_uint(thread->basehookcount);
    }
    else lua_sethook(thread, hook, gethookmask(L), getbasehookcount(L));
  }
  memcpy(lua_getextraspace(thread), lua_getextraspace(mainthread(G(L))),
         LUA_EXTRASPACE);
  luai_userstatethread(L, thread);
}

/* The stack gate protects the borrower. A completed host call may still
** have reachable results or a suspended continuation. Transfer only the
** cache, never its live allocations or any stack-relative observations. */
void luaE_returnhostcache (lua_State *L) {
  global_State *g = G(L);
  LuaStringCache *cache = L->strcache;
  lua_assert(L->host_cache && g->host_strings == NULL);
  if (cache != NULL) {
    cache->native_string_epoch = 0;
    cache->chunks[0].epoch = cache->chunks[1].epoch = 0;
    L->strcache = NULL;
    g->host_strings = cache;
  }
  luaE_returnhostpages(L);
}

/* Settle only this borrower's bounded allocations. At a stop, a paired
** entrant can still be wiring stack_peer before managed admission. The
** pair owner publishes both stacks on withdrawal. Listed borrowers
** publish with their shard. */
void luaE_publishhost (lua_State *L) {
  if (__atomic_load_n(&L->publish_previous, __ATOMIC_RELAXED) == NULL) {
    if (luaM_hasdebt(L)) luaM_flushdebt(L);
    luaC_endconstruction(L);
  }
}

/* Admission changes the allocation owner, but the live stack keeps the
** string cache populated while loading its chunk and preparing arguments. */
void luaE_returnhostpages (lua_State *L) {
  lua_assert(L->host_cache);
  luaE_publishhost(L);
  __atomic_store_n(&L->host_cache, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&G(L)->host_permission, NULL, __ATOMIC_RELEASE);
}

static void preparethread (lua_State *L, int entries) {
  luaC_checkGC(L);
  /* Promotion may wait for a weak cutoff. Do it while the parent is the
  ** only stack involved, before reserving the child's unadmitted gate. */
  lua_assert(entries >= 0 && entries <= L->top.p - (L->ci->func.p + 1));
  for (int i = 1; i <= entries; i++) {
    StkId source = L->ci->func.p + i;
    if (iscollectable(s2v(source))) {
      GCObject *object = gcvalue(s2v(source));
      uintptr_t *sharing = luaA_sharing(object);
      /* A previously published argument needs no further graph walk.
      ** Objects without a sharing word may still require promotion. */
      if (sharing == NULL ||
          !(__atomic_load_n(sharing, __ATOMIC_ACQUIRE) & LUA_OBJECT_SHARED))
        luaA_share(L, object);
    }
  }
}

static void exposethread (lua_State *L, lua_State *thread, LuaNativeRoot *anchor) {
  if (anchor != NULL) { setthvalue(L, &anchor->value, thread); }
  else {
    setthvalue2s(L, L->top.p, thread);
    api_incr_top(L);
  }
}

#if defined(LUA_PRIVATE_SPAWN)
/* Finish allocating before publishing any part of the coroutine. Builtin
** allocation can place a small initial value stack in the same backing.
** A collector or an oversized initial frame uses the separate layout. */
static lua_State *newthread (lua_State *L, int collector, int entries,
                             LuaNativeRoot *anchor) {
  int size = collector ? 0 : initialstacksize(L, entries);
  int embedded = size == BASIC_STACK_SIZE &&
                 G(L)->allocator.function == luaAL_builtin;
  LX *storage = cast(LX *, luaM_newobject(L, LUA_TTHREAD,
                           embedded ? luaE_inlinebytes(BASIC_STACK_SIZE) : sizeof(LX)));
  StkId stack = NULL;
  lua_State *thread = &storage->l;
  GCObject *object;
  if (embedded) stack = luaE_managedstack(storage);
  else if (!collector) {
    stack = cast(StkId, luaM_allocstack(L,
                  (size + EXTRA_STACK) * sizeof(StackValue), 1));
    if (l_unlikely(stack == NULL)) {
      luaM_freemem(L, storage, sizeof(LX));
      luaM_error(L);
    }
  }
  thread->tt = LUA_VTHREAD;
  object = obj2gco(thread);
  object->next = NULL;
  luaC_initmark(object, luaC_newmark(G(L)));
  preinit_thread(thread, G(L), entries != 0,
                 embedded ? LUA_STACK_INLINE : LUA_STACK_SEPARATE);
  thread->participation.collector = collector;
  if (!collector) {
    inheritthread(L, thread, 1);
    installstack(thread, stack, size, entries, 0);
    copyentries(L, thread, entries);
  }
  else {
    lua_assert(entries == 0 && anchor == NULL);
    memcpy(lua_getextraspace(thread), lua_getextraspace(mainthread(G(L))),
           LUA_EXTRASPACE);
  }
  luaC_publishobjects(L, object, object);
  if (entries == 0) luaW_register(thread);
  exposethread(L, thread, anchor);
  return thread;
}
#else

typedef struct NewThread {
  lua_State *thread;
  int entries;
} NewThread;

static void buildthread (lua_State *L, void *context) {
  NewThread *build = cast(NewThread *, context);
  lua_State *thread = build->thread;
  if (build->entries == 0) luaW_register(thread);
  inheritthread(L, thread, 0);
  stack_init(thread, L, build->entries);
  copyentries(L, thread, build->entries);
}

/* A configured thread hook sees the child's rooted state and can raise.
** Keep construction protected until its stack is initialized. */
static lua_State *newthread (lua_State *L, int collector, int entries,
                             LuaNativeRoot *anchor) {
  global_State *g = G(L);
  GCObject *o;
  lua_State *L1;
  NewThread build;
  int reservation;
  TStatus status;
  /* create new thread */
  o = luaC_newobjdt(L, LUA_TTHREAD, sizeof(LX), offsetof(LX, l));
  L1 = gco2th(o);
  exposethread(L, L1, anchor);
  preinit_thread(L1, g, entries != 0, LUA_STACK_SEPARATE);
  /* No safepoint has exposed this fresh gate. Retain it while stack allocation
  ** can park the parent, so a concurrent scanner cannot read partial bounds.
  ** The parent supplies participation; the child must not add an active entry
  ** which would prevent collection while its allocator is waiting. */
  reservation = luaX_tryreserve(L1);
  lua_assert(reservation == 1);
  /* Establish the system role and its lifetime pin before registration or
  ** stack allocation can expose this context to a concurrent scanner. */
  L1->participation.collector = collector;
  build.thread = L1;
  build.entries = entries;
  status = luaD_rawrunprotected(L, buildthread, &build);
  if (status != LUA_OK && collector) {
    luaX_checksync(pthread_mutex_lock(&g->world.mutex));
    L1->participation.collector = 0;
    luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  }
  luaX_endreserve(L1, reservation);
  if (status != LUA_OK) luaD_throw(L, status);
  return L1;
}
#endif


lua_State *luaE_newthread (lua_State *L, int collector, int entries) {
  preparethread(L, entries);
  return newthread(L, collector, entries, NULL);
}

lua_State *luaE_spawnthread (lua_State *L, int entries, int linger,
                             LuaNativeRoot *anchor) {
  int reusable = 0;
  lua_State *child;
  preparethread(L, entries);
#if defined(LUA_PRIVATE_SPAWN)
  reusable = L->policy == NULL && !gethookmask(L) && luaSP_defaultpolicy(L);
  if (reusable && entries <= LUA_MINSTACK && luaSC_tryspawn(L, entries, linger))
    return NULL;  /* admitted directly from the processor's cache */
#else
  UNUSED(linger);
#endif
  child = newthread(L, 0, entries, anchor);
  child->private_spawn = reusable;
  return child;
}

/* The caller holds a reservation on a private, completed stack. Preserve
** its GC bookkeeping, and start a fresh invocation with the main extraspace. */
void luaE_resetspawn (lua_State *L, lua_State *thread, int entries) {
  int count = getbasehookcount(L);
  resetCI(thread);
  luaE_setcalls(thread, 0);
  thread->oldpc = 0;
  thread->allowhook = 1;
  thread->poll_remaining = 1024;
  /* The private thread is reserved and has no active hook. Most spawns
  ** inherit the same disabled hook and count as the previous invocation. */
  if (getbasehookcount(thread) != count || gethook(thread) != NULL ||
      gethookmask(thread) != 0)
    lua_sethook(thread, NULL, 0, count);
  else if (thread->hookcount != cast_uint(count))
    resethookcount(thread);
  memcpy(lua_getextraspace(thread), lua_getextraspace(mainthread(G(L))),
         LUA_EXTRASPACE);
  copyentries(L, thread, entries);
}

#if defined(LUA_PRIVATE_SPAWN) && !defined(HARDMEMTESTS) && !defined(HARDSTACKTESTS)
#define LUA_HOST_STACK

/* Complete the infallible part of construction before exposing a gate.
** The parent remains admitted or holds a bounded claim throughout. With
** no user initialization and no second allocation there is no safepoint
** between taking the block and publishing the new stack. Keep
** one copy of the constructor for bounded and refill entries. Align
** its entry independently of the size of the VM dispatch loop. */
static __attribute__((hot, noinline, aligned(128))) lua_State *hostthread (
    lua_State *L, int bounded) {
  global_State *g = G(L);
  LX *storage = luaM_tryhostthread(L, !bounded);
  lua_State *thread;
  if (storage == NULL) return NULL;
  thread = &storage->l;
  thread->tt = LUA_VTHREAD;
  luaC_initmark(obj2gco(thread), luaC_newmark(g));
  thread->next = NULL;
  preinit_thread(thread, g, 0, LUA_STACK_HOST);
  inheritthread(L, thread, 1);
  installstack(thread, luaE_inlinebase(storage), HOST_STACK_SIZE, 0, 1);
  /* A top-level host stack may borrow from the VM's host cache. */
  if (L->errorJmp == NULL) lendhostcache(thread);
  luaW_publishhost(thread);
  /* Both callers already excluded collector ownership. The allocation
  ** prefix belongs to the whole host stack, including its extraspace. */
  lua_assert(!luaW_iscollector(L));
  luaC_linkobjects(L, obj2gco(thread), obj2gco(thread),
                   &(cast(LuaAllocBlock *, storage) - 1)->block.link.object);
  setthvalue2s(L, L->top.p, thread);
  api_incr_top(L);
  return thread;
}

static lua_State *tryhostthread (lua_State *L) {
  NativeStackContext *context = luaE_getnativestackcontext();
  lua_State *thread = NULL;
  /* Appending the child retires top-relative results. The parent's
  ** existing argument slots stay in place. */
  if (context->execution != NULL || context->api_region != NULL ||
      luaX_contextpolicy(context) != NULL ||
      luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED) != NULL ||
      !luaX_tryobserve(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING |
                          LUA_WORLD_ARM_TRACE)) return NULL;
  /* The allocator must secure a publication before taking a local block. */
  if (L->ci == &L->base_ci && L->policy == NULL && !L->reclaiming &&
      !L->native_depth && !L->world_depth && luaC_canallocate(L, 0)) {
    thread = hostthread(L, 1);
  }
  luaX_leavebounded(L);
  return thread;
}
#endif

LUA_API __attribute__((hot)) lua_State *lua_newthread (lua_State *L) {
  lua_State *thread;
#if defined(LUA_HOST_STACK)
  if (L == mainthread(G(L)) && (thread = tryhostthread(L)) != NULL)
    return thread;
#endif
  lua_lock(L);
#if defined(LUA_HOST_STACK)
  if (l_unlikely(luaC_scanready(G(L)))) luaC_pollhostthread(L);
#endif
  preparethread(L, 0);
#if defined(LUA_HOST_STACK)
  if (L == mainthread(G(L)) && L->ci == &L->base_ci && !L->native_depth &&
      luaX_execution(L) == NULL && !luaW_iscollector(L))
    thread = hostthread(L, 0);
  else
#endif
    thread = NULL;
  if (thread == NULL) thread = newthread(L, 0, 0, NULL);
  lua_unlock(L);
  return thread;
}


/* Retirement and reclamation visit the same private allocations. The main
** thread has an embedded allocation cache and is closed separately. */
static void disposethreadextras (lua_State *L, lua_State *thread,
                                 void (*dispose)(lua_State *, void *, size_t)) {
  LuaAllocationCache *cache = thread->allocation;
  size_t roots = luaC_taskrootbytes(thread);
  lua_assert(thread != mainthread(G(L)));
  if (thread->strcache != NULL)
    dispose(L, thread->strcache, luaE_cachesize(thread->strcache));
  if (cache != NULL) {
    if (cache->userdata != NULL)
      dispose(L, cache->userdata, sizeof(*cache->userdata));
    dispose(L, cache, sizeof(*cache));
  }
  if (roots != 0) dispose(L, luaC_taskrootallocation(thread), roots);
}


void luaE_retirethread (lua_State *L, lua_State *thread) {
  LuaCallBlock *block;
  size_t bytes = stackbytes(thread);
  lua_assert(thread->storage_retired == NULL && thread->storage_bytes == 0);
  for (block = thread->call_blocks; block != NULL; block = block->previous)
    luaM_retire_(L, block, callblockbytes(block->count));
  if (bytes != 0) luaM_retire_(L, thread->stack.p, bytes);
  disposethreadextras(L, thread, luaM_retire_);
  luaM_retire_(L, fromstate(thread), threadbytes(thread));
}

void luaE_freethread (lua_State *L, lua_State *L1) {
  LX *l = fromstate(L1);
  lua_assert(L1->native_depth == 0 && L1->world_depth == 0);
  lua_assert(L1->storage_retired == NULL && L1->storage_bytes == 0);
  luaF_dropupvals(L1, 1);
  lua_assert(L1->openupval == NULL);
  luai_userstatefree(L, L1);
  freestack(L, L1);
  disposethreadextras(L, L1, luaM_free_);
  {
    LuaPolicy *policy = L1->policy;
    L1->policy = NULL;
    luaCP_release(L, policy);
  }
  luaX_checkidlegate(&L1->stack_gate);
  lua_assert(L1->participation.previous == NULL);
  luaM_free_(L, l, threadbytes(L1));
}


/* A detached stack has no borrowed storage or linked upvalues. A builtin
** allocator can return its storage without suspending the sweep claim. */
lu_mem luaE_freedetached (lua_State *L, lua_State *thread) {
#if defined(LUA_PRIVATE_SPAWN)
  lua_assert(!luaE_hostinline(thread) && thread->participation.previous == NULL &&
             thread->openupval == NULL && thread->allocation == NULL);
  if (G(L)->allocator.function == luaAL_builtin && thread->policy == NULL) {
    lu_mem bytes = luaE_threadsize(thread);
    luaE_freethread(L, thread);
    return bytes;
  }
#else
  UNUSED(L); UNUSED(thread);
#endif
  return 0;
}


TStatus luaE_resetthread (lua_State *L, TStatus status) {
  resetCI(L);
  if (status == LUA_YIELD)
    status = LUA_OK;
  status = luaD_closeprotected(L, 1, status);
  if (status != LUA_OK)  /* errors? */
    luaD_seterrorobj(L, status, L->stack.p + 1);
  else
    L->top.p = L->stack.p + 1;
  luaD_reallocstack(L, cast_int(L->ci->top.p - L->stack.p), 0);
  return status;
}


LUA_API int lua_closethread (lua_State *L, lua_State *from) {
  TStatus status;
  TString *error = NULL;
  l_uint32 calls = from == NULL ? 0 : getCcalls(from);
  lua_lock(L);
  if (L->callback_active != 0)
    error = L->callback_owner->close_error;
  else if (__atomic_load_n(&L->owned_operations, __ATOMIC_ACQUIRE) != 0 ||
           (L->close_active != 0 && L != from) ||
           (L == from && !luaD_canselfclose(L)))
    error = G(L)->operation_error;
  if (error != NULL) {
    setsvalue2s(L, L->top.p++, error);
    if (L->ci->top.p < L->top.p) L->ci->top.p = L->top.p;
    lua_unlock(L);
    return LUA_ERRRUN;
  }
  L->close_active++;
  if (L == from && L->close_active == 1) luaSC_workerselfclose(L);
  luaE_setcalls(L, calls);
  status = luaE_resetthread(L, L->status);
  L->trim_calls = L->call_blocks != NULL;
  L->close_active--;
  if (L == from)  /* closing itself? */
    luaD_throwbaselevel(L, status);
  lua_unlock(L);
  return APIstatus(status);
}


lua_State *luaE_newstate (lua_Alloc f, void *ud, unsigned seed, size_t budget) {
  int i;
  lua_State *L;
  global_State *g = cast(global_State*,
                       (*f)(ud, NULL, LUA_TTHREAD, sizeof(global_State)));
  if (g == NULL) return NULL;
  memset(g->table_writers, 0, sizeof(g->table_writers));
  if (luaAL_init(&g->allocator, f, ud) != 0) {
    (*f)(ud, g, sizeof(global_State), 0);
    return NULL;
  }
  L = &g->mainth.l;
  L->tt = LUA_VTHREAD;
  g->strcache_epoch = 1;
  g->shrink_strings = 0;
  g->young_work = LUA_YOUNG_SURVIVOR;
  g->native_loop_bytes = 0;
  preinit_thread(L, g, 0, LUA_STACK_SEPARATE);
  L->allocation = &g->main_allocation;
  memset(L->allocation, 0, sizeof(*L->allocation));
  L->allocation->global = g;
  L->allocation->thread = L;
  if (luaW_init(g) != 0) {
    luaX_checkidlegate(&L->stack_gate);
    luaAL_destroy(&g->allocator);
    (*f)(ud, g, sizeof(global_State), 0);
    return NULL;
  }
  L->marked = luaC_newmark(g);
  if (luaM_initpools(L, budget) != 0) {
    luaW_destroy(g);
    luaX_checkidlegate(&L->stack_gate);
    luaAL_destroy(&g->allocator);
    (*f)(ud, g, sizeof(global_State), 0);
    return NULL;
  }
  luaW_register(L);
  g->allgc = obj2gco(L);  /* by now, only object is the main thread */
  L->next = NULL;
  incnny(L);  /* main thread is always non yieldable */
  g->scheduler = NULL;
  g->host_turn = 0;
  g->scheduler_slots = 0;
  g->scheduler_thread_limit = 0;
  g->policy_factory = NULL;
  g->policy_context = NULL;
  memset(&g->host_allocation, 0, sizeof(g->host_allocation));
  g->host_allocation.global = g;
  g->host_allocation.permission = &g->host_permission;
  g->host_permission = NULL;
  memset(g->host_registry, 0, sizeof(g->host_registry));
  g->host_reference.key = 0;
  g->host_strings = NULL;
  g->slot_caches = NULL;
  g->warnf = NULL;
  g->ud_warn = NULL;
  g->seed = seed;
  g->gcstp = GCSTPGC;  /* no GC while building state */
  for (i = 0; i < LUA_STRING_SHARDS; i++) {
    g->strt[i].nuse = 0;
    g->strt[i].index = NULL;
    luaA_initlock(&g->strt[i].access);
  }
  setnilvalue(&g->l_registry);
  g->registry_sequence = 0;
  g->panic = NULL;
  g->managed_hook = NULL;
  g->callbacks = NULL;
  g->pipe_meta = NULL;
  g->channel_meta = NULL;
  g->spawn_processes = NULL;
  memset(g->package_registry, 0, sizeof(g->package_registry));
  memset(g->package_keys, 0, sizeof(g->package_keys));
  memset(g->date_keys, 0, sizeof(g->date_keys));
  memset(g->date_fields, 0, sizeof(g->date_fields));
  memset(g->debug_keys, 0, sizeof(g->debug_keys));
  luaA_initlock(&g->registry_access);
  luaA_initlock(&g->warning_access);
  luaA_initlock(&g->warning_dispatch);
  luaA_initlock(&g->callbacks_access);
  g->tasks = NULL;
  g->host_nurseries = NULL;
  g->task_admission_closed = 0;
  g->cli_interrupt = NULL;
  g->cli_group_active = 0;
  g->cli_exit_requested = 0;
  g->cli_exit_status = 0;
  g->task_vm_closing = 0;
  g->task_stops = 0;
  g->operation_error = NULL;
  g->gcstate = GCSpause;
  g->gckind = KGC_INC;
  g->gc_policy = 0;
  g->gcstopem = 0;
  g->gcemergency = 0;
  g->finobj = g->fixedgc = NULL;
  g->clibs = NULL;
  g->tobefnz = 0;
  g->new_finalizers = g->new_finalizers_tail = NULL;
  g->finalizer_sequence = 0;
  g->tobefnz_tail = NULL;
  g->finalizer_drains = 0;
  g->survival = g->old1 = NULL;
  g->finobjsur = g->finobjold1 = NULL;
  memset(&g->sweep_plan, 0, sizeof(g->sweep_plan));
  g->gray = g->grayagain = NULL;
  g->weak = g->ephemeron = g->allweak = NULL;
  g->GCprivate = 0;
  g->GCused = sizeof(global_State);
  g->GCmarked = 0;
  g->GCstep = 0;
  g->GCretired = 0;
  g->GCmajorlive = sizeof(global_State);
  g->GCmajorminor = 0;
  g->GCcyclelive = sizeof(global_State);
  g->gcstep_pending = 0;
  g->trace_epoch = g->trace_busy = g->trace_advance = 0;
  g->full_trace_epoch = 0;
  g->major_completed = 0;
  g->minor_request = g->minor_completed = 0;
  g->weak_stamp = 0;
  g->trace_weakcutoff = 0;
  memset(&g->trace_plan, 0, sizeof(g->trace_plan));
  g->trace_interrupt = 0;
  g->trace_changes = 0;
  g->trace_retry = 1;
  g->trace_stalls = 0;
  g->trace_ready = 0;
  g->barrier_ready = 0;
  memset(g->barriers, 0, sizeof(g->barriers));
  g->trace_workers = 0;
  g->sweep_workers = 0;
  g->trace_deferred = NULL;
  g->trace_stacks = NULL;
  g->trace_pages = g->trace_page_incoming = NULL;
  setivalue(&g->nilvalue, 0);  /* to signal that state is not yet built */
  setgcparam(g, PAUSE, LUAI_GCPAUSE);
  setgcparam(g, STEPMUL, LUAI_GCMUL);
  setgcparam(g, STEPSIZE, LUAI_GCSTEPSIZE);
  setgcparam(g, MINORMUL, LUAI_GENMINORMUL);
  setgcparam(g, MINORMAJOR, LUAI_MINORMAJOR);
  setgcparam(g, MAJORMINOR, LUAI_MAJORMINOR);
  luaP_init(g);
  g->string_index = NULL;
  for (i=0; i < LUA_NUMTYPES; i++) {
    g->mt[i] = NULL;
    g->metatable_sequence[i] = 0;
    luaA_initlock(&g->metatable_access[i]);
  }
  if (luaD_rawrunprotected(L, f_luaopen, NULL) != LUA_OK) {
    /* memory allocation error: free partial state */
    close_state(L, 0);
    L = NULL;
  }
  return L;
}


LUA_API lua_State *lua_newstate (lua_Alloc f, void *ud, unsigned seed) {
  return luaE_newstate(f, ud, seed, 0);
}


LUA_API void lua_close (lua_State *L) {
  L = mainthread(G(L));  /* only the main thread can be closed */
  luaSP_close(L);
  luaTK_shutdown(G(L));  /* Finalizers cannot start new background work. */
  lua_lock(L);
  lua_assert(G(L)->scheduler == NULL);  /* retire carriers before the VM */
  close_state(L, 1);
}


typedef struct LuaWarningScope {
  struct LuaWarningScope *previous;
  lua_State *thread;
} LuaWarningScope;

void luaE_unwindwarnings (NativeStackContext *context, LuaWarningScope *boundary) {
  while (context->warning_scopes != boundary) {
    LuaWarningScope *scope = context->warning_scopes;
    lua_State *L = scope->thread;
    context->warning_scopes = scope->previous;
    luaA_enddetached(L, &G(L)->warning_dispatch);
  }
}

static lua_WarnFunction getwarning (lua_State *L, void **context) {
  lua_WarnFunction wf;
  LuaObjectScope access;
  luaA_beginlock(L, &G(L)->warning_access, &access);
  wf = G(L)->warnf;
  *context = G(L)->ud_warn;
  luaA_end(L, &access);
  return wf;
}

/* A complete built-in warning holds one dispatch lease. Keep the arguments
** rooted on the stack and sample replacements between fragments. Contenders
** wait outside managed execution, and the protected unwind retires the lease
** if a native sink raises a Lua error. */
static void warnparts (lua_State *L, const char *const *parts, int count,
                       int tocont) {
  void *context;
  LuaExecution *execution;
  NativeStackContext *native;
  LuaWarningScope scope;
  LuaWorldScope depth;
  int i, owned;
  if (getwarning(L, &context) == NULL) return;
  execution = luaX_execution(L);
  luaQ_beginnative(L, execution);
  native = luaE_getnativestackcontext();
  depth = luaW_detach(L);
  owned = luaA_begindetached(L, &G(L)->warning_dispatch);
  if (owned) {
    scope.previous = native->warning_scopes;
    scope.thread = L;
    native->warning_scopes = &scope;
  }
  luaW_attach(L, depth);
  for (i = 0; i < count; ++i) {
    lua_WarnFunction wf = getwarning(L, &context);
    const char *msg = parts != NULL ? parts[i] :
      getstr(tsvalue(s2v(L->ci->func.p + i + 1)));
    depth = luaW_detach(L);
    if (wf != NULL) wf(context, msg, i + 1 == count ? tocont : 1);
    if (i + 1 == count && owned)
      luaE_unwindwarnings(native, scope.previous);
    luaW_attach(L, depth);
  }
  luaQ_endnative(L, execution);
}

void luaE_warning (lua_State *L, const char *msg, int tocont) {
  warnparts(L, &msg, 1, tocont);
}

void luaE_warnstack (lua_State *L, int count) {
  warnparts(L, NULL, count, 0);
}


/*
** Generate a warning from an error message
*/
void luaE_warnerror (lua_State *L, const char *where) {
  TValue *errobj = s2v(L->top.p - 1);  /* error object */
  const char *msg = (ttisstring(errobj))
                  ? getstr(tsvalue(errobj))
                  : "error object is not a string";
  const char *parts[] = {"error in ", where, " (", msg, ")"};
  warnparts(L, parts, 5, 0);
}

