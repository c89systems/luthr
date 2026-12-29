/*
** Per-coroutine stack ownership and VM safepoints.
** See Copyright Notice in lua.h
*/
#define lgate_c
#define LUA_CORE
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "lprefix.h"

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(__linux__)
#include <linux/membarrier.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include "laccess.h"
#include "lapi.h"
#if defined(__arm__)
#include "lbuiltin.h"
#endif
#include "lcoroscope.h"
#include "ldebug.h"
#include "lgate.h"
#include "ldo.h"
#include "lgc.h"
#include "ljit.h"
#include "lmem.h"
#include "lstate.h"
#include "lstackapi.h"
#include "ltask.h"
#include "ltablestorage.h"
#include "lscheduler.h"

#if LUA_AARCH64_RCPC
#include <asm/hwcap.h>
#endif

#if defined(__linux__) && defined(__aarch64__) && defined(__GNUC__) && \
    !defined(__clang__) && !defined(__gnu_linux__) && !defined(__ARM_FEATURE_ATOMICS)
#include <asm/hwcap.h>

/* libgcc's outlined atomics have an LSE dispatcher. Its Linux initializer
** uses glibc's private getauxval alias and is omitted on musl. The hidden
** flag is local to this ELF image and optional when no helper is linked. */
extern _Bool __aarch64_have_lse_atomics __attribute__((weak, visibility("hidden")));

static void __attribute__((constructor(101))) initoutlinedatomics (void) {
  if (&__aarch64_have_lse_atomics != NULL &&
      (getauxval(AT_HWCAP) & HWCAP_ATOMICS))
    __aarch64_have_lse_atomics = 1;
}
#endif

/* Keep physical TLS private to entry points that resolve it on the current
** carrier. Inlining or IPA could preserve its address across fiber migration. */
static __thread LuaThreadContext thread_context;

#if defined(__linux__)
static pthread_once_t append_once = PTHREAD_ONCE_INIT;
LUAI_DDEF int luaX_membarrier_available;
#if LUA_ARM_VARIANTS
LUAI_DDEF unsigned luaAT_v8;
#elif LUA_AARCH64_RCPC
LUAI_DDEF unsigned luaAT_rcpc;
#endif

static void registerappend (void) {
  int saved = errno;
#if LUA_ARM_VARIANTS
  const char *platform = cast(const char *, getauxval(AT_PLATFORM));
  __atomic_store_n(&luaAT_v8, platform != NULL && strcmp(platform, "v8l") == 0,
                   __ATOMIC_RELAXED);
#endif
#if LUA_AARCH64_RCPC
  __atomic_store_n(&luaAT_rcpc, (getauxval(AT_HWCAP) & HWCAP_LRCPC) != 0,
                   __ATOMIC_RELAXED);
#endif
  luaX_membarrier_available = syscall(SYS_membarrier,
    MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0;
  errno = saved;
}
#endif

void luaX_initappend (void) {
#if defined(__linux__)
  luaX_checksync(pthread_once(&append_once, registerappend));
#endif
}

l_noipa LuaThreadContext *luaE_threadcontext (void) {
  return &thread_context;
}

l_noipa NativeStackContext *luaE_getnativestackcontext (void) {
  return luaE_resolvestack(&thread_context);
}

l_noipa NativeStackContext *luaE_setnativestackcontext (
    NativeStackContext *context) {
  NativeStackContext *previous = thread_context.override;
  if (context != NULL && context->execution == NULL)
    context->host = &thread_context;
  thread_context.override = context;
  return previous;
}

void luaX_checksync (int status) {
  if (status != 0) {
    fprintf(stderr, "Luthr internal synchronization failure: %d\n", status);
    abort();
  }
}

typedef struct LuaGateWaiter {
  struct LuaGateWaiter *next;
} LuaGateWaiter;

_Static_assert(_Alignof(NativeStackContext) > LUA_GATE_FLAGS,
               "stack gate owner tokens must leave space for the flags");
#if UINTPTR_MAX == UINT32_MAX
_Static_assert(_Alignof(NativeStackContext) > (LUA_GATE_FLAGS | LUA_GATE_OFFER_MASK),
               "ARMhf owner tokens must leave space for slot offers");
#endif
_Static_assert(offsetof(LuaThreadContext, native) == 0,
               "host token must point to the beginning of its TLS record");

void luaX_initgate (LuaStackGate *gate, int dormant) {
  unsigned i;
  gate->word = dormant ? LUA_GATE_DORMANT : 0;
  gate->head = NULL;
  gate->tail = &gate->head;
  gate->native_carrier = NULL;
  gate->native_state = 0;
  gate->values = 0;
  for (i = 0; i < LUA_HOST_RESULTS; i++) gate->results[i] = 0;
#if defined(__arm__)
  gate->result_view = 0;
#endif
  for (i = 0; i < LUA_NATIVE_ARGUMENTS; i++) gate->arguments[i] = 0;
}

void __attribute__((cold)) luaX_fencenativevalues (void) {
#if defined(__linux__)
  int saved = errno;
  while (syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) != 0) {
    if (errno != EINTR) luaX_checksync(errno);
  }
  errno = saved;
#else
  /* Only Linux uses a process-wide fence to join a lease. */
  abort();
#endif
}

void __attribute__((cold)) luaX_waitnativevalues (LuaStackGate *gate) {
  while (luaX_nativebusy(__atomic_load_n(&gate->native_state, __ATOMIC_ACQUIRE)))
    sched_yield();
}

/* The full gate joins ordinary readers before admitting this native
** activation. Only the publishing carrier can retire it, after completing
** its last API operation and before releasing the full gate. */
l_sinline LUA_ARM_INLINE void prefernativecarrier (lua_State *L) {
#if defined(__linux__) || defined(__APPLE__)
  if (
#if defined(__linux__)
      luaX_membarrier_available &&
#endif
      __atomic_load_n(&L->stack_gate.native_carrier, __ATOMIC_RELAXED) == NULL)
    __atomic_store_n(&L->stack_gate.native_carrier, luaX_carriertoken(),
                     __ATOMIC_RELEASE);
#else
  (void)L;
#endif
}

void __attribute__((cold)) luaX_waitvalues (LuaStackGate *gate) {
  LuaStackWord values;
  while ((values = __atomic_load_n(&gate->values, __ATOMIC_SEQ_CST)) != 0) {
    if (values & LUA_GATE_APPEND) {
      if (values == luaX_appendlease()) {
        luaX_endappend(gate);
        return;
      }
      /* Our gate or collector request is already published. The lease holder
      ** either sees that request or publishes its active append before we
      ** examine it. An idle native call can remain blocked indefinitely. */
      luaX_fencenativevalues();
      while ((values = __atomic_load_n(&gate->values, __ATOMIC_ACQUIRE)) != 0 &&
             (values & (LUA_GATE_APPEND | LUA_GATE_VALUES)) != LUA_GATE_APPEND)
        sched_yield();
      return;
    }
    sched_yield();
  }
}

void luaX_clearargumenttail (LuaStackGate *gate) {
  unsigned i;
  for (i = 2; i < LUA_NATIVE_ARGUMENTS; i++)
    __atomic_store_n(&gate->arguments[i], 0, __ATOMIC_RELEASE);
}

l_sinline LUA_ARM_INLINE int trygate (LuaStackGate *gate, LuaStackWord *expected,
                       uintptr_t desired, int order) {
  while ((*expected & ~LUA_GATE_OFFER_MASK) == 0) {
    if (__atomic_compare_exchange_n(&gate->word, expected, desired | *expected,
                                     0, order, __ATOMIC_RELAXED)) return 1;
  }
  return 0;
}

static void reserve (lua_State *L, NativeStackContext *context,
                      uintptr_t active) {
  LuaStackGate *gate = &L->stack_gate;
  LuaStackWord expected = 0;
  uintptr_t desired = cast(uintptr_t, context) | active;
  if (!trygate(gate, &expected, desired, __ATOMIC_SEQ_CST)) {
    LuaWorld *world = &G(L)->world;
    LuaGateWaiter wait = {NULL};
    /* Recursive entry is a boundary error. Waiting would deadlock. */
    if (luaX_gateowner(expected) == context) {
      fputs("Luthr recursive coroutine stack gate entry\n", stderr);
      abort();
    }
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    *gate->tail = &wait;
    gate->tail = &wait.next;
    /* Release preserves this bit. Either it sees our registration
    ** and wakes the world queue, or our recheck sees an already free gate. */
    __atomic_fetch_or(&gate->word, LUA_GATE_WAITING, __ATOMIC_SEQ_CST);
    for (;;) {
      LuaStackWord idle = LUA_GATE_WAITING | LUA_GATE_DORMANT | LUA_GATE_OFFER_MASK;
      expected = __atomic_load_n(&gate->word, __ATOMIC_RELAXED);
      if (gate->head == &wait && !(expected & ~idle)) {
        uintptr_t dormant = expected & LUA_GATE_DORMANT;
        LuaStackWord next = (desired & ~(dormant ? active : 0)) |
          (expected & (LUA_GATE_DORMANT | LUA_GATE_OFFER_MASK)) |
          (wait.next != NULL ? LUA_GATE_WAITING : 0);
        if (!__atomic_compare_exchange_n(&gate->word, &expected, next, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
          continue;  /* a slot recall is not a stack owner and need not wake us */
        gate->head = wait.next;
        if (gate->head == NULL) gate->tail = &gate->head;
        if (dormant) {
          /* A stopped collector walks the stable directory without its
          ** mutex. Hold only an inactive gate until enrollment is legal. */
          luaW_enroll(L);
          __atomic_fetch_xor(&gate->word, dormant | active, __ATOMIC_SEQ_CST);
        }
        break;
      }
      luaQ_wait(L, &world->mutex, &world->changed, &world->waiters);
    }
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
  }
  luaX_claimstack(gate);
}

l_noret luaX_badrelease (void) {
  fputs("Luthr coroutine stack gate released without its reservation\n", stderr);
  abort();
}

static void release (lua_State *L, void *token, uintptr_t active) {
  lua_assert(L->world_depth == 0);
  if (l_unlikely(L->wake_head != NULL)) luaSC_flushwakes(L);
  luaX_releasegate(L, cast(uintptr_t, token) | active);
}

l_noipa int luaX_tryreserve (lua_State *target) {
  LuaStackGate *gate = &target->stack_gate;
  LuaThreadContext *thread = &thread_context;
  NativeStackContext *context = luaE_resolvestack(thread);
  LuaStackWord expected = 0;
  uintptr_t owner = cast(uintptr_t, context);
  if (trygate(gate, &expected, owner, __ATOMIC_SEQ_CST)) {
    luaX_claimstack(gate);
    return 1;
  }
  if (expected == LUA_GATE_DORMANT &&
      __atomic_compare_exchange_n(&gate->word, &expected, owner | LUA_GATE_DORMANT,
                                  0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
  return luaX_gateowner(expected) == context ? 2 : 0;
}

/* The FIFO head may still be waiting for a Lua slot. A root snapshot can
** borrow an idle stack without consuming the handoff or its slot offer.
** Race the head's claim atomically. Normal release wakes it if we win. */
int luaX_trytracestack (lua_State *target) {
  LuaStackGate *gate = &target->stack_gate;
  int reservation = luaX_tryreserve(target);
  if (reservation == 0) {
    LuaStackWord word = __atomic_load_n(&gate->word, __ATOMIC_RELAXED);
    if ((word & ~(LUA_GATE_OFFER_MASK | LUA_GATE_DORMANT)) == LUA_GATE_WAITING &&
        __atomic_compare_exchange_n(&gate->word, &word,
            word | cast(uintptr_t, luaQ_ownertoken()), 0,
            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
      luaX_claimstack(gate);
      return 1;
    }
  }
  return reservation;
}

void luaX_endreserve (lua_State *target, int reservation) {
  if (reservation == 1) {
    /* A gate reserved before tentative admission can already be active. */
    LuaStackWord word = __atomic_load_n(&target->stack_gate.word, __ATOMIC_RELAXED);
    release(target, luaQ_ownertoken(), word & LUA_GATE_MANAGED);
  }
}

static void preparecall (lua_State *L, NativeStackContext *context) {
  LuaPolicy *policy = luaX_contextpolicy(context);
  /* A managed operation can store userdata outside the construction
  ** list. Hand the whole batch to shared GC before allowing such a store. */
  if (l_unlikely(L->host_userdata)) luaC_endconstruction(L);
  if (l_unlikely(L->base_ci.next == NULL)) luaE_prepareframes(L);
  if (policy != NULL || L->policy != NULL) {
    LuaExecution *execution = context->execution;
    if (policy == NULL && execution != NULL && execution->empty_policy == G(L))
      luaCP_clear(L);
    else luaCP_apply(L, policy);
  }
}

l_sinline int reclaimstack (lua_State *L, NativeStackContext *context,
                             uintptr_t reservation);

static void lockstate (lua_State *L, NativeStackContext *context) {
  LuaExecution *execution = context->execution;
  /* A native activation can reacquire its offered stack and slot together.
  ** If the offer was recalled or the stack is borrowed, take the ordinary
  ** admission path before accessing either resource. */
  if (execution != NULL && reclaimstack(L, context, 0)) return;
  if (execution != NULL) luaQ_entermanaged(L, execution);
  reserve(L, context, LUA_GATE_MANAGED);
  luaW_enter(L);
}

/* A native activation returns to the same participation record. After
** claiming the gate, only a new epoch or a pending collector request
** requires another admission handshake. */
l_sinline void reenterworld (lua_State *L) {
  LuaWorld *world = &G(L)->world;
  LuaWorldControl control = luaW_control(world);
  if (l_unlikely((control & (LUA_WORLD_REQUESTS | LUA_MARK_ACTIVE)) ||
      __atomic_load_n(&L->admission->storage_epoch, __ATOMIC_RELAXED) !=
        luaW_epochat(world, control)))
    luaW_enter(L);
}

/* A caller with capacity can reclaim a free gate. Publish the claim
** before checking for collector requests, just like any managed entry. */
l_sinline LUA_ARM_INLINE int tryresume (lua_State *L, NativeStackContext *context) {
  LuaStackWord expected = 0;
  if (__atomic_compare_exchange_n(&L->stack_gate.word, &expected,
        cast(uintptr_t, context) | LUA_GATE_MANAGED, 0,
        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
    luaX_claimstack(&L->stack_gate);
    reenterworld(L);
    preparecall(L, context);
    return 1;
  }
  return 0;
}

l_noipa void luaX_lockstate (lua_State *L) {
  LuaThreadContext *thread = &thread_context;
  NativeStackContext *context = luaE_resolvestack(thread);
  LuaExecution *execution = context->execution;
  /* Dispatch has already assigned a slot to an unpinned continuation.
  ** A borrowed stack or queued predecessor still needs ordinary entry. */
  if (execution != NULL && execution->scheduler != NULL &&
      execution->managed_depth == 0 && execution->pin_depth == 0 &&
      execution->native_depth == 0 && execution->allocation_cache != NULL) {
    execution->managed_depth = 1;
    if (tryresume(L, context)) return;
    execution->managed_depth = 0;
  }
  lockstate(L, context);
  preparecall(L, context);
}

l_sinline void publishoffer (lua_State *L, NativeStackContext *context,
                              LuaExecution *execution, LuaScheduledTask *task,
                              LuaStackWord offer) {
  lua_assert(task->stack_offer == 0);
  task->stack_offer = offer;
  execution->allocation_cache = NULL;
  execution->managed_depth = 0;
  luaSC_noteoffer(task->slot);
  luaX_releaseto(L, cast(uintptr_t, context) | LUA_GATE_MANAGED, offer);
  /* A waiter can have scanned before publication. Providers have no
  ** worker watching them on a single slot, so service queued work too. */
  if (__atomic_load_n(&task->scheduler->reentry_waiting, __ATOMIC_SEQ_CST) != 0 ||
      (task->external &&
       (__atomic_load_n(&task->scheduler->ready_slots, __ATOMIC_SEQ_CST) != 0 ||
        (task->scheduler->config.slots > 1 && luaC_workerready(task->scheduler->global)))))
    luaSC_releaseslot(task);
}

static int offerstack (lua_State *L, NativeStackContext *context,
                       LuaExecution *execution) {
  LuaScheduledTask *task;
  if (execution == NULL || execution->scheduler == NULL ||
      execution->managed_depth != 1 || execution->allocation_cache == NULL ||
      execution->native_depth == 0 ||
      (execution->trusted != NULL &&
       execution->native_depth <= execution->trusted->native_depth))
    return 0;
  task = execution->context;
  /* The final unlock retires the provider's lease. Never leave a slot
  ** pointing into the registration once that activation is gone. */
  if (task->root.thread != L || task->slot->stack_offer == 0 ||
      (task->external && !L->callback_active))
    return 0;
  publishoffer(L, context, execution, task, task->slot->stack_offer);
  return 1;
}

static void unlockstate (lua_State *L, NativeStackContext *context, int values,
                         int offer) {
  LuaExecution *execution = context->execution;
  int native = execution != NULL && execution->scheduler != NULL &&
               execution->native_depth != 0;
  if (l_unlikely(L->resume_with_parent)) luaX_releaseparent(L);
  /* Pure value operations cannot create reclamation work. Work inherited
  ** from a collector snapshot remains serviceable by the ordinary workers
  ** and the next allocating/calling API, instead of extending every read. */
  if (!values) {
    if (!L->reclaiming && L->storage_retired != NULL) luaHS_reclaim(L, LUAHS_WITHDRAW);
    if (!L->reclaiming && (luaC_retired(L) != NULL || L->reclaim_pages))
      luaC_reclaim(L);
  }
  if (L->allocation_debt.pending != 0 || L->reclaim_credit != 0 ||
      (!values && L->stack_peer != NULL) ||
      (!native && __atomic_load_n(&L->withdrawn_debt, __ATOMIC_RELAXED) != 0)) {
    if (native) luaM_withdrawdebt(L);
    else luaM_publishdebt(L);
  }
  if (L->object_scopes == NULL && luaC_barriernotice(G(L)))
    luaC_notifybarriers(G(L));
  lua_assert(L->admission == &L->participation);
  if (offer && offerstack(L, context, execution)) return;
  /* Keep participation until all physical gate accesses have finished. A
  ** collector may reclaim this state after the final leave; do not touch it. */
  release(L, context, LUA_GATE_MANAGED);
  if (execution != NULL) luaQ_leavemanaged(execution);
}

void luaX_unlockstate (lua_State *L) {
  unlockstate(L, luaQ_ownertoken(), 0, 0);
}

/* A managed waiter owns its predicate. Withdraw in place only when
** the gate release needs no reclamation, heap transition or scheduler
** admission. Preserve the usual gate and world notifications. */
int luaX_canwithdraw (lua_State *L) {
  NativeStackContext *context = luaX_boundcontext(L);
  LuaExecution *execution;
  if (context == NULL) return 0;
  execution = context->execution;
  if (execution == NULL || execution->scheduler == NULL ||
      execution->native_depth != 0 || execution->managed_depth != 1 ||
      context->api_region == NULL || context->api_region->state != L ||
      __atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE) == context ||
      L->resume_with_parent || L->stack_peer != NULL ||
      L->storage_retired != NULL || luaC_retired(L) != NULL || L->reclaim_pages ||
      L->allocation_debt.pending != 0 || L->reclaim_credit != 0 ||
      __atomic_load_n(&L->withdrawn_debt, __ATOMIC_RELAXED) != 0 ||
      luaC_barriernotice(G(L))) return 0;
  lua_assert(L->admission == &L->participation && L->native_depth != 0);
  return 1;
}

void luaX_withdraw (lua_State *L, LuaWorldScope *scope) {
  NativeStackContext *context = luaX_boundcontext(L);
  LuaExecution *execution = context->execution;
  *scope = (LuaWorldScope){.api_region = context->api_region};
  context->api_region = NULL;
  release(L, context, LUA_GATE_MANAGED);
  /* This is the scheduler's sole managed level, outside a native call.
  ** Leaving it does not surrender the slot. */
  execution->managed_depth = 0;
}

/* Leaving managed execution retains the stack as a root. The owner is
** already in the gate; resolve the current carrier only on reentry. */
LuaWorldScope luaW_detach (lua_State *L) {
  NativeStackContext *context = luaX_boundcontext(L);
  LuaWorldScope scope;
#if defined(LUAI_ASSERT)
  LuaObjectScope *object;
  for (object = L->object_scopes; object != NULL; object = object->previous)
    lua_assert(!object->held);
#endif
  lua_assert(context != NULL && context == luaQ_ownertoken());
  L->native_depth++;
  scope = luaW_ownsheap(L) ? luaW_suspend(L) : (LuaWorldScope){0};
  scope.api_region = context->api_region;
  context->api_region = NULL;
  unlockstate(L, context, 0, 1);
  return scope;
}

LuaWorldScope luaW_detachnative (lua_State *L) {
  if (L->native_depth == 0 && !isLua(L->ci)) prefernativecarrier(L);
  return luaW_detach(L);
}

l_sinline int reclaimstack (lua_State *L, NativeStackContext *context,
                             uintptr_t reservation) {
  LuaExecution *execution = context->execution;
  LuaScheduledTask *task;
  LuaStackWord offer, expected, managed;
  if (execution == NULL || execution->scheduler == NULL ||
      execution->managed_depth != 0 ||
      __atomic_load_n(&execution->scheduler->reentry_waiting,
                      __ATOMIC_ACQUIRE) != 0) return 0;
  task = execution->context;
  offer = task->stack_offer;
  if (offer == 0 || task->root.thread != L) return 0;
  /* A published offer belongs to an already pinned native activation. */
  lua_assert(execution->pin_depth == 0 ||
             pthread_equal(execution->pinned_carrier, pthread_self()));
  expected = offer | reservation;
  if (reservation != 0)
    expected |= __atomic_load_n(&L->stack_gate.word, __ATOMIC_RELAXED) &
                LUA_GATE_WAITING;
  managed = cast(uintptr_t, context) | LUA_GATE_MANAGED |
            (expected & LUA_GATE_WAITING);
  if (!__atomic_compare_exchange_n(&L->stack_gate.word, &expected, managed, 0,
        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return 0;
  luaX_claimstack(&L->stack_gate);
  task->stack_offer = 0;
  execution->allocation_cache = &task->slot->allocation;
  execution->managed_depth = 1;
  reenterworld(L);
  return 1;
}

l_sinline void attachstack (lua_State *L, NativeStackContext *context) {
  lockstate(L, context);
  preparecall(L, context);
}

static void attach (lua_State *L, LuaWorldScope scope,
                    NativeStackContext *context) {
  attachstack(L, context);
  if (scope.collection != 0 || scope.heap != 0 || luaW_ownsheap(L))
    luaW_restore(L, scope, L->native_depth);
  lua_assert(L->native_depth != 0);
  if (--L->native_depth == 0) luaX_endnativevalues(&L->stack_gate);
  context->api_region = scope.api_region;
}

l_noipa void luaW_attach (lua_State *L, LuaWorldScope scope) {
  attach(L, scope, luaE_resolvestack(&thread_context));
}

void luaW_returnnative (lua_State *L, LuaWorldScope scope,
                         NativeStackContext *context) {
  lua_assert(context == luaQ_ownertoken());
  attach(L, scope, context);
  if (context->execution != NULL) luaQ_endnative(L, context->execution);
}

#if !defined(HARDSTACKTESTS)
uint64_t luaW_packargument (const TValue *value) {
  int tag = ttypetag(value);
  switch (tag) {
    case LUA_VUSERDATA: return luaX_packuserdata(uvalue(value));
    case LUA_VLIGHTUSERDATA: return luaX_packpointer(pvalue(value), tag);
    case LUA_VSHRSTR: return luaX_packshort(tsvalue(value));
    case LUA_VLNGSTR: {
      size_t length;
      const char *bytes = getlstr(tsvalue(value), length);
      return luaX_packstring(bytes, length, tag);
    }
    case LUA_VNUMINT: return luaX_packinteger(ivalue(value));
  }
  return LUA_ARGUMENT_TAG(tag);
}

/* Keep the actual values on the traced stack. */
void luaW_publishresults (lua_State *L, int results) {
  if (results > 0) {
    uint64_t top = luaW_packargument(s2v(L->top.p - 1));
    uint64_t second = results > 1 ? luaW_packargument(s2v(L->top.p - 2)) : 0;
    luaX_setresults(&L->stack_gate, top, second);
  }
}

void luaW_publishdynamicarguments (LuaStackGate *gate, StkId arguments,
                                    unsigned dynamic) {
  lua_assert(dynamic != 0 && (dynamic >> LUA_NATIVE_ARGUMENTS) == 0);
  /* A method with literal arguments can leave only its receiver to pack.
  ** Recheck the live slot, including when the same site changes receivers. */
  if ((dynamic & 1u) && ttisfulluserdata(s2v(arguments))) {
    __atomic_store_n(&gate->arguments[0], luaX_packuserdata(uvalue(s2v(arguments))),
                     __ATOMIC_RELEASE);
    if (--dynamic == 0) return;
  }
  do {
    unsigned slot = cast_uint(__builtin_ctz(dynamic));
    __atomic_store_n(&gate->arguments[slot], luaW_packargument(s2v(arguments + slot)),
                     __ATOMIC_RELEASE);
    dynamic &= dynamic - 1;
  } while (dynamic != 0);
}

/* The ordinary stack remains authoritative. Once it is exposed, a pure
** observation can linearize at the read of its packed argument. Clear the
** observations before any owner can change the corresponding stack slots. */
luaAT_entry(, void, luaW_publishnativearguments,
            (lua_State *L, StkId func), (L, func)) {
  StkId args = func + 1;
  ptrdiff_t count = L->top.p - args;
  ptrdiff_t i, limit = count < LUA_NATIVE_ARGUMENTS ? count : LUA_NATIVE_ARGUMENTS;
#if defined(__arm__)
  /* The bounded file writer prepares its arguments under the stack ticket.
  ** Calls that need observations can use the live stack. */
  if (ttislcf(s2v(func)) && fvalue(s2v(func)) == luaB_filewrite) {
    lua_assert(__atomic_load_n(&L->stack_gate.arguments[0], __ATOMIC_RELAXED) == 0);
    return;
  }
#endif
  for (i = 0; i < limit; i++)
    __atomic_store_n(&L->stack_gate.arguments[i], luaW_packargument(s2v(args + i)),
                     __ATOMIC_RELEASE);
}

/* A reusable frame with no inherited heap or API scope can be published
** before dispatch. A worker needs a pinned permit. An external provider
** already owns its native thread for the entire protected callback. */
luaAT_entry(, NativeStackContext *, luaW_trynativeframe,
            (lua_State *L, StkId func, unsigned status), (L, func, status)) {
  NativeStackContext *context = luaX_boundcontext(L);
  LuaExecution *execution = context->execution;
  LuaScheduledTask *task = NULL;
  CallInfo *ci = L->ci->next;
  LuaStackWord offer = 0;
  if (context->api_region != NULL || ci == NULL ||
      L->stack_last.p - L->top.p <= LUA_MINSTACK ||
      L->world_depth != 0 || L->object_scopes != NULL ||
      L->resume_with_parent || (L->native_depth != 0 && execution == NULL))
    return NULL;
  if (execution != NULL) {
    if (execution->scheduler == NULL || execution->managed_depth != 1 ||
        execution->trusted != NULL || execution->allocation_cache == NULL)
      return NULL;
    task = execution->context;
    if (task->root.thread != L || task->native_pending ||
        (offer = task->slot->stack_offer) == 0) return NULL;
    if (task->external) {
      if (execution->native_depth == 0 || !L->callback_active ||
          execution->pin_depth != 0) return NULL;
    }
    else if (L->native_depth != 0 || execution->native_depth != 0 ||
             !__atomic_load_n(&task->native, __ATOMIC_RELAXED)) return NULL;
  }
  if (L->storage_retired != NULL || luaC_retired(L) != NULL ||
      L->reclaim_pages ||
      L->reclaim_credit != 0 || L->stack_peer != NULL ||
      __atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE) == context ||
      (gethookmask(L) & LUA_MASKCALL))
    return NULL;
  lua_assert(context == luaQ_ownertoken());
  if (l_unlikely(luaC_barriernotice(G(L))))
    luaC_notifybarriers(G(L));
  luaD_initframe(L, ci, func, status | CIST_C, L->top.p + LUA_MINSTACK);
  L->private_spawn = 0;
  if (L->top.p == func + 3 && ttistable(s2v(func + 1)) &&
      ttisshrstring(s2v(func + 2)))
    luaX_publishfield(&L->stack_gate, func + 1);
  else luaW_publishnativearguments(L, func);
  if (L->native_depth == 0) prefernativecarrier(L);
  L->native_depth++;
  if (task != NULL) {
    if (L->allocation_debt.pending != 0) luaM_withdrawdebt(L);
    execution->native_depth++;
    publishoffer(L, context, execution, task, offer);
  }
  else {
    /* Entry excluded a stack peer and outstanding reclaim credit. */
    if (L->allocation_debt.pending != 0 ||
        __atomic_load_n(&L->withdrawn_debt, __ATOMIC_RELAXED) != 0)
      luaM_flushdebt(L);
    release(L, context, LUA_GATE_MANAGED);
  }
  return context;
}

luaAT_entry(, void, luaW_finishnativeframe,
            (lua_State *L, NativeStackContext *context), (L, context)) {
  LuaExecution *execution = context->execution;
  lua_assert(context == luaQ_ownertoken());
  if (execution != NULL || !tryresume(L, context)) attachstack(L, context);
  if (__atomic_load_n(&G(L)->world.heap_owner.token, __ATOMIC_ACQUIRE) == context)
    luaW_restore(L, (LuaWorldScope){0}, L->native_depth);
  lua_assert(context->api_region == NULL && L->native_depth != 0);
  if (--L->native_depth == 0) luaX_endnativevalues(&L->stack_gate);
  if (execution != NULL) luaQ_endnative(L, execution);
}
#endif

int luaX_tryworker (lua_State *L) {
  LuaExecution *execution = luaQ_current();
  int reservation;
  lua_assert(L->participation.collector && execution != NULL &&
             execution->managed_depth == 0 && execution->task == NULL);
  luaQ_entermanaged(L, execution);
  reservation = luaX_tryreserve(L);
  if (reservation == 1) {
    if (luaW_tryenter(L)) return 1;
    luaX_endreserve(L, reservation);
  }
  luaQ_leavemanaged(execution);
  return 0;
}

l_sinline void pollattached (lua_State *L, NativeStackContext *context) {
  LuaApiRegion *region = context->api_region;
  global_State *g = G(L);
  LuaStackWord gate = __atomic_load_n(&L->stack_gate.word, __ATOMIC_ACQUIRE);
  uint64_t control;
  if (l_unlikely(region->state != L || luaX_gateowner(gate) != context)) {
    fputs("Luthr API crossed an attached runtime activation\n", stderr);
    abort();
  }
  /* This activation already owns the stack. Only a pending request can
  ** require publication or a handoff before another API operation. */
  control = luaW_control(&g->world);
  if (l_unlikely((gate & LUA_GATE_WAITING) ||
                 (control & (LUA_WORLD_REQUESTS | LUA_MARK_ACTIVE)) ||
                 luaC_barriernotice(g))) {
    luaX_pollrequests(L);
    if (luaW_control(&g->world) & LUA_WORLD_SEAL_NURSERIES)
      luaC_pollseal(L);
  }
}

/* Enter the storage epoch before borrowing any table buffers. A grace
** scan that still sees a stack-only gate covers only older retirements
** than the control word sampled after this promotion. */
static void managestack (lua_State *L, NativeStackContext *context) {
  LuaStackGate *gate = &L->stack_gate;
  /* The caller owns the stack-only gate. Change its mode in one
  ** transaction while preserving any concurrent waiter registration. */
  uintptr_t owner = cast(uintptr_t, context);
  LuaStackWord old = __atomic_fetch_xor(&gate->word, owner | LUA_GATE_ACTIVE,
                                    __ATOMIC_SEQ_CST);
  lua_assert((old & ~(cast(uintptr_t, LUA_GATE_WAITING) | LUA_GATE_OFFER_MASK)) ==
             LUA_GATE_STACK);
  UNUSED(old);
  luaW_enter(L);
}

l_sinline uintptr_t apienter (lua_State *L, NativeStackContext *context) {
  if (context->api_region != NULL) {
    pollattached(L, context);
    return 0;
  }
  lockstate(L, context);
  return cast(uintptr_t, context);
}

l_noipa void luaX_apienter (lua_State *L) {
  uintptr_t owner = apienter(L, luaE_resolvestack(&thread_context));
  if (owner != 0) preparecall(L, cast(NativeStackContext *, owner));
}

static void releaseaftertrace (lua_State *L, uintptr_t reservation) {
  if (luaC_barriernotice(G(L)))
    luaC_notifybarriers(G(L));
  luaX_releasegate(L, reservation);
}

/* Keep the existing stack reservation through a nonblocking slot grant.
** A recall or a queued return can force the ordinary admission path. */
static int promotecall (lua_State *L, NativeStackContext *context) {
  LuaExecution *execution = context->execution;
  if (!reclaimstack(L, context, LUA_GATE_STACK)) {
    if (execution != NULL && !luaQ_tryentermanaged(execution)) return 0;
    managestack(L, context);
  }
  preparecall(L, context);
  return 1;
}

/* A successful scalar probe only changes the result slots of this stack. */
l_sinline const Proto *scalarcallee (lua_State *L, int nargs, int nresults,
                                      StkId *func) {
  const Proto *p;
  api_checkpop(L, nargs + 1);
  *func = L->top.p - (nargs + 1);
  if (!ttisLclosure(s2v(*func))) return NULL;
  p = clLvalue(s2v(*func))->p;
  if (p->scalar_ticks == 0) return NULL;
  api_check(L, L->status == LUA_OK, "cannot do calls on non-normal thread");
  api_checkresults(L, nargs, nresults);
  UNUSED(nresults);
  return p;
}

enum { LUA_REENTRY_SCALAR = 1, LUA_REENTRY_INTEGER };

l_sinline LUA_ARM_INLINE int trydetachedscalar (lua_State *L, StkId func, const Proto *p,
    int nargs, int nresults, NativeStackContext *context) {
  unsigned mode = LUA_REENTRY_SCALAR;
#if LUA_CARRIER_INTEGER_CALLBACKS
  if (nargs == 1 && nresults == 1 && p->scalar_scale != 0 &&
      ttisinteger(s2v(func + 1)) && context->execution == NULL &&
      L->policy == NULL && luaX_contextpolicy(context) == NULL &&
      luaX_isnativecarrier(luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED)))
    mode = LUA_REENTRY_INTEGER;
#endif
  if (!luaD_tryscalarcall(L, func, p, nargs, nresults, context)) return 0;
  adjustresults(L, nresults);
  context->scalar_reentry = cast_byte(mode);
  return 1;
}

luaAT_entry(static __attribute__((noinline)), int, enterothercall,
    (lua_State *L, NativeStackContext *context, int nargs, int nresults, int bounded),
    (L, context, nargs, nresults, bounded)) {
  LuaExecution *execution = context->execution;
  uintptr_t owner;
  if (context->api_region != NULL) {
    StkId func;
    const Proto *p;
    pollattached(L, context);
    p = scalarcallee(L, nargs, nresults, &func);
    if (p != NULL && luaD_tryscalarcall(L, func, p, nargs, nresults, context)) {
      adjustresults(L, nresults);
      return 1;
    }
    return 0;
  }
  if (execution == NULL || execution->native_depth != 0) {
    int probed = 0;
    LuaStackWord expected;
    /* Reuse the existing ticket for a scalar callee. On ordinary unprotected
    ** entry, spend a bounded ticket only after a previous scalar success. */
    if (bounded || context->scalar_reentry) {
      if (bounded ? !luaC_tracing(L) : luaX_tryobserve(L, LUA_MARK_ACTIVE)) {
        StkId func;
        const Proto *p = scalarcallee(L, nargs, nresults, &func);
        bounded = 1;
        if (p != NULL) {
          luaX_invalidatearguments(&L->stack_gate);
          if (trydetachedscalar(L, func, p, nargs, nresults, context)) {
            luaX_leavebounded(L);
            return 1;
          }
        }
        probed = 1;
      }
      context->scalar_reentry = 0;
    }
    /* Stack-only reservations do not delay trace arming. Promote before
    ** executing anything that needs a managed slot or table storage. */
    expected = __atomic_load_n(&L->stack_gate.word, __ATOMIC_RELAXED);
    if (trygate(&L->stack_gate, &expected, LUA_GATE_STACK, __ATOMIC_SEQ_CST)) {
      int traced = 0;
      if (bounded) {
        /* Advertise the full claim before retiring our bounded ticket. */
        luaX_invalidatearguments(&L->stack_gate);
        luaX_leavebounded(L);
      }
      else luaX_claimstack(&L->stack_gate);
      if (l_likely(!luaW_stopped(&G(L)->world))) {
        StkId func;
        const Proto *p = probed ? NULL : scalarcallee(L, nargs, nresults, &func);
        if (p != NULL) {
          traced = luaC_tracing(L);
          if (l_unlikely(traced)) luaC_checksnapshot(L);
          if (trydetachedscalar(L, func, p, nargs, nresults, context)) {
            if (l_unlikely(traced)) releaseaftertrace(L, LUA_GATE_STACK);
            else luaX_releasegate(L, LUA_GATE_STACK);
            return 1;
          }
        }
        if (promotecall(L, context)) return 0;
      }
      if (l_unlikely(traced)) releaseaftertrace(L, LUA_GATE_STACK);
      else luaX_releasegate(L, LUA_GATE_STACK);
    }
    else if (bounded) luaX_leavebounded(L);  /* a competing owner joins it */
  }
  owner = apienter(L, context);
  if (owner != 0) preparecall(L, cast(NativeStackContext *, owner));
  return 0;
}

#if !defined(__x86_64__) && !defined(HARDSTACKTESTS)
/* Prepare the detached callback on the managed miss. Lua-to-Lua calls
** continue through the interpreter's ordinary specialized dispatch. */
static void warmcallback (lua_State *L, int nargs, NativeStackContext *context) {
  const TValue *function;
  Proto *p;
  LuaLoopSite *site;
  api_checkpop(L, nargs + 1);
  function = s2v(L->top.p - (nargs + 1));
  if (!ttisLclosure(function)) return;
  p = clLvalue(function)->p;
  site = p->nativecall;
  if (site == NULL || nargs < p->numparams || L->poll_remaining <= site->words ||
      gethookmask(L) || L->policy != NULL || luaTK_hasstops(L) || luaC_tracing(L))
    return;
  if (luaJ_prepare(L, p, site) != 0) {
    context->compiled_reentry = 1;
#if LUA_CARRIER_STORAGE
    context->compiled_reentry |= site->flags & LUA_CALL_READS_STORAGE;
#endif
  }
}
#endif

#if LUA_CARRIER_INTEGER_CALLBACKS
l_sinline LUA_ARM_INLINE int tryinteger (lua_State *L, NativeStackContext *context,
                                         int protectedcall) {
  LuaExecution *execution = context->execution;
  /* A validated integer return cannot throw. Include protected calls
  ** after a scalar success, leaving other protected calls on their
  ** normal path. A miss preserves the original protection mode. */
  if (context->api_region == NULL && !context->compiled_reentry &&
      (execution != NULL ? execution->native_depth && !execution->managed_depth &&
                           (!protectedcall || context->scalar_reentry) :
                           context->scalar_reentry == LUA_REENTRY_INTEGER)) {
    if (luaD_tryintegercallback(L, context)) return 1;
    if (execution == NULL) context->scalar_reentry = LUA_REENTRY_SCALAR;
  }
  return 0;
}
#endif

#if !defined(HARDSTACKTESTS)
l_sinline int cantrynativepcall (LuaExecution *execution) {
  return execution == NULL || (execution->managed_depth == 0 &&
         execution->scheduler != NULL && execution->trusted == NULL);
}
#endif

luaAT_entry(l_noipa, int, luaX_callenter,
            (lua_State *L, int nargs, int nresults, TStatus *status),
            (L, nargs, nresults, status)) {
  NativeStackContext *context = luaE_resolvestack(&thread_context);
  int completed, bounded = 0;
  if (status != NULL) *status = LUA_OK;
#if !defined(HARDSTACKTESTS)
  LuaExecution *execution = context->execution;
#if LUA_CARRIER_INTEGER_CALLBACKS
  /* Unprotected calls already tried this at lua_callk entry. */
  if (status != NULL && nargs == 1 && nresults == 1 &&
      tryinteger(L, context, 1)) return 1;
#endif
  if (context->api_region == NULL &&
      (execution == NULL || execution->native_depth != 0)) {
    /* For a regular call, claim the offered slot and enter the world in
    ** one step. A missed claim still gets the ordinary scalar probe. */
    if (execution != NULL && status == NULL && !context->compiled_reentry &&
        !context->scalar_reentry && reclaimstack(L, context, 0)) {
      preparecall(L, context);
      return 0;
    }
    if (context->compiled_reentry) {
      unsigned requests = LUA_MARK_ACTIVE | LUA_MARK_ARMING | LUA_WORLD_ARM_TRACE;
      unsigned entry = 0;
#if LUA_CARRIER_STORAGE
      if (context->compiled_reentry & LUA_CALL_READS_STORAGE) {
        void *carrier = luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED);
        if (luaX_isnativecarrier(carrier)) {
          /* A fresh string needs its ordinary observation before reuse. */
          if (__atomic_load_n(&L->stack_gate.native_state, __ATOMIC_RELAXED) !=
                LUA_NATIVE_FRESH_STRING &&
              luaX_claimcarrierstorage(L, requests))
            entry = LUA_CALL_NATIVE_STORAGE;
        }
        else if (carrier == NULL && luaX_trysharedaccess(L, requests))
          entry = LUA_CALL_STORAGE_CLAIM;
      }
#endif
      if (entry == 0) {
        LuaNativeState previous;
        if (luaX_tryobservation(L, requests, &previous))
          entry = previous == LUA_NATIVE_FRESH_STRING ? 1 | LUA_NATIVE_FRESH_STRING : 1;
      }
      bounded = entry != 0;
      /* A protected C trampoline can call the compiled Lua body again.
      ** Give it the existing observation and keep the Lua reentry hint. */
      if (bounded && status != NULL &&
          !(entry & (LUA_CALL_NATIVE_STORAGE | LUA_CALL_STORAGE_CLAIM)) &&
          cantrynativepcall(execution) &&
          luaD_trynativepcall(L, context, nargs, nresults, status))
        return 1;
      if (bounded && luaD_trycompiledstack(L, context, nargs, nresults, entry, status))
        return 1;
#if LUA_CARRIER_STORAGE
      if (entry & LUA_CALL_NATIVE_STORAGE) {
        luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
        bounded = 0;
      }
      else if (entry & LUA_CALL_STORAGE_CLAIM) {
        luaX_leavesharedread(L);
        bounded = 0;
      }
#endif
      context->compiled_reentry = 0;
      if (bounded && status != NULL) {
        luaX_leavebounded(L);
        bounded = 0;
      }
    }
    /* A protected trampoline can itself have set the scalar reentry hint. */
    if (status != NULL && cantrynativepcall(execution)) {
      if (execution == NULL &&
          luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED) == NULL) {
        int result = luaD_tryreadcall(L, context, nargs, nresults, NULL);
        if (result > 0) return 1;
        if (result == LUA_READ_FIELDS) {
          *status = luaD_pcallfields(L, context, nresults);
          return 1;
        }
        /* A Lua closure without a read or scalar plan needs the VM.
        ** Skip probing for a native trampoline and a scalar body. The
        ** protected caller reloads the actual callee under the gate. */
        if (result == LUA_READ_MANAGED) {
          attachstack(L, context);
          return 0;
        }
      }
      bounded = luaX_tryobserve(L, 0);
      if (bounded && luaD_trynativepcall(L, context, nargs, nresults, status))
        return 1;
    }
  }
#endif
  completed = enterothercall(L, context, nargs, nresults, bounded);
#if !defined(__x86_64__) && !defined(HARDSTACKTESTS)
  if (!completed && context->api_region == NULL &&
      !isLua(L->ci))
    warmcallback(L, nargs, context);
#endif
  return completed;
}

LUA_API LUA_SCALAR_ENTRY void lua_callk (lua_State *L, int nargs, int nresults,
                                         lua_KContext ctx, lua_KFunction k) {
  if (k != NULL) {
    luaA_callk(L, nargs, nresults, ctx, k);
    return;
  }
#if LUA_CARRIER_INTEGER_CALLBACKS
  if (nargs == 1 && nresults == 1 &&
      tryinteger(L, luaE_resolvestack(&thread_context), 0)) return;
#endif
  if (!luaX_callenter(L, nargs, nresults, NULL))
    luaA_callk(L, nargs, nresults, 0, NULL);
}

void luaX_apileave (lua_State *L) {
  NativeStackContext *context = luaX_boundcontext(L);
  lua_assert(context != NULL && context == luaQ_ownertoken());
  /* A full API call returning to opaque C can offer the stack and slot
  ** together, just like the outer native call. */
  if (context->api_region == NULL) unlockstate(L, context, 0, 1);
}

l_noipa uintptr_t luaX_valueenterslow (lua_State *L, int reserved) {
  if (reserved) {
    if (l_likely(!luaW_stopped(&G(L)->world))) {
      if (luaC_tracing(L)) {
        luaC_checksnapshot(L);
        return LUA_VALUE_STACK | LUA_VALUE_TRACING;
      }
      return LUA_VALUE_STACK;
    }
    luaX_releasegate(L, LUA_GATE_STACK);
  }
  return apienter(L, luaE_resolvestack(&thread_context));
}

uintptr_t luaX_reservevalues (lua_State *L) {
  return luaX_valueenter(L, 1);
}

void luaX_releasevalues (lua_State *L, uintptr_t owner) {
  luaX_valueleave(L, owner);
}

void luaX_valueleaveslow (lua_State *L, uintptr_t owner) {
  if (owner & LUA_VALUE_STACK) {
    lua_assert(owner == (LUA_VALUE_STACK | LUA_VALUE_TRACING));
    releaseaftertrace(L, LUA_GATE_STACK);
  }
  else unlockstate(L, cast(NativeStackContext *, owner), 1, 1);
}

l_noipa int luaX_valuecall (lua_State *L, uintptr_t owner) {
  if (luaX_boundedowner(owner)) {
    luaX_leaveboundedvalue(L, owner);
    return 0;
  }
  if (owner & LUA_VALUE_STACK) {
    LuaThreadContext *thread = &thread_context;
    NativeStackContext *context = luaE_resolvestack(thread);
    if (context->execution != NULL) {
      luaX_valueleave(L, owner);
      return 0;
    }
    managestack(L, context);
  }
  if (owner != 0) preparecall(L, luaX_boundcontext(L));
  return 1;
}

/* Reserve both stacks before joining managed execution. A blocked reservation
** must not count as a mutator or prevent the other owner from collecting.
** No managed stack/CI pointer is borrowed until both reservations are ready. */
l_noipa void luaX_lockpair (lua_State *first, lua_State *second) {
  LuaThreadContext *thread = &thread_context;
  NativeStackContext *context = luaE_resolvestack(thread);
  LuaExecution *execution = context->execution;
  luaQ_entermanaged(first, execution);
  if (cast(uintptr_t, first) > cast(uintptr_t, second)) {
    lua_State *swap = first;
    first = second;
    second = swap;
  }
  /* Never publish participation while waiting for the second gate. A
  ** collector holding it must be able to complete its rendezvous. */
  reserve(first, context, 0);
  if (second != first) reserve(second, context, 0);
  lua_assert(first->admission == &first->participation &&
             second->admission == &second->participation);
  lua_assert(first->stack_peer == NULL && second->stack_peer == NULL);
  if (second != first) {
    first->stack_peer = second;
    second->stack_peer = first;
  }
  second->admission = &first->participation;
  luaW_activate(first);
  luaW_enter(first);
  if (second != first) luaC_checksnapshot(second);
  preparecall(first, context);
  if (second != first) preparecall(second, context);
}

void luaX_unlockpair (lua_State *first, lua_State *second) {
  lua_State *active = first->admission->thread;
  lua_State *other = active == first ? second : first;
  LuaExecution *execution = luaX_execution(first);
  void *token = luaQ_ownertoken();
  luaM_publishdebt(active);
  first->stack_peer = second->stack_peer = NULL;
  other->admission = &other->participation;
  if (other != active) release(other, token, 0);
  release(active, token, LUA_GATE_MANAGED);
  luaQ_leavemanaged(execution);
}

void luaX_transferpair (lua_State *caller, lua_State *callee) {
  lua_State *active = caller->admission->thread;
  NativeStackContext *context = luaX_boundcontext(active);
  lua_assert(caller->stack_peer == callee && callee->stack_peer == caller);
  luaM_publishdebt(active);
  caller->stack_peer = callee->stack_peer = NULL;
  caller->admission = &caller->participation;
  callee->admission = &callee->participation;
  if (active == callee)
    release(caller, context, 0);
  else {
    /* Advertise the new mutator before withdrawing the old one. Entry
    ** rechecks any collector request which raced this handoff. */
    luaW_activate(callee);
    release(caller, context, LUA_GATE_MANAGED);
    luaW_enter(callee);
  }
}

void luaX_releaseparent (lua_State *child) {
  lua_State *parent = child->stack_peer;
  LuaCoroutineScope *scope;
  lua_assert(child->resume_with_parent && parent != NULL &&
             child->admission == &parent->participation);
  child->resume_with_parent = 0;
  scope = __atomic_load_n(&child->operation, __ATOMIC_RELAXED);
  if (scope != NULL) luaO_publish(scope);
  luaX_transferpair(parent, child);
}

int luaX_joinpair (lua_State *owner, lua_State *other) {
  NativeStackContext *context = luaX_boundcontext(owner);
  LuaStackWord expected = 0;
  LuaStackGate *gate = &other->stack_gate;
  lua_assert(owner != other && owner->admission == &owner->participation &&
             owner->stack_peer == NULL);
  if (l_unlikely(owner->wake_head != NULL)) luaSC_flushwakes(owner);
  /* The suspended caller is enrolled. Never wait in reverse gate order. */
  if (!trygate(gate, &expected, cast(uintptr_t, context), __ATOMIC_SEQ_CST)) {
    LuaWorld *world = &G(owner)->world;
    int joined;
    if (expected != LUA_GATE_DORMANT) return 0;
    /* A first resume can enroll the child without withdrawing the caller.
    ** Never wait for a stop here: the caller still owns an active gate. */
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    joined = !luaW_stopped(world) &&
      __atomic_compare_exchange_n(&gate->word, &expected, cast(uintptr_t, context),
                                  0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
    if (joined) luaW_enroll(other);
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
    if (!joined) return 0;
  }
  luaX_claimstack(gate);
  lua_assert(other->admission == &other->participation && other->stack_peer == NULL);
  owner->stack_peer = other;
  other->stack_peer = owner;
  other->admission = &owner->participation;
  luaC_checksnapshot(other);
  preparecall(other, context);
  return 1;
}

l_uint32 luaX_parentcalls (lua_State *from) {
  l_uint32 calls = 0;
  if (from != NULL) {
    LuaStackGate *gate = &from->stack_gate;
    /* Every depth writer owns this ticket or joins it under the gate.
    ** On an idle stack the count is independent of stack slots, roots
    ** and heap storage, even while the collector takes a snapshot.
    ** Preserve ordinary observation rules for a native activation. */
    if (luaX_claimvalues(gate, LUA_GATE_VALUES)) {
      int idle = __atomic_load_n(&gate->word, __ATOMIC_SEQ_CST) == 0 &&
        luaX_nativecarrier(gate, __ATOMIC_ACQUIRE) == NULL;
      if (idle || luaX_boundedready(from, 0, NULL)) {
        calls = getCcalls(from);
        luaX_leavebounded(from);
        return calls;
      }
      luaX_leavebounded(from);
    }
    luaX_lockstate(from);
    calls = getCcalls(from);
    luaX_unlockstate(from);
  }
  return calls;
}

luaAT_entry(, void, luaX_pollrequests, (lua_State *L), (L)) {
  uint64_t control;
  if (L->object_scopes == NULL && luaC_barriernotice(G(L)))
    luaC_notifybarriers(G(L));
  control = luaW_control(&G(L)->world);
  if ((control & LUA_WORLD_STOPPED) ||
      (__atomic_load_n(&L->stack_gate.word, __ATOMIC_ACQUIRE) &
        LUA_GATE_WAITING) != 0) {
    /* A real request publishes roots and hands off ownership. The successful
    ** no-request path above reads request words without a gate transaction. */
    L->native_depth++;
    luaX_unlockstate(L);
    luaX_lockstate(L);
    L->native_depth--;
  }
  else {
    if (l_unlikely(control & LUA_WORLD_ARM_TRACE)) luaW_acktrace(L);
    if (l_unlikely(luaC_scanready(G(L)) &&
        __atomic_load_n(&L->trace_snapshot, __ATOMIC_ACQUIRE) !=
          luaC_traceepoch(G(L)))) luaC_checksnapshot(L);
  }
}

void luaX_poll (lua_State *L) {
  if (l_unlikely(L->wake_head != NULL)) luaSC_flushwakes(L);
  else if (l_unlikely(L->wake_burst != 0)) L->wake_burst = 0;
  if (l_unlikely(L->resume_with_parent)) luaX_releaseparent(L);
  if (l_unlikely(luaW_control(&G(L)->world) & LUA_WORLD_SEAL_NURSERIES))
    luaC_pollseal(L);
  luaHS_quiescent(L);
  luaHS_reclaim(L, LUAHS_ASSIST);
  luaQ_poll(L);
  luaC_trimstack(L);
  /* Internal poll handlers execute as managed VM code, with stack ownership.
  ** They are not ordinary C bindings and do not detach automatically. */
  if (L->state_poll != NULL)
    L->state_poll(L, L->state_poll_context);
  luaX_pollrequests(L);
  /* Complete the existing task handoff before requesting a GC phase change. */
  if (luaC_tracing(L)) luaC_polltrace(L);
  else if (luaC_sweeping(L)) luaC_pollsweep(L);
  else if (L->gc_check_pending) {
    L->gc_check_pending = 0;
    luaC_checkGC(L);
  }
  luaTK_checkstop(L);
  luaCP_checklimit(L);
  /* A promotion closes only the current cohort. Retry after a Lua poll
  ** amortizes repeated escapes without disabling private allocation for
  ** the rest of a long-running task. */
  if (l_unlikely(L->task_nursery == LUA_NURSERY_SEALED) &&
      L->task_owner != NULL && L->native_depth == 0 && isLua(L->ci)) {
    lua_assert(!luaC_hastaskheap(L));
    L->task_nursery = LUA_NURSERY_OPEN;
  }
}
