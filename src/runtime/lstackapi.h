/*
** Stack ownership for value-only C API operations. See lua.h for license.
*/
#ifndef lstackapi_h
#define lstackapi_h

#include "lgc.h"

LUAI_FUNC l_noret luaX_badrelease (void);

l_sinline LUA_ARM_INLINE void luaX_releaseto (lua_State *L, uintptr_t reservation,
                               LuaStackWord offer) {
  global_State *g = G(L);
  uintptr_t stack = cast(uintptr_t, L);
  int managed = (reservation & LUA_GATE_MANAGED) != 0;
  uint64_t armed = managed ? L->participation.trace_armed : 0;
  uint64_t control;
  unsigned requests;
  /* Preserve waiter registration and any independent slot offer. Withdrawal
  ** into a new offer starts with an exclusive slot. */
  LuaStackWord previous = __atomic_fetch_sub(&L->stack_gate.word, reservation - offer,
                                          __ATOMIC_SEQ_CST);
  if (l_unlikely((previous & ~(cast(uintptr_t, LUA_GATE_WAITING | LUA_GATE_DORMANT) |
                               LUA_GATE_OFFER_MASK)) != reservation))
    luaX_badrelease();
  lua_assert(offer == 0 || !(previous & LUA_GATE_OFFER_MASK));
  control = luaW_control(&g->world);
  requests = LUA_WORLD_STOPPED | LUA_WORLD_STACK_ROOTS | LUA_WORLD_SEAL_NURSERIES;
  if (!(reservation & LUA_GATE_STACK)) requests |= LUA_WORLD_STORAGE_WAIT;
  /* Only a managed reservation with old allocation debt can hold up an arm. */
  if (l_unlikely((previous & LUA_GATE_WAITING) ||
                 (control & requests) ||
                 ((control & LUA_WORLD_ARM_TRACE) && managed &&
                  armed != luaW_armepoch(&g->world))))
    luaW_leave(g, stack, previous & LUA_GATE_FLAGS, control);
}

l_sinline LUA_ARM_INLINE void luaX_releasegate (lua_State *L, uintptr_t reservation) {
  luaX_releaseto(L, reservation, 0);
}

/* A stack-only token carries the obligations of this admission. */
enum {
  LUA_VALUE_STACK = 1, LUA_VALUE_TRACING = 2, LUA_VALUE_BOUNDED = 4,
  LUA_VALUE_NATIVE = 8
};

l_sinline int luaX_boundedowner (uintptr_t owner) {
  return (owner & (LUA_VALUE_BOUNDED | LUA_VALUE_NATIVE)) != 0;
}

LUAI_FUNC uintptr_t luaX_valueenterslow (lua_State *L, int reserved);
LUAI_FUNC void luaX_valueleaveslow (lua_State *L, uintptr_t owner);
LUAI_FUNC uintptr_t luaX_reservevalues (lua_State *L);
LUAI_FUNC void luaX_releasevalues (lua_State *L, uintptr_t owner);

/* The high six bits contain the Lua variant tag plus one. The remaining
** bits hold a string address and length, an inline integer or a userdata
** address. Zero is unavailable. Borrowers still need a live stack value. */
enum { LUA_ARGUMENT_LENGTH_SHIFT = 48 };

#define LUA_ARGUMENT_TAG(tag) (cast(uint64_t, (tag) + 1) << LUA_ARGUMENT_TAG_SHIFT)
#define LUA_ARGUMENT_ADDRESS ((UINT64_C(1) << LUA_ARGUMENT_LENGTH_SHIFT) - 1)
#define LUA_ARGUMENT_MAX_LENGTH ((1u << (LUA_ARGUMENT_TAG_SHIFT - LUA_ARGUMENT_LENGTH_SHIFT)) - 1)
#define LUA_ARGUMENT_INLINE (UINT64_C(1) << (LUA_ARGUMENT_TAG_SHIFT - 1))
#define LUA_ARGUMENT_INTEGER (LUA_ARGUMENT_INLINE - 1)
#define LUA_ARGUMENT_SIGN (LUA_ARGUMENT_INLINE >> 1)

l_sinline uint64_t luaX_packinteger (lua_Integer value) {
  lua_Unsigned n = l_castS2U(value);
  return LUA_ARGUMENT_TAG(LUA_VNUMINT) |
    (n + LUA_ARGUMENT_SIGN <= LUA_ARGUMENT_INTEGER
      ? LUA_ARGUMENT_INLINE | (n & LUA_ARGUMENT_INTEGER) : 0);
}

l_sinline uint64_t luaX_packpointer (void *pointer, int tag) {
  uint64_t address = cast(uintptr_t, pointer);
  return LUA_ARGUMENT_TAG(tag) |
    (address <= LUA_ARGUMENT_ADDRESS ? LUA_ARGUMENT_INLINE | address : 0);
}

l_sinline uint64_t luaX_packuserdata (Udata *object) {
  return luaX_packpointer(getudatamem(object), LUA_VUSERDATA);
}

l_sinline uint64_t luaX_packstring (const char *bytes, size_t length, int tag) {
  uint64_t address = cast(uintptr_t, bytes);
  return LUA_ARGUMENT_TAG(tag) |
    (address <= LUA_ARGUMENT_ADDRESS && length <= LUA_ARGUMENT_MAX_LENGTH
      ? (cast(uint64_t, length) << LUA_ARGUMENT_LENGTH_SHIFT) | address : 0);
}

l_sinline uint64_t luaX_packshort (TString *string) {
  return luaX_packstring(getshrstr(string), string->shrlen, LUA_VSHRSTR);
}

/* Field dispatch has validated the receiver and key. Keep the actual
** values in the C frame and publish the same observations as a generic call. */
l_sinline void luaX_publishreceiver (LuaStackGate *gate, StkId arguments) {
  lua_assert(ttistable(s2v(arguments)));
  UNUSED(arguments);
  __atomic_store_n(&gate->arguments[0], LUA_ARGUMENT_TAG(LUA_VTABLE),
                   __ATOMIC_RELEASE);
}

l_sinline void luaX_publishfield (LuaStackGate *gate, StkId arguments) {
  luaX_publishreceiver(gate, arguments);
  lua_assert(ttisshrstring(s2v(arguments + 1)));
  __atomic_store_n(&gate->arguments[1], luaX_packshort(tsvalue(s2v(arguments + 1))),
                   __ATOMIC_RELEASE);
}

l_sinline LUA_ARM_INLINE uint64_t luaX_argument (lua_State *L, int idx) {
  unsigned slot = cast_uint(idx) - 1u;
  unsigned result = ~cast_uint(idx);
  /* The marker covers both slots. If another return replaces it, its
  ** release stores also publish complete, independent observations. */
  if (result < LUA_HOST_RESULTS &&
      __atomic_load_n(&L->stack_gate.native_state, __ATOMIC_ACQUIRE) ==
        LUA_NATIVE_RESULTS) {
    uint64_t view = __atomic_load_n(&L->stack_gate.results[result], __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&L->stack_gate.native_state, __ATOMIC_RELAXED) ==
        LUA_NATIVE_RESULTS)
      return view;
  }
#if LUA_NATIVE_RESULT_VIEW || defined(__arm__)
  if (slot < LUA_NATIVE_ARGUMENTS) {
    uint64_t argument = __atomic_load_n(&L->stack_gate.arguments[slot], __ATOMIC_ACQUIRE);
#if defined(__arm__)
    if (argument == 0 && slot < 2) {
      LuaNativeState view = __atomic_load_n(&L->stack_gate.native_state, __ATOMIC_ACQUIRE);
      if (view & LUA_NATIVE_ARGUMENT_PAIR) {
        if (slot == 0) {
          unsigned tag = (view ^ LUA_NATIVE_ARGUMENT_PAIR) >> LUA_NATIVE_PAIR_TAG_SHIFT;
          return cast(uint64_t, tag) << LUA_ARGUMENT_TAG_SHIFT;
        }
        uint32_t bits = (view >> LUA_NATIVE_FRAME_SHIFT) & LUA_NATIVE_PAIR_MASK;
        uint64_t integer = cast(uint64_t, bits ^ LUA_NATIVE_PAIR_SIGN) - LUA_NATIVE_PAIR_SIGN;
        return LUA_ARGUMENT_TAG(LUA_VNUMINT) | LUA_ARGUMENT_INLINE |
               (integer & LUA_ARGUMENT_INTEGER);
      }
    }
#endif
    return argument;
  }
  if (idx == -1) {
    LuaNativeState state = __atomic_load_n(&L->stack_gate.native_state, __ATOMIC_ACQUIRE);
#if defined(__arm__)
    if (state == LUA_NATIVE_RESULT) {
      /* Stack owners retire the marker before changing the result slot. */
      uint64_t result = __atomic_load_n(&L->stack_gate.result_view, __ATOMIC_ACQUIRE);
      if (__atomic_load_n(&L->stack_gate.native_state, __ATOMIC_RELAXED) == LUA_NATIVE_RESULT)
        return result;
    }
#else
    if (state > UINT32_MAX && !luaX_nativestorage(state)) return state;
#endif
  }
  return 0;
#else
  return slot < LUA_NATIVE_ARGUMENTS
    ? __atomic_load_n(&L->stack_gate.arguments[slot], __ATOMIC_ACQUIRE) : 0;
#endif
}

l_sinline int luaX_argumenttag (uint64_t argument) {
  return cast_int(argument >> LUA_ARGUMENT_TAG_SHIFT) - 1;
}

l_sinline int luaX_inlineinteger (uint64_t argument) {
  return (argument & ~LUA_ARGUMENT_INTEGER) ==
         (LUA_ARGUMENT_TAG(LUA_VNUMINT) | LUA_ARGUMENT_INLINE);
}

l_sinline void *luaX_argumentaddress (uint64_t argument) {
  return cast(void *, cast(uintptr_t, argument & LUA_ARGUMENT_ADDRESS));
}

l_sinline const char *luaX_argumentstring (uint64_t argument, size_t *len) {
  const char *bytes = luaX_argumentaddress(argument);
  if (bytes != NULL && novariant(luaX_argumenttag(argument)) == LUA_TSTRING) {
    if (len != NULL)
      *len = (argument >> LUA_ARGUMENT_LENGTH_SHIFT) & LUA_ARGUMENT_MAX_LENGTH;
    return bytes;
  }
  return NULL;
}

l_sinline lua_Integer luaX_argumentinteger (uint64_t argument) {
  return l_castU2S(((argument & LUA_ARGUMENT_INTEGER) ^ LUA_ARGUMENT_SIGN) -
                  LUA_ARGUMENT_SIGN);
}

l_sinline LUA_ARM_INLINE void luaX_invalidatearguments (LuaStackGate *gate) {
  if (l_unlikely(__atomic_load_n(&gate->arguments[0], __ATOMIC_RELAXED))) {
    /* Published arguments occupy a contiguous prefix. Field calls use
    ** only the receiver and key, so the rest of the array is already idle. */
    __atomic_store_n(&gate->arguments[0], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gate->arguments[1], 0, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gate->arguments[2], __ATOMIC_RELAXED))
      luaX_clearargumenttail(gate);
  }
}

/* A native ticket replaces the result marker on entry. Publish both
** positions before the marker, including the absent second result. */
l_sinline void luaX_setresults (LuaStackGate *gate, uint64_t top, uint64_t second) {
  _Static_assert(LUA_HOST_RESULTS == 2, "two top-relative observations");
  __atomic_store_n(&gate->results[0], top, __ATOMIC_RELEASE);
  __atomic_store_n(&gate->results[1], second, __ATOMIC_RELEASE);
  __atomic_store_n(&gate->native_state, LUA_NATIVE_RESULTS, __ATOMIC_RELEASE);
}

/* After reserving the gate, retire the view before touching stack slots. */
l_sinline LUA_ARM_INLINE void luaX_claimstack (LuaStackGate *gate) {
  luaX_joinvalues(gate);
  luaX_clearframeview(gate);
  luaX_invalidatearguments(gate);
}

/* Stack-only scopes can borrow stack slots, immutable payloads, and atomic
** snapshots from inline heap fields. Retired storage, heap mutation,
** allocation, parking, and other stack reservations require managed admission. */
l_sinline LUA_ARM_INLINE uintptr_t luaX_valueenter (lua_State *L, int stackonly) {
  if (stackonly) {
    LuaStackWord expected = __atomic_load_n(&L->stack_gate.word, __ATOMIC_RELAXED);
    if ((expected & ~LUA_GATE_OFFER_MASK) != 0 ||
        !__atomic_compare_exchange_n(&L->stack_gate.word, &expected,
          expected | LUA_GATE_STACK, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
      return luaX_valueenterslow(L, 0);
    luaX_claimstack(&L->stack_gate);
    /* A stop sees this reservation or precedes the control-word check. */
    if (l_likely(!(luaW_control(&G(L)->world) &
                   (LUA_WORLD_STOPPED | LUA_MARK_ACTIVE))))
      return LUA_VALUE_STACK;
    return luaX_valueenterslow(L, 1);
  }
  return luaX_valueenterslow(L, 0);
}

l_sinline LUA_ARM_INLINE void luaX_leavebounded (lua_State *L) {
  __atomic_store_n(&L->stack_gate.values, 0, __ATOMIC_RELEASE);
}

/* A full gate joins this claim before touching the stack. A C frame
** whose roots have been published can rearrange them and read strong
** fields. Lua register shadows can still require a read barrier. */
/* Keep the request mask visible at the control-word check. A caller that
** excludes marking cannot need the snapshot check below. */
l_sinline __attribute__((always_inline)) int luaX_boundedstackready (
    lua_State *L, unsigned requests) {
  if (l_likely((__atomic_load_n(&L->stack_gate.word, __ATOMIC_SEQ_CST) &
                ~LUA_GATE_OFFER_MASK) == 0)) {
    uint64_t control = luaW_control(&G(L)->world);
    return !(control & (LUA_WORLD_STOPPED | LUA_WORLD_STACK_ROOTS |
                        LUA_WORLD_SEAL_NURSERIES | requests)) &&
      (!(control & LUA_MARK_ACTIVE) ||
       (!isLua(L->ci) &&
        __atomic_load_n(&L->trace_snapshot, __ATOMIC_ACQUIRE) ==
          luaC_traceepoch(G(L))));
  }
  return 0;
}

l_sinline __attribute__((always_inline)) int luaX_boundedready (
    lua_State *L, unsigned requests, LuaNativeState *previous) {
  void *carrier;
  if (!luaX_boundedstackready(L, requests)) return 0;
  /* If the ordinary claim preceded publication the full installer must
  ** join it. A claim observing the subsequent gate release sees the
  ** active carrier preference and yields to it. */
  carrier = luaX_nativecarrier(&L->stack_gate, __ATOMIC_ACQUIRE);
  if (carrier != NULL && !luaX_isnativecarrier(carrier)) return 0;
  /* Only the preferred carrier, if any, can make a speculative native
  ** claim. We own the observations until the values ticket is released.
  ** Only a caller consuming a fresh-string proof needs the previous view. */
  lua_assert(!luaX_nativebusy(__atomic_load_n(&L->stack_gate.native_state,
                                              __ATOMIC_RELAXED)));
  if (previous != NULL)
    *previous = __atomic_load_n(&L->stack_gate.native_state, __ATOMIC_RELAXED);
  __atomic_store_n(&L->stack_gate.native_state, 0, __ATOMIC_RELEASE);
  return 1;
}

/* ARMhf readers use a native-width claim. A reclamation batch closes
** admission and observes those claims before freeing any shared buffers. */
l_sinline LuaStackWord sharedticket (LuaWorldControl control) {
#if UINTPTR_MAX == UINT32_MAX
  UNUSED(control);
  return LUA_GATE_SHARED_READ;
#else
  return luaW_epoch(control) | LUA_GATE_SHARED_READ;
#endif
}

/* Publish the upgrade before rechecking requests and reading table storage. */
l_sinline LUA_ARM_INLINE int luaX_retainstorage (lua_State *L, unsigned requests) {
  LuaStackGate *gate = &L->stack_gate;
  LuaWorld *world = &G(L)->world;
  LuaWorldControl control = luaW_control(world);
  lua_assert(__atomic_load_n(&gate->values, __ATOMIC_RELAXED) == LUA_GATE_VALUES);
  requests |= LUA_WORLD_STORAGE_CLOSED;
  if (control & requests) return 0;
  __atomic_store_n(&gate->values, sharedticket(control), __ATOMIC_SEQ_CST);
  /* The existing values ticket has already validated the carrier. A full
  ** gate must join that ticket before installing another activation. */
  if (luaX_boundedstackready(L, requests)) return 1;
  __atomic_store_n(&gate->values, LUA_GATE_VALUES, __ATOMIC_RELEASE);
  return 0;
}

l_sinline LUA_ARM_INLINE int luaX_claimvalues (LuaStackGate *gate, LuaStackWord ticket) {
  LuaStackWord expected = 0;
  return __atomic_compare_exchange_n(&gate->values, &expected, ticket, 0,
                                      __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

l_sinline LUA_ARM_INLINE int luaX_tryobservation (lua_State *L, unsigned requests,
                                                  LuaNativeState *previous) {
  if (!luaX_claimvalues(&L->stack_gate, LUA_GATE_VALUES)) return 0;
  if (l_likely(luaX_boundedready(L, requests, previous))) return 1;
  luaX_leavebounded(L);
  return 0;
}

l_sinline LUA_ARM_INLINE int luaX_tryobserve (lua_State *L, unsigned requests) {
  return luaX_tryobservation(L, requests, NULL);
}

l_sinline int luaX_tryboundedscope (lua_State *L, unsigned requests) {
  if (!luaX_tryobserve(L, requests)) return 0;
  luaX_invalidatearguments(&L->stack_gate);
  return 1;
}

l_sinline LUA_ARM_INLINE void luaX_releaseread (lua_State *L, LuaStackWord idle) {
  global_State *g = G(L);
  uint64_t control;
  uintptr_t stack = cast(uintptr_t, L);
  /* The drain checks bounded readers itself, so this wake can be advisory. */
  __atomic_store_n(&L->stack_gate.values, idle, __ATOMIC_RELEASE);
  control = luaW_control(&g->world);
  if (l_unlikely(control & LUA_WORLD_STORAGE_WAIT))
    luaW_leave(g, stack, 0, control);
}

l_sinline LUA_ARM_INLINE void luaX_leavesharedread (lua_State *L) {
  luaX_releaseread(L, 0);
}

/* A reader publishes its claim before checking whether admission is closed.
** A reclaimer either sees that claim or orders the reader after withdrawal. */
l_sinline __attribute__((always_inline)) int luaX_trysharedticket (
    lua_State *L, unsigned requests, LuaStackWord flags) {
  LuaWorldControl control;
  if (__atomic_load_n(&L->stack_gate.word, __ATOMIC_RELAXED) &
      ~LUA_GATE_OFFER_MASK) return 0;
  control = luaW_control(&G(L)->world);
  requests |= LUA_WORLD_STORAGE_CLOSED;
  if (control & requests) return 0;
  if (!luaX_claimvalues(&L->stack_gate, sharedticket(control) | flags)) return 0;
  if (l_likely(luaX_boundedready(L, requests, NULL))) return 1;
  luaX_leavesharedread(L);
  return 0;
}

l_sinline __attribute__((always_inline)) int luaX_trysharedaccess (
    lua_State *L, unsigned requests) {
  return luaX_trysharedticket(L, requests, 0);
}

l_sinline int luaX_trysharedread (lua_State *L) {
  return luaX_trysharedaccess(L, 0);
}

#if LUA_CARRIER_STORAGE && LUA_NATIVE_RESULT_VIEW
_Static_assert((UINT64_C(1) << LUA_NATIVE_STORAGE_EPOCH_SHIFT) ==
               LUA_WORLD_EPOCH_STEP, "native storage epoch width");
_Static_assert(novariant((LUA_NATIVE_STORAGE_TAG >> LUA_ARGUMENT_TAG_SHIFT) - 1) >=
               LUA_NUMTYPES, "native storage tag is outside public values");
#endif

#if LUA_CARRIER_STORAGE
/* The publishing carrier owns native_state. Stack borrowers already join
** that field. Publish the storage claim there before checking requests. */
l_sinline LUA_ARM_INLINE int luaX_enterstorage (lua_State *L, unsigned requests, int upgrade) {
  LuaWorldControl control = luaW_control(&G(L)->world);
  LuaStackGate *gate = &L->stack_gate;
  LuaNativeState claim;
  lua_assert(upgrade || !luaX_nativebusy(__atomic_load_n(&gate->native_state,
                                               __ATOMIC_RELAXED)));
  requests |= LUA_WORLD_STORAGE_CLOSED;
  if (control & requests) return 0;
  claim = LUA_NATIVE_STORAGE_TAG;
#if LUA_NATIVE_RESULT_VIEW
  claim |= luaW_epoch(control) >> LUA_NATIVE_STORAGE_EPOCH_SHIFT;
#endif
  __atomic_store_n(&gate->native_state, claim, __ATOMIC_SEQ_CST);
  if (luaX_boundedstackready(L, requests)) return 1;
  __atomic_store_n(&gate->native_state, upgrade ? LUA_NATIVE_BUSY : 0, __ATOMIC_RELEASE);
  return 0;
}

l_sinline LUA_ARM_INLINE int luaX_claimcarrierstorage (lua_State *L, unsigned requests) {
  return luaX_enterstorage(L, requests, 0);
}
#endif

l_sinline int luaX_tryunmarked (lua_State *L) {
  return luaX_tryboundedscope(L, LUA_MARK_ACTIVE);
}

/* Foreign borrowers close the full gate and fence before joining the
** preferred carrier's short stack claim. */
#if LUA_NATIVE_RESULT_VIEW
__attribute__((always_inline))
#endif
l_sinline LUA_ARM_INLINE int luaX_claimnativevalues (lua_State *L, unsigned requests) {
  LuaStackGate *gate = &L->stack_gate;
#if defined(__APPLE__)
  __atomic_store_n(&gate->native_state, LUA_NATIVE_BUSY, __ATOMIC_SEQ_CST);
#else
  /* The borrower fences after closing admission. Announcing the claim
  ** publishes no stack data, so only compiler ordering is needed here. */
  __atomic_store_n(&gate->native_state, LUA_NATIVE_BUSY, __ATOMIC_RELAXED);
  __atomic_signal_fence(__ATOMIC_SEQ_CST);
#endif
  if (l_likely(luaX_boundedstackready(L, requests | LUA_WORLD_ARM_TRACE)))
    return 1;
  __atomic_store_n(&gate->native_state, 0, __ATOMIC_RELEASE);
  return 0;
}

l_sinline LUA_ARM_INLINE int luaX_trycarrier (lua_State *L, unsigned requests) {
  return luaX_isnativecarrier(luaX_nativecarrier(&L->stack_gate, __ATOMIC_RELAXED))
         && luaX_claimnativevalues(L, requests);
}

/* Reading the frame and appending to it leave the observed slots intact. */
#if LUA_NATIVE_RESULT_VIEW
__attribute__((always_inline))
#endif
l_sinline LUA_ARM_INLINE uintptr_t luaX_enterobservation (lua_State *L, int stackonly) {
  LuaStackGate *gate = &L->stack_gate;
  void *carrier;
#if LUA_CARRIER_STORAGE
  if (!stackonly) return luaX_valueenterslow(L, 0);
  carrier = luaX_nativecarrier(gate, __ATOMIC_RELAXED);
  /* The carrier checks the gate after publishing its short claim. */
  if (luaX_isnativecarrier(carrier) && luaX_claimnativevalues(L, 0))
    return LUA_VALUE_NATIVE;
  if (l_unlikely(__atomic_load_n(&gate->word, __ATOMIC_RELAXED) & ~LUA_GATE_OFFER_MASK))
    return luaX_valueenterslow(L, 0);
  if (carrier == NULL && luaX_tryobserve(L, 0)) return LUA_VALUE_BOUNDED;
#else
  if (!stackonly || l_unlikely(__atomic_load_n(&gate->word,
                           __ATOMIC_RELAXED) & ~LUA_GATE_OFFER_MASK))
    return luaX_valueenterslow(L, 0);
  carrier = luaX_nativecarrier(gate, __ATOMIC_RELAXED);
  if (luaX_isnativecarrier(carrier)) {
    if (luaX_claimnativevalues(L, 0)) return LUA_VALUE_NATIVE;
  }
  else if (carrier == NULL && luaX_tryobserve(L, 0)) return LUA_VALUE_BOUNDED;
#endif
  return luaX_reservevalues(L);
}

l_sinline LUA_ARM_INLINE uintptr_t luaX_enterbounded (lua_State *L, int stackonly) {
  uintptr_t owner = luaX_enterobservation(L, stackonly);
  if (luaX_boundedowner(owner)) luaX_invalidatearguments(&L->stack_gate);
  return owner;
}

l_sinline void luaX_valueleave (lua_State *L, uintptr_t owner) {
  if (owner == LUA_VALUE_STACK) luaX_releasegate(L, LUA_GATE_STACK);
  else if (owner != 0) luaX_valueleaveslow(L, owner);
}

/* A known bounded owner needs only the matching release store. */
l_sinline __attribute__((always_inline)) void luaX_leaveboundedvalue (
    lua_State *L, uintptr_t owner) {
  if (owner == LUA_VALUE_NATIVE)
    __atomic_store_n(&L->stack_gate.native_state, 0, __ATOMIC_RELEASE);
  else if (l_likely(owner == LUA_VALUE_BOUNDED)) luaX_leavebounded(L);
  else if (owner != 0) luaX_releasevalues(L, owner);
}

/* If managed capacity requires a new reservation, release the stack so the
** caller can retry before changing it or invoking a user function. */
LUAI_FUNC int luaX_valuecall (lua_State *L, uintptr_t owner);

#endif
