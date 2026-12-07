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
/* NULL begins a CLI group. A status pointer ends it after task retirement
** and receives the requested exit code if the call returns nonzero. */
LUA_API int luthr_cli_group_exit_status (lua_State *L, int *status);

struct luthr_lua_scheduler;
struct luthr_lua_task;
/* The first group task to fail is recorded before its error cleanup. */
LUA_API struct luthr_lua_task *luthr_cli_group_failure (
    struct luthr_lua_scheduler *scheduler);

#endif
