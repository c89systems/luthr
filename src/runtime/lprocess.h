/* POSIX shell processes owned by the VM. See Copyright Notice in lua.h */
#ifndef lprocess_h
#define lprocess_h

#include "lua.h"
#include "llimits.h"

#if defined(LUA_USE_POSIX)
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

struct LuaTaskRoot;
typedef struct LuaProcess {
  struct LuaProcess *next, **link;
  struct LuaTaskRoot *waiter_task;  /* synchronous CLI group command */
  FILE *stream;  /* non-NULL for VM-owned pipe records */
  pid_t pid;
  int descriptor;
  int shell_exited;
  int terminal_blocked;
  uint64_t check_at;
} LuaProcess;

struct global_State;
LUAI_FUNC int luaPR_managedpipe (lua_State *);
LUAI_FUNC l_noret luaPR_exit (lua_State *, int);
/* Returns whether the current task owns the command. */
LUAI_FUNC int luaPR_execute (lua_State *, const char *, int *);
LUAI_FUNC FILE *luaPR_popen (const char *, const char *);
LUAI_FUNC LuaProcess *luaPR_open (lua_State *, const char *, const char *);
LUAI_FUNC int luaPR_close (lua_State *, LuaProcess *);
LUAI_FUNC void luaPR_closeall (lua_State *);
/* Caller holds world.mutex; PID reservations are still live. */
LUAI_FUNC void luaPR_stop (struct global_State *);
LUAI_FUNC void luaPR_stopowner (struct LuaTaskRoot *);
#endif

#endif
