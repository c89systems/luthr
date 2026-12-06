#ifndef LUTHR_CLI_TASKS_H
#define LUTHR_CLI_TASKS_H

#include "lua.h"

void luthr_cli_preload_tasks(lua_State *L);
void luthr_cli_reset_interrupt(void);
int luthr_cli_interrupt_tasks(void);

#endif
