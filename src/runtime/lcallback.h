/* Private registered native callbacks. See Copyright Notice in lua.h */
#ifndef lcallback_h
#define lcallback_h

#include "lexec.h"
#include "lobject.h"

/* Negative results describe registration/admission; nonnegative results are
** ordinary Lua protected-call statuses. Storage outlives provider acknowledgment
** and all entered calls. Destroy is not acknowledgment from a native provider. */
enum {
  LUA_CB_REVOKED = -1,
  LUA_CB_CAPACITY = -2,
  LUA_CB_PENDING = -3,
  LUA_CB_INVALID = -4
};

#ifndef LUA_CALLBACK_STACK_SPARES
#define LUA_CALLBACK_STACK_SPARES 8
#endif
_Static_assert(LUA_CALLBACK_STACK_SPARES >= 0 && LUA_CALLBACK_STACK_SPARES <= 32,
               "callback stack reserve must be between 0 and 32");

/* Only the holder runs the stack. The owner token identifies same-execution
** recursion. A provider hint only influences the first probe. */
typedef struct LuaCallbackSlot {
  lua_State *thread;
  struct LuaCallbackSlot *next;
  /* The allocator need not provide cache-line alignment. Keep lease
  ** traffic away from adjacent slots and shared registration metadata. */
  char padding[64];
  LuaExecution *owner;
  uint64_t lease;  /* odd while in use, advances on every reservation */
  unsigned index;
  unsigned gc_calls;  /* collection cadence survives stack replacement */
  unsigned temporary;  /* rooted only for the current entry */
  char tail_padding[64 - sizeof(unsigned)];
} LuaCallbackSlot;

typedef struct LuaCallback {
  struct LuaCallback *next;
  struct LuaCallback **previous;
  TValue function;
  TString *close_error;
  LuaCallbackSlot first;
  lua_State *builder;  /* private stack for protected growth under its gate */
  uint64_t stamp;  /* unique identity for provider-local hints */
  unsigned limit, home;
  unsigned overflow_gc_calls;  /* shared by temporary slots */
  struct global_State *global;  /* immutable from registration to teardown */
  const void *policy_settings;  /* registration-owned options for foreign entries */
  uint64_t admission;  /* extra stacks reserved or published, plus closure bit */
} LuaCallback;

/* The function on top is retained without consumption. Zero selects one
** admitted outer entry. Same-carrier nested calls share their outer entry. */
LUAI_FUNC int luaCB_init (lua_State *L, LuaCallback *callback, unsigned limit);
/* invoke receives a copy of the registered function on top and may use ordinary
** Lua APIs. Its entire invocation, including marshalling and cleanup, is
** protected. It cannot yield through this synchronous native boundary.
** Closing its registered coroutine while active returns LUA_ERRRUN without
** abandoning the callback; revoke/destroy govern registration lifetime.
** An adapter must contain foreign exceptions and non-Lua nonlocal exits.
** A foreign caller supplies a quiescent execution with scheduler hooks; an
** already attached caller supplies NULL or its current execution. */
typedef struct LuaCallbackEntry {
  LuaCallback *callback;
  LuaCallbackSlot *slot;
  int nested, discard;
} LuaCallbackEntry;

LUAI_FUNC int luaCB_enter (LuaCallback *callback, LuaExecution *current,
                           LuaCallbackEntry *entry);
LUAI_FUNC void luaCB_leave (LuaCallbackEntry *entry);
LUAI_FUNC int luaCB_invoke (LuaCallbackEntry *entry, LuaExecution *execution,
                            struct LuaTaskRoot *root,
                            void (*invoke)(lua_State *, void *), void *context,
                            char *error, size_t error_size);

/* Unscheduled drivers hold the registration just for the protected call.
** The scheduler extends the same lease across policy and task cleanup. */
l_sinline int luaCB_call (LuaCallback *callback, LuaExecution *execution,
                          void (*invoke)(lua_State *, void *), void *context,
                          char *error, size_t error_size) {
  LuaCallbackEntry entry;
  int status;
  if (error_size && error != NULL) error[0] = '\0';
  status = luaCB_enter(callback, luaQ_current(), &entry);
  if (status == LUA_OK) {
    status = luaCB_invoke(&entry, execution, NULL, invoke, context, error, error_size);
    luaCB_leave(&entry);
  }
  return status;
}
LUAI_FUNC void luaCB_revoke (LuaCallback *callback);
/* Call only after the provider has acknowledged that no future entry can start.
** An admitted call returns PENDING without waiting or dropping roots. */
LUAI_FUNC int luaCB_destroy (lua_State *L, LuaCallback *callback);

#endif
