/*
** Per-coroutine stack ownership and VM safepoints.
** See Copyright Notice in lua.h
*/
#ifndef lgate_h
#define lgate_h

#include <pthread.h>
#include "larmvariant.h"
#include "llimits.h"
#include "lexec.h"

struct LuaGateWaiter;

#if defined(__linux__)
LUAI_DDEC(int luaX_membarrier_available);
#define luaX_carriertoken() __builtin_thread_pointer()
#elif defined(__APPLE__) && defined(__aarch64__)
/* XNU publishes the carrier's thread-specific data address here. The gate
** compares that address as an opaque token. */
l_sinline void *luaX_carriertoken (void) {
  uintptr_t token;
  __asm__ volatile ("mrs %0, tpidrro_el0" : "=r" (token));
  return cast(void *, token);
}
#elif defined(__APPLE__)
#define luaX_carriertoken() cast(void *, pthread_self())
#endif

/* Managed reservations carry an aligned owner token. A stack-only
** reservation needs only its flag: it cannot recurse, migrate or park.
** Both modes participate in root rendezvous.
** A managed owner can withdraw admission while retaining the stack.
** WAITING reserves an unowned gate for its FIFO head. DORMANT marks a Lua-created
** coroutine that has never entered the managed rendezvous directory. */
enum {
  LUA_GATE_MANAGED = 1,
  LUA_GATE_WAITING = 2,
  LUA_GATE_STACK = 4,
  LUA_GATE_DORMANT = 8,
  LUA_GATE_ACTIVE = LUA_GATE_MANAGED | LUA_GATE_STACK,
  LUA_GATE_FLAGS = LUA_GATE_ACTIVE | LUA_GATE_WAITING | LUA_GATE_DORMANT
};

enum { LUA_GATE_VALUES = 1, LUA_GATE_SHARED_READ = 2, LUA_GATE_APPEND = 4 };
enum { LUA_NATIVE_ARGUMENTS = 8, LUA_HOST_RESULTS = 2 };
/* Keep the result marker above frame depths and below the ARM argument
** and result tags. A new native claim consumes it in the same store. */
enum { LUA_NATIVE_BUSY = 1, LUA_NATIVE_FRESH_STRING = 2,
       LUA_NATIVE_FRAME_SHIFT = 2, LUA_NATIVE_RESULTS = 1u << 29 };
enum { LUA_ARGUMENT_TAG_SHIFT = 58 };

#if (defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__))) || \
    ((defined(__arm__) || defined(__x86_64__)) && defined(__linux__))
#define LUA_CARRIER_STORAGE 1
#else
#define LUA_CARRIER_STORAGE 0
#endif

#if LUA_CARRIER_STORAGE && (LUA_ARM_VARIANTS || !defined(__arm__)) && \
    !defined(HARDSTACKTESTS)
#define LUA_CARRIER_INTEGER_CALLBACKS 1
#else
#define LUA_CARRIER_INTEGER_CALLBACKS 0
#endif

#if defined(__arm__)
/* The stack size bound leaves this bit above every encoded frame depth. */
#define LUA_NATIVE_RESULT UINT32_C(0x80000000)
#define LUA_NATIVE_ARGUMENT_PAIR UINT32_C(0x40000000)
enum { LUA_NATIVE_PAIR_TAG_SHIFT = 24 };
#define LUA_NATIVE_PAIR_SIGN (UINT32_C(1) << 21)
#define LUA_NATIVE_PAIR_MASK ((LUA_NATIVE_PAIR_SIGN << 1) - 1)
#define LUA_NATIVE_STORAGE_TAG 3u
#endif

#if defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))
#define LUA_NATIVE_RESULT_VIEW 1
#define LUA_NATIVE_STORAGE_TAG (UINT64_C(63) << LUA_ARGUMENT_TAG_SHIFT)
#define LUA_NATIVE_STORAGE_EPOCH_SHIFT 16
typedef uint64_t LuaNativeState;
#else
#define LUA_NATIVE_RESULT_VIEW 0
typedef unsigned LuaNativeState;
#endif

/* A scheduled root publishes its stack reservation and recallable slot in
** one native-width word. ARMhf uses the low bits of aligned owner tokens.
** A zero code means no offer; slots beyond this encoding remain ordinary. */
#if UINTPTR_MAX == UINT32_MAX
typedef uint32_t LuaStackWord;
#define LUA_GATE_OWNER_ALIGNMENT 256
#define LUA_GATE_OFFER_SHIFT 4
#define LUA_GATE_OFFER_MASK (UINT32_C(15) << LUA_GATE_OFFER_SHIFT)
#else
typedef uint64_t LuaStackWord;
#define LUA_GATE_OWNER_ALIGNMENT 16
#define LUA_GATE_OFFER_SHIFT 56
#define LUA_GATE_OFFER_MASK (UINT64_MAX << LUA_GATE_OFFER_SHIFT)
#endif

typedef struct LuaStackGate {
  LuaStackWord word;
  void *native_carrier;  /* published and retired by this native activation */
  LuaNativeState native_state;  /* claim, frame hint, or packed result */
  LuaStackWord values;  /* bounded API scope or idle append carrier */
  uint64_t arguments[LUA_NATIVE_ARGUMENTS];  /* detached argument observations */
  uint64_t results[LUA_HOST_RESULTS];  /* top-relative host observations */
  struct LuaGateWaiter *head;
  struct LuaGateWaiter **tail;
#if defined(__arm__)
  uint64_t result_view;  /* observed only while native_state announces it */
#endif
} LuaStackGate;

l_sinline LUA_ARM_INLINE void *luaX_nativecarrier (const LuaStackGate *gate, int order) {
#if defined(__linux__) || defined(__APPLE__)
  return __atomic_load_n(&gate->native_carrier, order);
#else
  (void)gate;
  (void)order;
  return NULL;
#endif
}

l_sinline LUA_ARM_INLINE int luaX_isnativecarrier (void *carrier) {
#if defined(__linux__)
  return carrier == luaX_carriertoken();
#elif defined(__APPLE__)
  return carrier != NULL && carrier == luaX_carriertoken();
#else
  (void)carrier;
  return 0;
#endif
}

l_sinline struct NativeStackContext *luaX_gateowner (LuaStackWord word) {
  return cast(struct NativeStackContext *,
    cast(uintptr_t, word & ~(LUA_GATE_FLAGS | LUA_GATE_OFFER_MASK)));
}

LUAI_FUNC void luaX_initgate (LuaStackGate *gate, int dormant);
/* Gates own no resources. Verify quiescence before recycling the stack. */
l_sinline void luaX_checkidlegate (const LuaStackGate *gate) {
  lua_assert((gate->word == 0 || gate->word == LUA_GATE_DORMANT) &&
             gate->head == NULL && gate->values == 0 &&
             (gate->native_state == 0 || gate->native_state == LUA_NATIVE_RESULTS) &&
             gate->native_carrier == NULL &&
             gate->arguments[0] == 0 && gate->arguments[1] == 0 &&
             gate->tail == &gate->head);
  UNUSED(gate);
}

LUAI_FUNC void luaX_waitvalues (LuaStackGate *gate);
LUAI_FUNC void luaX_fencenativevalues (void);
LUAI_FUNC void luaX_waitnativevalues (LuaStackGate *gate);
LUAI_FUNC void luaX_clearargumenttail (LuaStackGate *gate);
LUAI_FUNC void luaX_initappend (void);

l_sinline int luaX_nativestorage (LuaNativeState state) {
#if LUA_CARRIER_STORAGE && LUA_NATIVE_RESULT_VIEW
  return (state & LUA_NATIVE_STORAGE_TAG) == LUA_NATIVE_STORAGE_TAG;
#elif LUA_CARRIER_STORAGE
  return state == LUA_NATIVE_STORAGE_TAG;
#else
  UNUSED(state);
  return 0;
#endif
}

l_sinline LUA_ARM_INLINE int luaX_nativebusy (LuaNativeState state) {
#if LUA_NATIVE_RESULT_VIEW
  return state == LUA_NATIVE_BUSY || luaX_nativestorage(state);
#else
  return (state & LUA_NATIVE_BUSY) != 0;
#endif
}

/* Only a stack owner may retire an observation or string proof. Leave a
** speculative carrier claim alone, including one retrying the full gate. */
l_sinline LUA_ARM_INLINE void luaX_clearframeview (LuaStackGate *gate) {
  LuaNativeState view = __atomic_load_n(&gate->native_state, __ATOMIC_RELAXED);
  if (view > LUA_NATIVE_BUSY && !luaX_nativestorage(view))
    __atomic_compare_exchange_n(&gate->native_state, &view, 0, 0,
                                 __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

l_sinline LUA_ARM_INLINE void luaX_setframeview (LuaStackGate *gate,
                                                  unsigned depth) {
  if (depth >= LUA_NATIVE_RESULTS >> LUA_NATIVE_FRAME_SHIFT) depth = 0;
  __atomic_store_n(&gate->native_state, depth << LUA_NATIVE_FRAME_SHIFT,
                   __ATOMIC_RELEASE);
}

l_sinline unsigned luaX_readframeview (const LuaStackGate *gate) {
  LuaNativeState view = __atomic_load_n(&gate->native_state, __ATOMIC_ACQUIRE);
#if defined(__arm__)
  if (view & LUA_NATIVE_ARGUMENT_PAIR) return 3;
#endif
  return view >= LUA_NATIVE_RESULTS ? 0 : cast_uint(view) >> LUA_NATIVE_FRAME_SHIFT;
}

l_sinline LUA_ARM_INLINE void luaX_endnativevalues (LuaStackGate *gate) {
  if (luaX_isnativecarrier(luaX_nativecarrier(gate, __ATOMIC_RELAXED))) {
    lua_assert(!luaX_nativebusy(__atomic_load_n(&gate->native_state,
                                               __ATOMIC_RELAXED)));
    luaX_clearframeview(gate);
    __atomic_store_n(&gate->native_carrier, NULL, __ATOMIC_RELEASE);
  }
}

/* An idle append lease identifies the pinned carrier until it is consumed. */
l_sinline LuaStackWord luaX_appendlease (void) {
#if defined(__linux__)
  uintptr_t carrier = cast(uintptr_t, luaX_carriertoken());
  lua_assert(!(carrier & (LUA_GATE_VALUES | LUA_GATE_SHARED_READ |
                          LUA_GATE_APPEND)));
  return carrier | LUA_GATE_APPEND;
#else
  return 0;
#endif
}

l_sinline LUA_ARM_INLINE void luaX_endappend (LuaStackGate *gate) {
  LuaStackWord values = __atomic_load_n(&gate->values, __ATOMIC_RELAXED);
  if ((values & LUA_GATE_APPEND) && values == luaX_appendlease())
    __atomic_store_n(&gate->values, 0, __ATOMIC_RELEASE);
}

/* A full claim is published before this join. A racing bounded claim must
** observe the full claim or finish before the full owner reads the stack. */
l_sinline LUA_ARM_INLINE int luaX_joinvaluesfenced (LuaStackGate *gate, int fenced) {
  void *carrier = luaX_nativecarrier(gate, __ATOMIC_ACQUIRE);
  if (l_unlikely(carrier != NULL && !luaX_isnativecarrier(carrier))) {
#if defined(__APPLE__)
    /* The carrier and the borrower publish before looking for each other. */
    if (luaX_nativebusy(__atomic_load_n(&gate->native_state, __ATOMIC_SEQ_CST)))
      luaX_waitnativevalues(gate);
#else
    if (!fenced) {
      luaX_fencenativevalues();
      fenced = 1;
    }
    if (luaX_nativebusy(__atomic_load_n(&gate->native_state, __ATOMIC_ACQUIRE)))
      luaX_waitnativevalues(gate);
#endif
  }
  if (l_unlikely(__atomic_load_n(&gate->values, __ATOMIC_SEQ_CST)))
    luaX_waitvalues(gate);
  return fenced;
}

l_sinline LUA_ARM_INLINE void luaX_joinvalues (LuaStackGate *gate) {
  (void)luaX_joinvaluesfenced(gate, 0);
}

LUAI_FUNC void luaX_lockstate (lua_State *L);
LUAI_FUNC void luaX_unlockstate (lua_State *L);
/* After a positive check only publish a wait, install roots and release
** object access before withdrawing. No allocation or reentry in between. */
LUAI_FUNC int luaX_canwithdraw (lua_State *L);
LUAI_FUNC void luaX_withdraw (lua_State *L, LuaWorldScope *scope);
/* A rooted system worker must never park while borrowing managed capacity.
** No Lua/native activation or policy is entered by this payload-only scope. */
LUAI_FUNC int luaX_tryworker (lua_State *L);
/* Public/private API entry can borrow an attached runtime C activation;
** physical state gates themselves remain strictly nonrecursive. */
LUAI_FUNC void luaX_apienter (lua_State *L);
LUAI_FUNC void luaX_apileave (lua_State *L);
/* Complete a call or enter the full API scope and return zero for ordinary
** dispatch. A nonnull status permits a protected call to finish here. */
LUAI_FUNC int luaX_callenter (lua_State *L, int nargs, int nresults,
                              TStatus *status);
/* Nonblocking collector reservation. 0 means busy, 1 is a new reservation,
** and 2 means this execution already owns the target. The collector remains
** admitted on its own state throughout a reservation. */
LUAI_FUNC int luaX_tryreserve (lua_State *target);
LUAI_FUNC int luaX_trytracestack (lua_State *target);
LUAI_FUNC void luaX_endreserve (lua_State *target, int reservation);
LUAI_FUNC void luaX_lockpair (lua_State *first, lua_State *second);
LUAI_FUNC void luaX_unlockpair (lua_State *first, lua_State *second);
/* Keep the execution slot when transferring from a pair to its callee.
** Joining the suspended caller at return never waits on its gate. */
LUAI_FUNC void luaX_transferpair (lua_State *caller, lua_State *callee);
LUAI_FUNC void luaX_releaseparent (lua_State *child);
LUAI_FUNC int luaX_joinpair (lua_State *owner, lua_State *other);
LUAI_FUNC l_uint32 luaX_parentcalls (lua_State *from);
LUAI_FUNC void luaX_checksync (int status);
LUAI_FUNC void luaX_poll (lua_State *L);
/* Caller publishes live stack values before a possible collector handoff.
** This checks ownership requests without consuming a scheduling quantum. */
LUAI_FUNC void luaX_pollrequests (lua_State *L);

#endif
