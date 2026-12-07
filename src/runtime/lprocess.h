/* POSIX shell processes owned by the VM. See Copyright Notice in lua.h */
#ifndef lprocess_h
#define lprocess_h

#include "lua.h"
#include "llimits.h"

#if defined(LUA_USE_POSIX)
#include <signal.h>
#include <stdio.h>
#include <sys/types.h>

typedef struct LuaProcess {
  struct LuaProcess *next, **link;
  pid_t pid;
} LuaProcess;

typedef struct LuaPipeSignal {
  sigset_t previous;
  int restore, pending;
} LuaPipeSignal;

struct global_State;
LUAI_FUNC int luaPR_managed (void);
LUAI_FUNC int luaPR_execute (lua_State *, const char *);
LUAI_FUNC FILE *luaPR_popen (const char *, const char *);
LUAI_FUNC FILE *luaPR_open (lua_State *, LuaProcess *, const char *, const char *);
LUAI_FUNC int luaPR_wait (lua_State *, LuaProcess *);
/* Guard one stdio operation on the current native thread. */
LUAI_FUNC void luaPR_blockpipe (LuaPipeSignal *);
LUAI_FUNC void luaPR_restorepipe (const LuaPipeSignal *, int);
/* Caller holds world.mutex; PID reservations are still live. */
LUAI_FUNC void luaPR_stop (struct global_State *);
#endif

#endif
