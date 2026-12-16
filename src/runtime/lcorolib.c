/*
** $Id: lcorolib.c $
** Coroutine Library
** See Copyright Notice in lua.h
*/

#define lcorolib_c
#define LUA_LIB

#include "lprefix.h"


#include <stdlib.h>
#include <errno.h>

#include "lua.h"

#include "lauxlib.h"
#include "lualib.h"
#include "lapi.h"
#include "lapiowned.h"
#include "lauxowned.h"
#include "lbuiltin.h"
#include "lcall.h"
#include "ldebug.h"
#include "ldo.h"
#include "ljit.h"
#include "llimits.h"
#include "lexec.h"
#include "lcontrol.h"
#include "lcoroscope.h"
#include "lroots.h"
#include "lscheduler.h"
#include "lspawn.h"
#include "lpipe.h"


static lua_State *getco (lua_State *L) {
  lua_State *co = lua_tothread(L, 1);
  luaL_argexpected(L, co, 1, "thread");
  return co;
}

/* These operations reserve another coroutine. Keep the C activation pinned,
** but release its state before entering another stack's ownership protocol. */
static int otherstate (lua_State *L, lua_CFunction function) {
  LuaWorldScope scope = luaW_suspendapi();
  int results = function(L);
  luaW_restoreapi(scope);
  return results;
}


static void finishresume (lua_State *L, lua_State *co, LuaApiRegion *region,
                          LuaWorldScope suspended) {
  if (region != NULL) {
    luaX_transferpair(co, L);
    luaX_boundcontext(L)->api_region = region;
  }
  else {
    luaX_unlockpair(L, co);
    luaW_restoreapi(suspended);
  }
}

enum { CO_RESUME, CO_WRAP, CO_PRIVATE_WRAP };

/*
** Resumes a reserved coroutine. Returns the number of results for non-error
** cases, -1 for errors, or -2 when another operation owns the target.
*/
static int resumepair (lua_State *L, lua_State *co, int narg,
                       LuaCoroutineScope *scope, LuaApiRegion *region,
                       LuaWorldScope suspended, int mode) {
  int status, nres;
  l_uint32 calls = getCcalls(L);
  /* The caller's private C closure roots the child for a paired resume.
  ** Publish independent roots before a transfer that can park, before
  ** dropping the caller's gate, or before running error recovery. */
  int root = mode != CO_PRIVATE_WRAP || co->status != LUA_YIELD ||
             calls >= LUAI_MAXCCALLS ||
             co->stack_last.p - co->top.p <= narg ||
             (luaW_control(&G(L)->world) & (LUA_MARK_ACTIVE | LUA_MARK_ARMING |
                                          LUA_WORLD_ARM_TRACE)) != 0;
  if (!luaO_claim(L, co, scope, root)) {
    finishresume(L, co, region, suspended);
    return -2;
  }
  if (l_unlikely(!luaA_checkstack(co, narg))) {
    finishresume(L, co, region, suspended);
    lua_pushliteral(L, "too many arguments to resume");
    return -1;  /* error flag */
  }
  luaA_move(L, co, narg, scope);
  /* Same-carrier resumes can run with both stacks retained. Safepoints
  ** and opaque calls withdraw the suspended caller before leaving Lua. */
  if (region != NULL)
    co->resume_with_parent = 1;
  else
    luaX_transferpair(L, co);
  status = luaD_resume(co, calls, narg, &nres);
  if (co->resume_with_parent)
    co->resume_with_parent = 0;
  else if (!luaX_joinpair(co, L)) {
    luaX_unlockstate(co);
    luaX_lockpair(L, co);
  }
  if (l_likely(status == LUA_OK || status == LUA_YIELD)) {
    if (L->stack_last.p - L->top.p <= nres + 1)
      luaO_publish(scope);
    if (l_unlikely(!luaA_checkstack(L, nres + 1))) {
      LuaWorldScope depth;
      finishresume(L, co, region, suspended);
      depth = luaW_suspendapi();
      lua_pop(co, nres);  /* remove results anyway */
      luaW_restoreapi(depth);
      lua_pushliteral(L, "too many results to resume");
      return -1;  /* error flag */
    }
    /* The reservation includes the status slot. Place it before the
    ** transferred values so even a large yield needs only one pass. */
    if (mode == CO_RESUME) {
      setbtvalue(s2v(L->top.p));
      L->top.p++;
    }
    luaA_move(co, L, nres, scope);
    finishresume(L, co, region, suspended);
    return nres;
  }
  else {
    luaO_publish(scope);
    luaA_move(co, L, 1, NULL);  /* move error message */
    finishresume(L, co, region, suspended);
    return -1;  /* error flag */
  }
}

static int auxresume (lua_State *L, lua_State *co, int narg,
                      LuaCoroutineScope *scope, int mode) {
  NativeStackContext *context = luaE_getnativestackcontext();
  LuaApiRegion *region = context->api_region;
  LuaWorldScope suspended = {0};
  if (L == co) return -2;
  /* A local continuation can use the caller's slot. If its stack is being
  ** borrowed, release the caller and take the gates in canonical order. */
  if (region != NULL && region->state == L && L->stack_peer == NULL &&
      !luaW_ownsheap(L) && luaX_joinpair(L, co))
    context->api_region = NULL;
  else {
    suspended = luaW_suspendapi();
    region = NULL;
    luaX_lockpair(L, co);
  }
  return resumepair(L, co, narg, scope, region, suspended, mode);
}


int luaB_coresume (lua_State *L) {
  lua_State *co;
  StkId arg;
  LuaCoroutineScope scope;
  int nargs, r;
  lua_lock(L);
  arg = L->ci->func.p + 1;
  if (l_unlikely(arg >= L->top.p || !ttisthread(s2v(arg)))) {
    lua_unlock(L);
    return luaL_typeerror(L, 1, "thread");
  }
  co = thvalue(s2v(arg));
  nargs = cast_int(L->top.p - (arg + 1));
  lua_unlock(L);
  r = auxresume(L, co, nargs, &scope, CO_RESUME);
  if (r == -2) {
    lua_pushboolean(L, 0);
    lua_pushliteral(L, "cannot resume non-suspended coroutine");
    return 2;
  }
  luaO_end(&scope);
  if (l_unlikely(r < 0)) {
    lua_pushboolean(L, 0);
    lua_insert(L, -2);
    return 2;  /* return false + error message */
  }
  return r + 1;
}


static int wrapresult (lua_State *L, lua_State *co, int r,
                       LuaCoroutineScope *scope) {
  if (r == -2)
    return luaL_error(L, "cannot resume non-suspended coroutine");
  if (l_unlikely(r < 0)) {  /* error? */
    LuaWorldScope depth = luaW_suspendapi();
    int stat = lua_status(co);
    if (stat != LUA_OK && stat != LUA_YIELD) {  /* error in the coroutine? */
      stat = lua_closethread(co, L);  /* close its tbc variables */
      lua_assert(stat != LUA_OK);
      lua_xmove(co, L, 1);  /* move error message to the caller */
    }
    luaW_restoreapi(depth);
    if (stat != LUA_ERRMEM &&  /* not a memory error and ... */
        lua_type(L, -1) == LUA_TSTRING) {  /* ... error object is a string? */
      luaL_where(L, 1);  /* add extra info, if available */
      lua_insert(L, -2);
      lua_concat(L, 2);
    }
    luaO_end(scope);
    return lua_error(L);  /* propagate error */
  }
  luaO_end(scope);
  return r;
}


int luaB_auxwrap (lua_State *L) {
  LuaNativeRoot target;
  LuaCoroutineScope scope;
  const TValue *value;
  lua_State *co;
  int narg, nres;
  lua_lock(L);
  value = luaA_indexvalue(L, lua_upvalueindex(1), &target);
  if (l_unlikely(!ttisthread(value))) {
    /* Diagnose a capture changed with the debug library. */
    setobj2s(L, L->top.p, value);
    api_incr_top(L);
    luaR_poproot(L, &target);
    lua_unlock(L);
    lua_insert(L, 1);
    return luaL_typeerror(L, 1, "thread");
  }
  co = thvalue(value);
  narg = cast_int(L->top.p - (L->ci->func.p + 1));
  lua_unlock(L);
  nres = auxresume(L, co, narg, &scope, CO_WRAP);
  nres = wrapresult(L, co, nres, &scope);
  return luaL_rootresult(L, &target, 1, nres);
}

/* A private wrapper retains its capture through the nonwaiting pair claim.
** The coroutine operation keeps both states rooted once either gate can be
** withdrawn. The ordinary C frame stays visible during the whole resume. */
int luaB_tryauxwrap (lua_State *L, StkId func, unsigned status) {
  CallInfo *caller = L->ci;
  CClosure *closure;
  lua_State *co;
  LuaCallScope call;
  LuaCoroutineScope operation;
  LuaWorldScope suspended = {0};
  ptrdiff_t offset;
  int nargs, nres;
  if (!ttisCclosure(s2v(func)) || !isLuacode(caller) || caller->next == NULL ||
      gethookmask(L) || L->stack_peer != NULL || L->object_scopes != NULL ||
      L->stack_last.p - L->top.p <= LUA_MINSTACK || luaW_ownsheap(L))
    return -1;
  closure = clCvalue(s2v(func));
  if (closure->nupvalues != 1 || !luaA_local(L, obj2gco(closure)) ||
      !ttisthread(&closure->upvalue[0]))
    return -1;
  co = thvalue(&closure->upvalue[0]);
  offset = savestack(L, func);
  if (co == L || !luaX_joinpair(L, co)) return -1;
  func = restorestack(L, offset);
  nargs = cast_int(L->top.p - (func + 1));
  nres = luaD_tryresumepair(L, co, func, nargs, status);
  if (nres >= 0) {
    luaX_transferpair(co, L);
    return nres;
  }
  luaQ_begincall(L, 1, &call);
  luaD_initframe(L, caller->next, func, status | CIST_C, L->top.p + LUA_MINSTACK);
  luaQ_entercall(L, &call);
  call.context->api_region = NULL;
  nres = resumepair(L, co, nargs, &operation, &call.api, suspended, CO_PRIVATE_WRAP);
  nres = wrapresult(L, co, nres, &operation);
  luaQ_leavecall(L, &call);
  return nres;
}


int luaB_cocreate (lua_State *L) {
  StkId function;
  lua_lock(L);
  function = L->ci->func.p + 1;
  if (l_unlikely(function >= L->top.p || !ttisfunction(s2v(function)))) {
    lua_unlock(L);
    return luaL_typeerror(L, 1, "function");
  }
  luaE_newthread(L, 0, 1);
  lua_unlock(L);
  return 1;
}

static int spawnoptions (lua_State *L) {
  int linger = 0;
  if (lua_istable(L, 1)) {
    int type;
    lua_pushliteral(L, "linger");
    type = lua_rawget(L, 1);
    if (type == LUA_TBOOLEAN)
      linger = lua_toboolean(L, -1);
    else if (lua_isinteger(L, -1)) {
      lua_Integer value = lua_tointeger(L, -1);
      luaL_argcheck(L, value == 0 || value == 1, 1,
                      "linger must be a boolean or 0 or 1");
      linger = cast_int(value);
    }
    else luaL_argcheck(L, type == LUA_TNIL, 1,
                        "linger must be a boolean or 0 or 1");
    lua_pop(L, 1);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_remove(L, 1);
  }
  else luaL_checktype(L, 1, LUA_TFUNCTION);
  return linger;
}

static int cospawn (lua_State *L) {
  LuaNativeRoot anchor;
  lua_State *child;
  LuaWorldScope scope;
  int status, count, linger = 0;
  lua_lock(L);
  if (L->top.p <= L->ci->func.p + 1 || !ttisfunction(s2v(L->ci->func.p + 1))) {
    lua_unlock(L);
    linger = spawnoptions(L);
    lua_lock(L);
  }
  count = cast_int(L->top.p - (L->ci->func.p + 1));
  api_checkpop(L, count);
  luaR_pushroot(L, &anchor);
  child = luaE_spawnthread(L, count, linger, &anchor);
  L->top.p -= count;
  if (child == NULL) status = 0;
  else {
    lua_unlock(L);
    scope = luaW_suspendapi();
    status = luaSP_spawn(L, child, count - 1, linger);
    luaW_restoreapi(scope);
    lua_lock(L);
  }
  luaR_poproot(L, &anchor);
  if (status == 0) luaSC_afterspawn(L);
  lua_unlock(L);
  if (status == ENOMEM)
    return luaL_error(L, "cannot allocate spawned coroutine");
  if (status != 0)
    return luaL_error(L, "cannot start spawned coroutine");
  return 0;
}


int luaB_cowrap (lua_State *L) {
  luaB_cocreate(L);
  luaQ_pushmanaged(L, luaB_auxwrap, 1);
  return 1;
}


int luaB_yield (lua_State *L) {
  return lua_yield(L, lua_gettop(L));
}


#define COS_RUN LUA_CO_RUNNING
#define COS_DEAD LUA_CO_DEAD
#define COS_YIELD LUA_CO_SUSPENDED
#define COS_NORM LUA_CO_NORMAL


static const char *const statname[] =
  {"running", "dead", "suspended", "normal"};


static int auxstatus (lua_State *L, lua_State *co) {
  return luaO_status(L, co);
}


static int costatus (lua_State *L) {
  lua_State *co = getco(L);
  lua_pushstring(L, statname[auxstatus(L, co)]);
  return 1;
}


static lua_State *getoptco (lua_State *L) {
  return (lua_isnone(L, 1) ? L : getco(L));
}


static int luaB_costatus (lua_State *L) {
  return otherstate(L, costatus);
}


static int coyieldable (lua_State *L) {
  lua_State *co = getoptco(L);
  lua_pushboolean(L, lua_isyieldable(co));
  return 1;
}


static int luaB_corunning (lua_State *L) {
  int ismain = lua_pushthread(L);
  lua_pushboolean(L, ismain);
  return 2;
}


static int luaB_yieldable (lua_State *L) {
  return otherstate(L, coyieldable);
}


static int closeco (lua_State *L) {
  lua_State *co = getoptco(L);
  LuaCoroutineScope scope;
  int status;
  if (co != L) {
    if (!luaO_begin(L, co, &scope))
      return luaL_error(L, "cannot close a normal coroutine");
    status = lua_closethread(co, L);
    if (status != LUA_OK) {
      lua_pushboolean(L, 0);
      lua_xmove(co, L, 1);
    }
    luaO_end(&scope);
    if (status == LUA_OK) {
      lua_pushboolean(L, 1);
      return 1;
    }
    return 2;
  }
  lua_geti(L, LUA_REGISTRYINDEX, LUA_RIDX_MAINTHREAD);
  if (lua_tothread(L, -1) == co)
    return luaL_error(L, "cannot close main thread");
  status = lua_closethread(co, L);  /* ordinarily does not return */
  if (status != LUA_OK) return lua_error(L);
  lua_assert(0);
  return 0;
}


int luaB_close (lua_State *L) {
  return otherstate(L, closeco);
}


static const luaL_Reg co_funcs[] = {
  {"create", luaB_cocreate},
  {"spawn", cospawn},
  {"channel", luaP_newchannel},
  {"resume", luaB_coresume},
  {"running", luaB_corunning},
  {"status", luaB_costatus},
  {"wrap", luaB_cowrap},
  {"yield", luaB_yield},
  {"isyieldable", luaB_yieldable},
  {"close", luaB_close},
  {NULL, NULL}
};



LUAMOD_API int luaopen_coroutine (lua_State *L) {
  const luaL_Reg *entry;
  int preload;
  luaL_checkversion(L);
  luaL_getsubtable(L, LUA_REGISTRYINDEX, LUA_PRELOAD_TABLE);
  preload = lua_getfield(L, -1, "luthr.tasks");
  lua_pop(L, 1);
  if (preload == LUA_TNIL) {
    lua_pushcfunction(L, luaSP_opentasks);
    lua_setfield(L, -2, "luthr.tasks");
  }
  lua_pop(L, 1);
  luaL_newlibtable(L, co_funcs);
  for (entry = co_funcs; entry->name != NULL; ++entry) {
    luaQ_pushmanaged(L, entry->func, 0);
    lua_setfield(L, -2, entry->name);
  }
  return 1;
}

