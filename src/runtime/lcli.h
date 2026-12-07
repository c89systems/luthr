/* Private interface between the interpreter and its runtime library. */
#ifndef lcli_h
#define lcli_h

#include <signal.h>
#include "lua.h"

typedef struct LuthrCliInterrupt {
  volatile sig_atomic_t requested;
  lua_Hook hook;
} LuthrCliInterrupt;

static inline int luthr_cli_take_interrupt (LuthrCliInterrupt *interrupt) {
  return __atomic_exchange_n(&interrupt->requested, 0, __ATOMIC_ACQ_REL) != 0;
}

/* Set by the interpreter before running any user code. */
LUA_API void luthr_cli_set_interrupt_state (lua_State *L,
                                         LuthrCliInterrupt *interrupt);

#endif
