/* POSIX shell processes owned by the VM. See Copyright Notice in lua.h */
#ifndef lprocess_h
#define lprocess_h

#include "lua.h"
#include "llimits.h"

#if defined(LUA_USE_POSIX)
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

typedef struct LuaProcess {
  struct LuaProcess *next, **link;
  pid_t pid;
  int descriptor;
  int shell_exited;
  uint64_t read_check_at;
} LuaProcess;

struct global_State;
LUAI_FUNC int luaPR_managed (void);
LUAI_FUNC l_noret luaPR_exit (lua_State *, int);
LUAI_FUNC int luaPR_execute (lua_State *, const char *);
#if defined(__APPLE__)
LUAI_FUNC int luaPR_system (const char *);
#endif
LUAI_FUNC FILE *luaPR_popen (const char *, const char *);
LUAI_FUNC FILE *luaPR_open (lua_State *, LuaProcess *, const char *, const char *);
LUAI_FUNC int luaPR_wait (lua_State *, LuaProcess *);
/* Caller holds world.mutex; PID reservations are still live. */
LUAI_FUNC void luaPR_stop (struct global_State *);
#endif

#endif
