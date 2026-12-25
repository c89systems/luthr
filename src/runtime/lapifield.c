/* Native field writes. See lua.h for license. */
#define LUA_CORE

#include "lprefix.h"
#include "lua.h"
#include "lapiindex.h"
#include "lstackapi.h"

/* A private receiver with no metatable needs no shared lookup on a
** name cache hit. Keep the claim through publication of the store and
** the pop. Any miss leaves the stack intact for the storage path. */
LUA_API void lua_setfield (lua_State *L, int idx, const char *k) {
  if (!ispseudo(idx) && luaX_trycarrier(L, LUA_MARK_ACTIVE | LUA_MARK_ARMING)) {
    uint64_t state;
    Table *t = localtable(L, idx, &state);
    if (t != NULL && t->metatable == NULL) {
      TString *name = luaS_cachedfield(L, k);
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
