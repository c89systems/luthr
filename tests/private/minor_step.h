#ifndef LUTHR_TEST_MINOR_STEP_H
#define LUTHR_TEST_MINOR_STEP_H

#include "require.h"
#include <lgc.h>
#include <lstate.h>

/* In these fixtures no other thread starts the next cycle. An explicit
 * young step must finish the one it joins, or skip when there is no work.
 * A second request or a count query could finish marking on its behalf. */
static int minor_step(lua_State *L) {
  require(luaC_kind(G(L)) == KGC_GENMINOR);
  int result = lua_gc(L, LUA_GCSTEP, (size_t)0);
  require(result >= 0);
  require(!luaC_tracing(L) && !luaC_sweeping(L));
  return result;
}

#endif
