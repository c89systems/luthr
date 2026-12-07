/* Private interface between the interpreter and its runtime library. */
#ifndef lcli_h
#define lcli_h

#include <signal.h>
#include "lua.h"

typedef struct LuthrCliInterrupt {
  volatile sig_atomic_t requested;
  lua_Hook hook;
} LuthrCliInterrupt;

/* Set by the interpreter before running any user code. */
LUA_API void luthr_cli_set_interrupt_state (lua_State *L,
                                         const LuthrCliInterrupt *interrupt);

#endif
