/* Lua-facing detached execution. See Copyright Notice in lua.h */
#ifndef lspawn_h
#define lspawn_h

#include "lua.h"
#include "llimits.h"

struct LuaScheduler;
LUAI_FUNC int luaSP_scheduler (lua_State *, struct LuaScheduler **);
LUAI_FUNC int luaSP_defaultpolicy (lua_State *);
LUAI_FUNC int luaSP_spawn (lua_State *, lua_State *, int, int);
LUAI_FUNC int luaSP_hostbusy (lua_State *);
LUAI_FUNC void luaSP_close (lua_State *);
LUAI_FUNC int luaSP_opentasks (lua_State *);

#endif
