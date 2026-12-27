/*
** $Id: lapi.h $
** Auxiliary functions from Lua API
** See Copyright Notice in lua.h
*/

#ifndef lapi_h
#define lapi_h


#include "llimits.h"
#include "lstate.h"


#if defined(LUA_USE_APICHECK)
#include <assert.h>
#define api_check(l,e,msg)	assert(e)
#else	/* for testing */
#define api_check(l,e,msg)	((void)(l), lua_assert((e) && msg))
#endif

struct Zio;

/* Parse under the caller's stack reservation. The caller retains the input
** buffer or reader data and roots any explicit environment. */
LUAI_FUNC int luaA_load (lua_State *L, struct Zio *z, const char *name,
                        const char *mode, const struct LuaNativeRoot *env);
/* Auxiliary reference transactions own one table through free-list mutation
** and publication. A zero result denotes a consumed nil (no table access). */
LUAI_FUNC int luaA_ref (lua_State *L, int idx);
LUAI_FUNC void luaA_unref (lua_State *L, int idx, int ref);
/* Format with the caller's integer representation under stack admission. */
LUAI_FUNC const char *luaA_pushformat (lua_State *L, const char *fmt,
                                      va_list arguments, LuaFormatInteger integer);

/* Increments 'L->top.p', checking for stack overflows */
#define api_incr_top(L)  \
    (L->top.p++, api_check(L, L->top.p <= L->ci->top.p, "stack overflow"))


/*
** macros that are executed whenever program enters the Lua core
** ('lua_lock') and leaves the core ('lua_unlock')
*/
#define lua_lock(L) luaX_apienter(L)
#define lua_unlock(L) luaX_apileave(L)

LUAI_FUNC int luaA_checkstack (lua_State *L, int n);
LUAI_FUNC void luaA_move (lua_State *from, lua_State *to, int n,
                          struct LuaCoroutineScope *scope);
/* Ordinary calls arrive admitted. Continuations enter here directly. */
LUAI_FUNC void luaA_callk (lua_State *L, int nargs, int nresults,
                           lua_KContext ctx, lua_KFunction k);
/* Caller owns the current stack reservation. */
LUAI_FUNC TStatus luaA_pcall (lua_State *L, int nargs, int nresults, int errfunc,
                              lua_KContext ctx, lua_KFunction k,
                              int checkscalar);
LUAI_FUNC l_noret luaA_error (lua_State *L);



/*
** If a call returns too many multiple returns, the callee may not have
** stack space to accommodate all results. In this case, this macro
** increases its stack space ('L->ci->top.p').
*/
#define adjustresults(L,nres) \
    { if ((nres) <= LUA_MULTRET && L->ci->top.p < L->top.p) \
	L->ci->top.p = L->top.p; }


/* Ensure the stack has at least 'n' elements */
#define api_checknelems(L,n) \
       api_check(L, (n) < (L->top.p - L->ci->func.p), \
                         "not enough elements in the stack")


/* Ensure the stack has at least 'n' elements to be popped. (Some
** functions only update a slot after checking it for popping, but that
** is only an optimization for a pop followed by a push.)
*/
#define api_checkpop(L,n) \
	api_check(L, (n) < L->top.p - L->ci->func.p &&  \
                     L->tbclist.p < L->top.p - (n), \
			  "not enough free elements in the stack")

#define api_checkresults(L,na,nr) \
  (api_check(L, (nr) == LUA_MULTRET || L->ci->top.p - L->top.p >= (nr) - (na), \
             "results from function overflow current stack size"), \
   api_check(L, LUA_MULTRET <= (nr) && (nr) <= MAXRESULTS, \
             "invalid number of results"))

#endif
