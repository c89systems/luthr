#ifndef LUTHR_CLI_TASKS_H
#define LUTHR_CLI_TASKS_H

#include "runtime/lcli.h"

extern LuthrCliInterrupt luthr_cli_interrupt;
void luthr_cli_preload_tasks(lua_State *L);
int luthr_cli_tasks_running(void);

#endif
