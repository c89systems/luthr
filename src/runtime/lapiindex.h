/* Stack addresses under an API claim. See lua.h for license. */
#ifndef lapiindex_h
#define lapiindex_h

#include "lapiowned.h"
#include "lfunc.h"
#include "lstackapi.h"

/* General paths for operations that cannot finish on a native claim. */
LUAI_FUNC void luaA_pushvalue (lua_State *L, int idx);
LUAI_FUNC void luaA_settop (lua_State *L, int idx);
LUAI_FUNC void luaA_hostsettop (lua_State *L, int idx);
LUAI_FUNC const char *luaA_pushstring (lua_State *L, const char *s);
LUAI_FUNC void luaA_setfield (lua_State *L, int idx, const char *k);

l_sinline ptrdiff_t luaA_relativediff (lua_State *L, int idx) {
  lua_assert(idx < 0);
  api_check(L, -(idx+1) <= L->top.p - (L->ci->func.p + 1), "invalid new top");
  return idx + 1;
}

/* Release a native carrier claim with a single top-relative observation.
** Narrow gates publish the observation before its marker. */
l_sinline LUA_ARM_INLINE void luaA_publishtop (lua_State *L, uint64_t view) {
#if LUA_NATIVE_RESULT_VIEW
  __atomic_store_n(&L->stack_gate.native_state, view, __ATOMIC_RELEASE);
#else
  luaX_setresults(&L->stack_gate, view, 0);
#endif
}

/* A native copy leaves the arguments intact. Publish only the type,
** without borrowing the value or its storage. */
l_sinline LUA_ARM_INLINE void luaA_publishcopy (lua_State *L,
                                                const TValue *source) {
  luaA_publishtop(L, LUA_ARGUMENT_TAG(ttypetag(source)));
}

/* test for pseudo index */
#define ispseudo(i)		((i) <= LUA_REGISTRYINDEX)

/*
** Convert an acceptable index to a pointer to its respective value.
** Non-valid indices return the special nil value 'G(L)->nilvalue'.
** Actual shared slots require capture/registry ownership. API readers use
** luaA_indexvalue snapshots; only the guarded helpers below borrow addresses.
*/
static TValue *index2addr (lua_State *L, int idx) {
  CallInfo *ci = L->ci;
  if (idx > 0) {
    StkId o = ci->func.p + idx;
    api_check(L, idx <= ci->top.p - (ci->func.p + 1), "unacceptable index");
    if (o >= L->top.p) return &G(L)->nilvalue;
    else return s2v(o);
  }
  else if (!ispseudo(idx)) {  /* negative index */
    api_check(L, idx != 0 && -idx <= L->top.p - (ci->func.p + 1),
                 "invalid index");
    return s2v(L->top.p + idx);
  }
  else {  /* upvalues */
    api_check(L, idx != LUA_REGISTRYINDEX, "registry needs a snapshot");
    idx = LUA_REGISTRYINDEX - idx;
    api_check(L, idx <= MAXUPVAL + 1, "upvalue index too large");
    if (ttisCclosure(s2v(ci->func.p))) {  /* C closure? */
      CClosure *func = clCvalue(s2v(ci->func.p));
      return (idx <= func->nupvalues) ? &func->upvalue[idx-1]
                                      : &G(L)->nilvalue;
    }
    else {  /* light C function or Lua function (through a hook)?) */
      api_check(L, ttislcf(s2v(ci->func.p)), "caller not a C function");
      return &G(L)->nilvalue;  /* no upvalues */
    }
  }
}


/* A young construction table has no generational barrier and retains
** its own nursery edges. Refuse borrowed layouts and task graphs. */
l_sinline int newhosttable (lua_State *L, Table *t, uint64_t state) {
  return (L->host_cache || L->callback_active) && !luaC_hastaskheap(L) &&
      luaC_nurserystate(L, state) && getage(t) == G_NEW &&
      !(__atomic_load_n(&t->sequence, __ATOMIC_RELAXED) & 1) &&
      t->asize < LUA_ARRAY_CARD_MIN && !luaH_integerarray(t);
}

l_sinline Table *localtable (lua_State *L, int idx, uint64_t *state) {
  const TValue *v = index2addr(L, idx);
  Table *t;
  if (!ttistable(v) || isLua(L->ci)) return NULL;
  t = hvalue(v);
  if (__atomic_load_n(&t->sharing, __ATOMIC_ACQUIRE) != cast(uintptr_t, L))
    return NULL;
  *state = luaC_tablestate(t);
  if (luaC_tasktablestate(t, *state))
    return (__atomic_load_n(&t->sequence, __ATOMIC_RELAXED) & 1) ? NULL : t;
  if (newhosttable(L, t, *state)) {
    *state = 0;
    return t;
  }
  return NULL;
}

#endif
