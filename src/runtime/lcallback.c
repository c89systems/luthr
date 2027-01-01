/* Registered callback entry and roots. See Copyright Notice in lua.h */
#define lcallback_c
#define LUA_CORE
#include "lprefix.h"

#include <string.h>
#include "lapi.h"
#include "laccess.h"
#include "lcallback.h"
#include "ldebug.h"
#include "ldo.h"
#include "lgc.h"
#include "lstate.h"
#include "lscheduler.h"
#include "lmem.h"
#include "lstring.h"
#include "ltask.h"

#ifndef LUA_CALLBACK_SLOT_HINT
#define LUA_CALLBACK_SLOT_HINT 1
#endif
_Static_assert(LUA_CALLBACK_SLOT_HINT == 0 || LUA_CALLBACK_SLOT_HINT == 1,
               "callback slot hint must be 0 or 1");

#if LUA_CALLBACK_SLOT_HINT
/* Providers may outlive registrations. Only reuse a hint for the same
** live registration, even when the allocator recycles its address. */
static uint64_t sequence;
static uint64_t newstamp (void) {
  uint64_t id = __atomic_load_n(&sequence, __ATOMIC_RELAXED);
  for (;;) {
    if (id == UINT64_MAX) return 0;  /* never reuse a stamp */
    if (__atomic_compare_exchange_n(&sequence, &id, id + 1, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      return id + 1;
  }
}
#endif

static void createthread (lua_State *L, void *context) {
  LuaCallback *callback = cast(LuaCallback *, context);
  LuaWorldScope scope;
  luaD_checkstack(L, 3);
  scope = luaW_detach(L);
  callback->builder = lua_newthread(L);
  callback->first.thread = LUA_CALLBACK_STACK_SPARES == 0 ? callback->builder
                                                        : lua_newthread(L);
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
    if (LUA_CALLBACK_STACK_SPARES != 0)
      __atomic_store_n(&callback->first.thread->callback_owner, callback,
                       __ATOMIC_RELAXED);
#if LUA_CALLBACK_SLOT_HINT
    callback->stamp = newstamp();
#endif
    callback->global = G(L);
    luaA_end(L, &access);
  }
  else {
    callback->first.thread = NULL;
    callback->close_error = NULL;
    setnilvalue(&callback->function);
    callback->builder = NULL;
  }
  L->top.p = restorestack(L, top);
  lua_unlock(L);
  return status;
}

struct Invocation {
  LuaTaskRoot *root;
  LuaCallbackSlot *slot;
  LuaCallback *callback;
  void (*invoke)(lua_State *, void *);
  void *context;
};

static int callbackpoll (struct Invocation *call) {
  LuaCallbackSlot *slot = call->slot;
  if (l_unlikely(slot->temporary))
    return __atomic_add_fetch(&call->callback->overflow_gc_calls, 1,
                             __ATOMIC_RELAXED) % LUA_NATIVE_WORK_SLICE == 0;
  if (++slot->gc_calls != LUA_NATIVE_WORK_SLICE) return 0;
  slot->gc_calls = 0;
  return 1;
}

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
  /* Admit the provider under this protected stack claim. The first
  ** native call can then withdraw directly into its private nursery. */
  if (call->root != NULL) {
    luaTK_begincallback(L, call->root, luaQ_current());
    luaTK_checkstop(L);
    /* A provider can create and discard private objects without ever
    ** executing a Lua instruction or accumulating shared allocation debt.
    ** Give active collection the same bounded work as a bytecode poll. */
    if (l_unlikely(callbackpoll(call))) {
      if (luaC_tracing(L)) luaC_polltrace(L);
      else if (luaC_sweeping(L)) luaC_pollsweep(L);
    }
  }
  luaD_checkstack(L, 3);
  function = L->top.p;
  setfvalue(s2v(L->top.p++), invoke);
  setpvalue(s2v(L->top.p++), call);
  setobj2s(L, L->top.p++, &call->callback->function);
#if !defined(HARDSTACKTESTS)
  /* Build invoke's stack, including its working copy of the function,
  ** before publishing the frame. The provider can start marshalling
  ** without rediscovering its context through the detached C API.
  ** Keep the trampoline for hooks, stack growth and nested calls. */
  if (call->root != NULL && getCcalls(L) < LUAI_MAXCCALLS - 1 &&
      L->stack_last.p - L->top.p > LUA_MINSTACK + 1) {
    NativeStackContext *native;
    luaD_checknativestack(L);
    setobj2s(L, L->top.p++, &call->callback->function);
    luaE_adjustcalls(L, nyci);
    native = luaW_trynativeframe(L, function, 1);
    if (native != NULL) {
      call->invoke(L, call->context);
      luaW_returnnative(L, NULL, native);
      if (l_unlikely(luaTK_hasstops(L))) luaTK_checkstop(L);
      luaD_poscall(L, L->ci, 0);
      luaE_adjustcalls(L, -cast(l_uint32, nyci));
      return;
    }
    luaE_adjustcalls(L, -cast(l_uint32, nyci));
    --L->top.p;
  }
#endif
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

#define CALLBACK_CLOSED (UINT64_C(1) << 32)

static LuaCallbackSlot *more (LuaCallback *callback) {
  return __atomic_load_n(&callback->first.next, __ATOMIC_ACQUIRE);
}

static LuaCallbackSlot *ownedslot (LuaCallback *callback, LuaExecution *token) {
  LuaCallbackSlot *slot = &callback->first;
  if (__atomic_load_n(&slot->owner, __ATOMIC_ACQUIRE) == token) return slot;
  for (slot = more(callback); slot != NULL; slot = slot->next)
    if (__atomic_load_n(&slot->owner, __ATOMIC_ACQUIRE) == token) return slot;
  for (slot = token->callback_overflow; slot != NULL; slot = slot->next)
    if (slot->thread->callback_owner == callback)
      return slot;
  return NULL;
}

#if LUA_CALLBACK_SLOT_HINT
static __thread struct {
  uint64_t stamp;
  LuaCallbackSlot *slot;
} hint;
#endif

static int claim (LuaCallbackSlot *slot, uint64_t lease) {
  return !(lease & 1) &&
    __atomic_compare_exchange_n(&slot->lease, &lease, lease + 1, 0,
                                 __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}

static void release (LuaCallbackSlot *slot) {
  uint64_t lease = __atomic_load_n(&slot->lease, __ATOMIC_RELAXED);
  lua_assert(lease & 1);
  __atomic_store_n(&slot->owner, NULL, __ATOMIC_RELAXED);
  __atomic_store_n(&slot->lease, lease + 1, __ATOMIC_RELEASE);
}

/* The low word counts extra stacks, including reservations in flight.
** Reserve growth before scheduler admission. A burst can never tie up
** more scheduler capacity than the registration allows. Steady-state
** calls only write their own slot. */
static int findslot (LuaCallback *callback, LuaCallbackSlot **result) {
  uint64_t previous = 0;
  unsigned previous_count = 0;
  for (;;) {
    LuaCallbackSlot *slot = &callback->first;
    uint64_t state, total = 0;
    unsigned count = 0;
    int stable = 1;
    do {
      uint64_t lease = __atomic_load_n(&slot->lease, __ATOMIC_SEQ_CST);
      if (!(lease & 1)) {
        if (claim(slot, lease)) {
          *result = slot;
          return LUA_OK;
        }
        stable = 0;
      }
      total += lease;
      count++;
      slot = slot == &callback->first ? more(callback) : slot->next;
    } while (slot != NULL);
    state = __atomic_load_n(&callback->admission, __ATOMIC_SEQ_CST);
    if (state & CALLBACK_CLOSED) return LUA_CB_REVOKED;
    if (state < callback->limit - 1) {
      if (__atomic_compare_exchange_n(&callback->admission, &state, state + 1,
                                       0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        return LUA_OK;  /* caller owns a new stack reservation */
      continue;
    }
    /* Two matching scans bracket a full reservation count. Monotonic
    ** leases distinguish a full pool from providers exchanging slots
    ** during a scan. A single stack needs only one observation. */
    if (stable && (callback->limit == 1 ||
                   (previous_count == count && total == previous)))
      return LUA_CB_CAPACITY;
    previous_count = stable ? count : 0;
    previous = total;
  }
}

/* Create on a private stack so another provider's Lua activation is
** never used as scratch space. Publish only after all fallible work. */
static void addslot (lua_State *L, void *context) {
  LuaCallbackEntry *entry = context;
  LuaCallback *callback = entry->callback;
  LuaCallbackSlot *slot = entry->slot;
  lua_State *thread;
  luaD_checkstack(L, 1);
  thread = luaE_newthread(L, 0, 0);
  if (slot == NULL) {
    LuaCallbackSlot *head = more(callback);
    unsigned index = head == NULL ? 1 : head->index + 1;
    slot = luaM_new(L, LuaCallbackSlot);
    *slot = (LuaCallbackSlot){.lease = 1, .index = index};
#if LUA_CALLBACK_STACK_SPARES > 1
    if (index < LUA_CALLBACK_STACK_SPARES)
      slot->next = head;
    else
#endif
      slot->temporary = 1;
  }
  slot->thread = thread;
  __atomic_store_n(&thread->callback_owner, callback, __ATOMIC_RELAXED);
  if (slot->temporary)
    __atomic_fetch_add(&thread->operation_roots, 1, __ATOMIC_RELEASE);
  else if (entry->slot == NULL)
    __atomic_store_n(&callback->first.next, slot, __ATOMIC_RELEASE);
  entry->slot = slot;
}

static int grow (LuaCallbackEntry *entry, char *error, size_t error_size) {
  LuaCallback *callback = entry->callback;
  lua_State *L = callback->builder;
  ptrdiff_t top;
  int status;
  lua_lock(L);
  top = savestack(L, L->top.p);
  status = luaD_pcall(L, addslot, entry, top, 0);
  if (status != LUA_OK) copyerror(L, error, error_size);
  L->top.p = restorestack(L, top);
  lua_unlock(L);
#if LUA_CALLBACK_SLOT_HINT
  if (status == LUA_OK && !entry->slot->temporary) {
    hint.stamp = callback->stamp;
    hint.slot = entry->slot;
  }
#endif
  return status;
}

/* Publish the reservation before checking for revocation. Destruction
** after provider acknowledgement sees either an outstanding builder or
** its published lease. Only recursive calls may borrow a live lease. */
int luaCB_enter (LuaCallback *callback, LuaExecution *current,
                 LuaCallbackEntry *entry) {
  int status;
  entry->callback = callback;
  entry->slot = NULL;
  entry->nested = 0;
  entry->discard = 0;
  if (__atomic_load_n(&callback->admission, __ATOMIC_ACQUIRE) & CALLBACK_CLOSED)
    return LUA_CB_REVOKED;
  if (current != NULL && (entry->slot = ownedslot(callback, current)) != NULL) {
    entry->nested = 1;
    return LUA_OK;
  }
#if LUA_CALLBACK_SLOT_HINT
  if (hint.stamp == callback->stamp && hint.stamp != 0 &&
      claim(hint.slot, __atomic_load_n(&hint.slot->lease, __ATOMIC_RELAXED)))
    entry->slot = hint.slot;
  else
#endif
  {
    status = findslot(callback, &entry->slot);
    if (status != LUA_OK || entry->slot == NULL) return status;
#if LUA_CALLBACK_SLOT_HINT
    hint.stamp = callback->stamp;
    hint.slot = entry->slot;
#endif
  }
  if (__atomic_load_n(&callback->admission, __ATOMIC_SEQ_CST) & CALLBACK_CLOSED) {
    release(entry->slot);
    return LUA_CB_REVOKED;
  }
  return LUA_OK;
}

/* A temporary slot never enters the shared probe list. Its operation root
** survives scheduler cleanup and is released only after the backing has
** stopped referring to the registration. Retained descriptors stay stable
** for provider hints even when a large coroutine must be replaced. */
static __attribute__((noinline, cold)) void discardstack (LuaCallbackEntry *entry) {
  LuaCallbackSlot *slot = entry->slot;
  lua_State *L = slot->thread;
  int temporary = slot->temporary;
  lua_lock(L);
  if (!temporary)
    __atomic_fetch_add(&L->operation_roots, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&L->callback_owner, NULL, __ATOMIC_RELAXED);
  /* The builder supplies an already rooted placeholder for an empty slot. */
  slot->thread = entry->callback->builder;
  if (temporary) luaM_free(L, slot);
  lua_unlock(L);
  __atomic_fetch_sub(&L->operation_roots, 1, __ATOMIC_RELEASE);
  if (temporary)
    __atomic_fetch_sub(&entry->callback->admission, 1, __ATOMIC_RELEASE);
  else release(slot);
}

void luaCB_leave (LuaCallbackEntry *entry) {
  if (entry->nested) return;
  if (entry->discard) discardstack(entry);
  else if (entry->slot != NULL) release(entry->slot);
  else __atomic_fetch_sub(&entry->callback->admission, 1, __ATOMIC_RELEASE);
}

int luaCB_invoke (LuaCallbackEntry *entry, LuaExecution *execution,
                 LuaTaskRoot *root,
                 void (*function)(lua_State *, void *), void *context,
                 char *error, size_t error_size) {
  LuaExecution *current = luaQ_current();
  NativeStackContext native = {0};
  NativeStackContext *previous = NULL, *source = NULL;
  struct Invocation call;
  LuaCallbackSlot *slot;
  LuaCallback *callback = entry->callback;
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
  if (current == NULL) {
    source = luaE_getnativestackcontext();
    execution->native_depth = 1;  /* already on a provider-owned native stack */
    native.limit = source->limit;
    native.overflow = source->overflow;
    native.execution = execution;
    previous = luaE_setnativestackcontext(&native);
  }
  if (entry->slot == NULL || entry->slot->thread == callback->builder) {
    status = grow(entry, error, error_size);
    if (status != LUA_OK) goto done;
  }
  slot = entry->slot;
  LuaExecution *owner = current != NULL ? current : execution;
  if (!entry->nested)
    __atomic_store_n(&slot->owner, owner, __ATOMIC_RELEASE);
  int temporary = !entry->nested && slot->temporary;
  if (l_unlikely(temporary)) {
    slot->next = owner->callback_overflow;
    owner->callback_overflow = slot;
  }
  if (current == NULL && execution->scheduler != NULL)
    luaSC_callbackhome(execution, entry);
  L = slot->thread;
  call.root = root;
  call.slot = slot;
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
  if (root != NULL) luaTK_endcallback(L, root, status);
  L->callback_active--;
  /* Exposing the coroutine can attach arbitrary Lua state to its identity.
  ** Owner-local allocation leases can also outgrow the backing estimate. */
  if (l_unlikely(!entry->nested &&
      (LUA_CALLBACK_STACK_SPARES == 0 || temporary ||
       __atomic_load_n(&L->thread_exposed, __ATOMIC_RELAXED) || gethookmask(L) ||
       stacksize(L) > 1024 || L->call_bytes > 8 * 1024 ||
       L->allocation != NULL || L->storage_bytes != 0)))
    entry->discard = 1;
  lua_unlock(L);
  if (l_unlikely(temporary)) owner->callback_overflow = slot->next;
 done:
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
  __atomic_fetch_or(&callback->admission, CALLBACK_CLOSED, __ATOMIC_SEQ_CST);
}

static int busy (LuaCallback *callback) {
  LuaCallbackSlot *slot;
  uint64_t admission = __atomic_load_n(&callback->admission, __ATOMIC_ACQUIRE);
  unsigned extra = 0;
  for (slot = &callback->first; slot != NULL;
       slot = slot == &callback->first ? more(callback) : slot->next) {
    if (__atomic_load_n(&slot->lease, __ATOMIC_SEQ_CST) & 1) return 1;
    if (slot != &callback->first) extra++;
  }
  return extra != cast_uint(admission);  /* unpublished reservations */
}

int luaCB_destroy (lua_State *L, LuaCallback *callback) {
  LuaCallbackSlot *slot;
  LuaObjectScope access;
  uint64_t admission = __atomic_load_n(&callback->admission, __ATOMIC_ACQUIRE);
  if (busy(callback)) return LUA_CB_PENDING;
  if (!(admission & CALLBACK_CLOSED) || callback->global != G(L))
    return LUA_CB_INVALID;
  callback->global = NULL;
  /* Retain every root until its stack no longer references the registration. */
  for (slot = &callback->first; slot != NULL; slot = slot->next) {
    if (slot->thread == callback->builder) continue;
    luaX_lockpair(L, slot->thread);
    __atomic_store_n(&slot->thread->callback_owner, NULL, __ATOMIC_RELAXED);
    luaX_unlockpair(L, slot->thread);
  }
  lua_lock(L);
  luaA_beginlock(L, &G(L)->callbacks_access, &access);
  *callback->previous = callback->next;
  if (callback->next != NULL)
    callback->next->previous = callback->previous;
  callback->previous = NULL;
  callback->next = NULL;
  callback->first.thread = NULL;
  callback->builder = NULL;
  callback->close_error = NULL;
  setnilvalue(&callback->function);
  luaA_end(L, &access);
  while ((slot = callback->first.next) != NULL) {
    callback->first.next = slot->next;
    luaM_free(L, slot);
  }
  lua_unlock(L);
  return LUA_OK;
}
