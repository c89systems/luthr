/* Registered callback entry and roots. See Copyright Notice in lua.h */
#define lcallback_c
#define LUA_CORE
#include "lprefix.h"

#include <string.h>
#include "lapi.h"
#include "laccess.h"
#include "lcallback.h"
#include "ldo.h"
#include "lstate.h"
#include "lstring.h"
#include "ltask.h"

static void createthread (lua_State *L, void *context) {
  LuaCallback *callback = cast(LuaCallback *, context);
  LuaWorldScope scope;
  luaD_checkstack(L, 2);
  scope = luaW_detach(L);
  callback->thread = lua_newthread(L);
  luaW_attach(L, scope);
  callback->close_error =
    luaS_newliteral(L, "cannot close an active registered callback");
  setsvalue2s(L, L->top.p++, callback->close_error);
}

int luaCB_init (lua_State *L, LuaCallback *callback, unsigned limit) {
  int status;
  ptrdiff_t top;
  memset(callback, 0, sizeof(*callback));
  setnilvalue(&callback->function);
  lua_lock(L);
  if (L->top.p <= L->ci->func.p + 1 ||
      !ttisfunction(s2v(L->top.p - 1))) {
    lua_unlock(L);
    return LUA_CB_INVALID;
  }
  if (pthread_mutex_init(&callback->mutex, NULL) != 0) {
    lua_unlock(L);
    return LUA_ERRMEM;
  }
  if (pthread_cond_init(&callback->changed, NULL) != 0) {
    luaX_checksync(pthread_mutex_destroy(&callback->mutex));
    lua_unlock(L);
    return LUA_ERRMEM;
  }
  callback->limit = limit == 0 ? 1 : limit;
  luaA_sharevalue(L, s2v(L->top.p - 1));
  setobj(L, &callback->function, s2v(L->top.p - 1));
  top = savestack(L, L->top.p);
  status = luaD_pcall(L, createthread, callback, top, 0);
  if (status == LUA_OK) {
    LuaObjectScope access;
    luaA_beginlock(L, &G(L)->callbacks_access, &access);
    callback->next = G(L)->callbacks;
    callback->previous = &G(L)->callbacks;
    if (callback->next != NULL)
      callback->next->previous = &callback->next;
    G(L)->callbacks = callback;
    callback->thread->callback_owner = callback;
    callback->ready = 1;
    luaA_end(L, &access);
  }
  else {
    callback->thread = NULL;
    callback->close_error = NULL;
    setnilvalue(&callback->function);
    luaX_checksync(pthread_cond_destroy(&callback->changed));
    luaX_checksync(pthread_mutex_destroy(&callback->mutex));
  }
  L->top.p = restorestack(L, top);
  lua_unlock(L);
  return status;
}

struct Invocation {
  LuaCallback *callback;
  void (*invoke)(lua_State *, void *);
  void *context;
};

static int invoke (lua_State *L) {
  struct Invocation *call = cast(struct Invocation *, lua_touserdata(L, 1));
  lua_pushvalue(L, 2);
  call->invoke(L, call->context);
  /* Provider marshalling can itself be opaque work. A stop requested while
  ** it blocks is delivered only after that activation returns on its owner. */
  if (l_unlikely(luaTK_hasstops(L))) {
    lua_lock(L);
    luaTK_checkstop(L);
    lua_unlock(L);
  }
  return 0;
}

static void protectedinvoke (lua_State *L, void *context) {
  struct Invocation *call = cast(struct Invocation *, context);
  StkId function;
  luaD_checkstack(L, 3);
  function = L->top.p;
  setfvalue(s2v(L->top.p++), invoke);
  setpvalue(s2v(L->top.p++), call);
  setobj2s(L, L->top.p++, &call->callback->function);
  luaD_callnoyield(L, function, 0);
}

static void copyerror (lua_State *L, char *error, size_t size) {
  const char *message = "Lua callback failed with a non-string error";
  size_t length = strlen(message);
  if (size == 0)
    return;
  if (ttisstring(s2v(L->top.p - 1))) {
    TString *string = tsvalue(s2v(L->top.p - 1));
    message = getstr(string);
    length = tsslen(string);
  }
  if (length >= size)
    length = size - 1;
  memcpy(error, message, length);
  error[length] = '\0';
}

/* The active provider can enter again while the oldest waiter wakes up.
** Bound that window even if the OS has descheduled the waiter. Once it
** runs, the next release belongs to it regardless of the remaining budget. */
enum { MAX_BYPASS = 32, HANDOFF_SPINS = 32 };

typedef struct CallbackWaiter {
  struct CallbackWaiter *next;
  pthread_cond_t *changed;
  int notified, polling;
} CallbackWaiter;

/* Only the notified queue head can poll, and only after losing a race
** with a new arrival. The atomic hint shortens the poll. The mutex
** protects ownership, queue links, revocation and every wait predicate. */
static void pollhandoff (LuaCallback *callback, CallbackWaiter *head) {
  lua_assert(callback->tail->next == head && callback->depth != 0);
  callback->passes = MAX_BYPASS;
  __atomic_store_n(&head->polling, 1, __ATOMIC_RELAXED);
  luaX_checksync(pthread_mutex_unlock(&callback->mutex));
  for (unsigned i = 0; i < HANDOFF_SPINS; ++i) {
    if (!__atomic_load_n(&head->polling, __ATOMIC_RELAXED)) break;
    lua_spinpause();
  }
  luaX_checksync(pthread_mutex_lock(&callback->mutex));
  __atomic_store_n(&head->polling, 0, __ATOMIC_RELAXED);
}

/* Each queued provider lends its stack record to a circular FIFO. The
** first waiter uses the registration condition. Additional waiters can
** share it too if a private condition is unavailable. Keep both records
** off the provider stack during recursive callbacks and Lua execution. */
static __attribute__((noinline)) void waitentry (LuaCallback *callback) {
  pthread_cond_t local;
  CallbackWaiter wait = { &wait, &callback->changed, 0, 0 };
  if (callback->tail == NULL)
    luaX_checksync(pthread_cond_broadcast(&callback->changed));
  else {
    if (pthread_cond_init(&local, NULL) == 0) wait.changed = &local;
    wait.next = callback->tail->next;
    callback->tail->next = &wait;
  }
  callback->tail = &wait;
  callback->waiters++;
  while (!callback->revoked &&
         (callback->depth != 0 || callback->tail->next != &wait)) {
    if (wait.notified) {
      pollhandoff(callback, &wait);
      if (callback->depth == 0 || callback->revoked) break;
    }
    wait.notified = 0;
    luaX_checksync(pthread_cond_wait(wait.changed, &callback->mutex));
  }
  callback->waiters--;
  if (!callback->revoked) {
    if (callback->tail == &wait) callback->tail = NULL;
    else callback->tail->next = wait.next;
    callback->passes = 0;
  }
  if (wait.changed == &local) luaX_checksync(pthread_cond_destroy(&local));
}

static void wakeentry (CallbackWaiter *head) {
  if (__atomic_load_n(&head->polling, __ATOMIC_RELAXED))
    __atomic_store_n(&head->polling, 0, __ATOMIC_RELAXED);
  else if (!head->notified) {
    head->notified = 1;
    luaX_checksync(pthread_cond_broadcast(head->changed));
  }
}

/* The caller holds the admission mutex. A foreign provider cannot be
** nested. Its stack override is installed only after the wait succeeds. */
static int enterregistration (LuaCallback *callback, LuaExecution *current) {
  if (callback->revoked) return LUA_CB_REVOKED;
  if (current != NULL && callback->depth != 0 &&
      luaQ_isowner(&callback->owner) &&
      pthread_equal(callback->carrier, pthread_self())) {
    callback->depth++;
    return LUA_OK;
  }
  if (callback->entries == callback->limit) return LUA_CB_CAPACITY;
  callback->entries++;
  if (callback->depth != 0 || callback->passes == MAX_BYPASS) {
    waitentry(callback);
    if (callback->revoked) {
      callback->entries--;
      return LUA_CB_REVOKED;
    }
  }
  else if (callback->tail != NULL) callback->passes++;
  lua_assert(callback->depth == 0);
  callback->depth = 1;
  return LUA_OK;
}

int luaCB_call (LuaCallback *callback, LuaExecution *execution,
                 void (*function)(lua_State *, void *), void *context,
                 char *error, size_t error_size) {
  LuaExecution *current = luaQ_current();
  NativeStackContext native = {0};
  NativeStackContext *previous = NULL, *source = NULL;
  struct Invocation call;
  lua_State *L;
  ptrdiff_t top;
  int status;
  if (error_size != 0) {
    if (error == NULL)
      return LUA_CB_INVALID;
    error[0] = '\0';
  }
  if (function == NULL)
    return LUA_CB_INVALID;
  if (current == NULL) {
    if (execution == NULL || execution->managed_depth != 0 ||
        execution->native_depth != 0 || execution->pin_depth != 0 ||
        execution->trusted != NULL ||
        execution->protected != NULL ||
        __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE) != NULL)
      return LUA_CB_INVALID;
  }
  else if ((execution != NULL && execution != current) ||
           current->managed_depth != 0 || current->native_depth == 0)
    return LUA_CB_INVALID;
  luaX_checksync(pthread_mutex_lock(&callback->mutex));
  status = enterregistration(callback, current);
  if (status != LUA_OK) {
    luaX_checksync(pthread_mutex_unlock(&callback->mutex));
    return status;
  }
  if (current == NULL) {
    source = luaE_getnativestackcontext();
    execution->native_depth = 1;  /* already on a provider-owned native stack */
    native.limit = source->limit;
    native.overflow = source->overflow;
    native.execution = execution;
    previous = luaE_setnativestackcontext(&native);
  }
  if (callback->depth == 1) {
    luaQ_setowner(&callback->owner);
    callback->carrier = pthread_self();
  }
  luaX_checksync(pthread_mutex_unlock(&callback->mutex));
  L = callback->thread;
  call.callback = callback;
  call.invoke = function;
  call.context = context;
  lua_lock(L);
  L->callback_active++;
  top = savestack(L, L->top.p);
  status = luaD_pcall(L, protectedinvoke, &call, top, 0);
  if (status != LUA_OK)
    copyerror(L, error, error_size);
  L->top.p = restorestack(L, top);
  L->callback_active--;
  lua_unlock(L);
  luaX_checksync(pthread_mutex_lock(&callback->mutex));
  if (--callback->depth == 0) {
    callback->entries--;
    if (callback->tail != NULL) wakeentry(callback->tail->next);
  }
  luaX_checksync(pthread_mutex_unlock(&callback->mutex));
  if (source != NULL) {
    lua_assert(execution->managed_depth == 0 && execution->native_depth == 1 &&
               execution->protected == NULL && execution->pin_depth == 0 &&
               execution->trusted == NULL &&
               native.coroutine_scopes == NULL);
    execution->native_depth = 0;
    luaE_setnativestackcontext(previous);
    /* A provider runs on its original native stack. Retain a discovered
    ** bound there, never on the registration or another carrier. Leave
    ** failures retryable and keep overflow recovery invocation-local. */
    if (native.limit != source->limit && native.limit != UINTPTR_MAX)
      source->limit = native.limit;
  }
  return status;
}

void luaCB_revoke (LuaCallback *callback) {
  luaX_checksync(pthread_mutex_lock(&callback->mutex));
  callback->revoked = 1;
  /* Detach the entire ring before any provider can retire its record. */
  if (callback->tail != NULL) {
    CallbackWaiter *next = callback->tail;
    do {
      next = next->next;
      if (next->changed != &callback->changed)
        luaX_checksync(pthread_cond_signal(next->changed));
    } while (next != callback->tail);
    callback->tail = NULL;
  }
  luaX_checksync(pthread_cond_broadcast(&callback->changed));
  luaX_checksync(pthread_mutex_unlock(&callback->mutex));
}

int luaCB_destroy (lua_State *L, LuaCallback *callback) {
  lua_State *thread;
  LuaObjectScope access;
  luaX_checksync(pthread_mutex_lock(&callback->mutex));
  if (!callback->revoked || !callback->ready || G(L) != G(callback->thread)) {
    luaX_checksync(pthread_mutex_unlock(&callback->mutex));
    return LUA_CB_INVALID;
  }
  if (callback->entries != 0 || callback->depth != 0) {
    luaX_checksync(pthread_mutex_unlock(&callback->mutex));
    return LUA_CB_PENDING;
  }
  callback->ready = 0;
  thread = callback->thread;
  luaX_checksync(pthread_mutex_unlock(&callback->mutex));
  luaX_lockpair(L, thread);
  luaA_beginlock(L, &G(L)->callbacks_access, &access);
  *callback->previous = callback->next;
  if (callback->next != NULL)
    callback->next->previous = callback->previous;
  callback->previous = NULL;
  callback->next = NULL;
  callback->thread = NULL;
  thread->callback_owner = NULL;
  callback->close_error = NULL;
  setnilvalue(&callback->function);
  luaA_end(L, &access);
  luaX_unlockpair(L, thread);
  luaX_checksync(pthread_cond_destroy(&callback->changed));
  luaX_checksync(pthread_mutex_destroy(&callback->mutex));
  return LUA_OK;
}
