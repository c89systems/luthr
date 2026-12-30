/* Concurrent collection pacing. See Copyright Notice in lua.h */
#ifndef lpacer_h
#define lpacer_h

#include "lua.h"
#include "llimits.h"

struct global_State;

/* Count net growth, include snapshot returns, or also publish host
** allocation sooner when a minor sweep starts close to the goal. */
enum { LUA_PACE_NET, LUA_PACE_GROSS, LUA_PACE_EARLY };

typedef struct LuaGCPacer {
  l_mem goal;  /* soft target, independent of explicit step work quotas */
  l_mem sweep_slack;  /* extra bytes of growth with single-batch assists */
  l_mem hard;  /* atomic logical byte limit for forced completion */
  l_mem start;
  l_mem nursery_spent;  /* atomic maximum private charge across slots */
  lu_mem expected;
  lu_mem work;  /* atomic shared credit: scans and sweeps already completed */
  lu_mem previous;
  unsigned nursery_slots;  /* atomic count of slots reporting a full quantum */
  unsigned nursery_scans;  /* atomic quota shared by all local collectors */
  unsigned parallelism;  /* observed simultaneous admissions, under quiescence */
  unsigned sweep_mode;  /* fixed before publishing the sweep */
} LuaGCPacer;

LUAI_FUNC void luaP_init (struct global_State *g);
LUAI_FUNC void luaP_idle (struct global_State *g);
LUAI_FUNC void luaP_finish (struct global_State *g);
LUAI_FUNC void luaP_begin (struct global_State *g);
LUAI_FUNC void luaP_minorsweep (struct global_State *g);
/* Completed batches publish credit before releasing their participation. */
LUAI_FUNC void luaP_work (struct global_State *g, lu_mem work);
LUAI_FUNC lu_mem luaP_budget (lua_State *L, lu_mem requested);
LUAI_FUNC lu_mem luaP_sweepbudget (lua_State *L, lu_mem requested);
LUAI_FUNC void luaP_nursery (lua_State *L, l_mem bytes);
LUAI_FUNC void luaP_spend (struct global_State *g, l_mem bytes);

#endif
