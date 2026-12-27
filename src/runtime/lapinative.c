/* Bounded native stack and field operations. See lua.h for license. */
#define LUA_CORE

#include "lprefix.h"
#include "lua.h"
#include "lapiindex.h"

/* A native stack claim outside marking protects a current weak entry.
** The address only selects the row. Compare through the terminating zero
** in case the caller rewrote the buffer. Field stores need interned keys,
** while pushes can also root a long string. Charge each comparison
** against the same length budget, even on a collision. */
l_sinline TString *cachedcstring (lua_State *L, const char *s, int field) {
  const LuaStringCache *cache = L->strcache;
  if (cache != NULL && cache->epoch == G(L)->strcache_epoch) {
    const uintptr_t *row = cache->entries[luaS_cstringset(s)];
    size_t remaining = LUA_NATIVE_WORK_SLICE;
    for (int j = 0; j < STRCACHE_M; ++j) {
      uintptr_t entry = row[j];
      TString *ts;
      size_t len;
      if (entry == 0) break;
      if (entry & LUA_CACHE_BINARY) continue;
      ts = cast(TString *, entry);
      if (field && !strisinterned(ts)) continue;
      /* Skip accounting when the entire row of interned names fits. */
      len = field && LUAI_MAXSHORTLEN <= LUA_NATIVE_WORK_SLICE / STRCACHE_M
          ? 0 : tsslen(ts);
      if (len > remaining) continue;
      if (strcmp(s, field ? getshrstr(ts) : getstr(ts)) == 0) return ts;
      remaining -= len;
    }
  }
  return NULL;
}

/* A private receiver with no metatable needs no shared lookup on a
** name cache hit. Keep the claim through publication of the store and
** the pop. Any miss leaves the stack intact for the storage path. */
LUA_API void lua_setfield (lua_State *L, int idx, const char *k) {
  if (!ispseudo(idx) && luaX_trycarrier(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING)) {
    TString *name = cachedcstring(L, k, 1);
    if (name != NULL) {
      uint64_t state;
      Table *t = localtable(L, idx, &state);
      if (t != NULL && t->metatable == NULL) {
        api_checkpop(L, 1);
        luaX_invalidatearguments(&L->stack_gate);
        if (luaH_trylocalfield(L, t, state, name, s2v(L->top.p - 1))) {
          L->top.p--;
          luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
          return;
        }
      }
    }
    luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
  }
  luaA_setfield(L, idx, k);
}

LUA_API const char *lua_pushstring (lua_State *L, const char *s) {
  if (s != NULL && luaX_trycarrier(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING)) {
    TString *ts = cachedcstring(L, s, 0);
    if (ts != NULL) {
      setsvalue2s(L, L->top.p, ts);
      api_incr_top(L);
      s = getstr(ts);
    }
    luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
    if (ts != NULL) return s;
  }
  return luaA_pushstring(L, s);
}

/* Keep the pop and copy entry points with the scalar callback code so
** changes to nursery traversal do not shift these hot paths on x86-64.
** A relative pop never grows the stack. Leave to-be-closed slots
** untouched until the full path can invoke their close methods. */
luaAT_entry(LUA_API LUA_SCALAR_ENTRY __attribute__((aligned(64))), void,
            lua_settop, (lua_State *L, int idx), (L, idx)) {
#if LUA_CARRIER_STORAGE
  /* Stack writers retire the published depth before changing it. An
  ** equal depth completes this operation without touching the stack. */
  if (idx >= 0 && luaX_readframeview(&L->stack_gate) == cast_uint(idx) + 1u)
    return;
#endif
  if (idx < 0 && luaX_trycarrier(L, LUA_MARK_ACTIVE)) {
    StkId newtop = L->top.p + luaA_relativediff(L, idx);
    if (L->tbclist.p < newtop) {
      luaX_invalidatearguments(&L->stack_gate);
      L->top.p = newtop;
      luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
      return;
    }
    luaX_leaveboundedvalue(L, LUA_VALUE_NATIVE);
  }
  luaA_hostsettop(L, idx);
}

/* Ordinary slots outside marking need neither a pseudo-index snapshot
** nor a read barrier. The original slot stays rooted through the copy. */
luaAT_entry(LUA_API LUA_SCALAR_ENTRY, void, lua_pushvalue,
            (lua_State *L, int idx), (L, idx)) {
  if (!ispseudo(idx) && luaX_trycarrier(L, LUA_MARK_ACTIVE)) {
    const TValue *source = index2addr(L, idx);
    setobj2s(L, L->top.p, source);
    api_incr_top(L);
    luaA_publishcopy(L, source);
  }
  else luaA_pushvalue(L, idx);
}
