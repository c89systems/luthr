/* Coroutine operation ownership. See Copyright Notice in lua.h */
#ifndef lcoroscope_h
#define lcoroscope_h

#include "lstate.h"

typedef enum LuaCoroutineOwnership {
  LUA_CO_LOCAL,      /* both stacks are reserved by this carrier */
  LUA_CO_SHARED,     /* the operation is visible between reservations */
  LUA_CO_RELEASED    /* an error handler can enter, but roots remain */
} LuaCoroutineOwnership;

typedef struct LuaCoroutineScope {
  struct LuaCoroutineScope *previous;
  NativeStackContext *context;
  lua_State *source;
  lua_State *target;
  LuaCoroutineOwnership ownership;
} LuaCoroutineScope;

/* Called outside state gates by a C activation. Scope storage stays on its
** retained stack until end or protected unwinding; no physical mutex is held
** across user code. A failed claim does not change either Lua stack. */
LUAI_FUNC int luaO_begin (lua_State *L, lua_State *co, LuaCoroutineScope *scope);
/* Both gates are held. The caller's argument or native root retains the
** target until independent ownership must be published. */
LUAI_FUNC int luaO_claim (lua_State *L, lua_State *co, LuaCoroutineScope *scope,
                         int root);
LUAI_FUNC void luaO_publish (LuaCoroutineScope *scope);
LUAI_FUNC void luaO_publishpair (lua_State *source, lua_State *target);
LUAI_FUNC void luaO_end (LuaCoroutineScope *scope);
LUAI_FUNC void luaO_release (LuaCoroutineScope *boundary);
LUAI_FUNC void luaO_unwind (LuaCoroutineScope *boundary);
LUAI_FUNC int luaO_status (lua_State *L, lua_State *co);
/* An unavailable stack leaves the caller's admission untouched. */
LUAI_FUNC int luaO_trystatus (lua_State *L, lua_State *co);

#endif
