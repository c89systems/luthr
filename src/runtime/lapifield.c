/* Native C-string pushes and field writes. See lua.h for license. */
#define LUA_CORE

#include "lprefix.h"
#include "lua.h"
#include "lapiindex.h"
#include "lstackapi.h"

/* A native stack claim outside marking protects a current weak entry.
** The address only selects the row. Compare through the terminating zero
** in case the caller rewrote the buffer. Field stores need interned keys,
** while pushes can also root a long string within the work bound. */
l_sinline TString *cachedcstring (lua_State *L, const char *s, int field) {
  const LuaStringCache *cache = L->strcache;
  if (cache != NULL && cache->epoch == G(L)->strcache_epoch) {
    uintptr_t entry = cache->entries[point2uint(s) % STRCACHE_N][0];
    TString *ts = cast(TString *, entry);
    if (entry && !(entry & LUA_CACHE_BINARY) &&
        (field ? strisinterned(ts) : tsslen(ts) <= LUA_NATIVE_WORK_SLICE) &&
        strcmp(s, field ? getshrstr(ts) : getstr(ts)) == 0) return ts;
  }
  return NULL;
}

/* A private receiver with no metatable needs no shared lookup on a
** name cache hit. Keep the claim through publication of the store and
** the pop. Any miss leaves the stack intact for the storage path. */
LUA_API void lua_setfield (lua_State *L, int idx, const char *k) {
  if (!ispseudo(idx) && luaX_trycarrier(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING)) {
    uint64_t state;
    Table *t = localtable(L, idx, &state);
    if (t != NULL && t->metatable == NULL) {
      TString *name = cachedcstring(L, k, 1);
      if (name != NULL) {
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
