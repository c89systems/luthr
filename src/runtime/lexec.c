/* Private task execution transitions. See Copyright Notice in lua.h */
#define lexec_c
#define LUA_CORE
#include "lprefix.h"
#include "lapi.h"
#include "laccess.h"
#include "lauxlib.h"
#include "lcli.h"
#include "lexec.h"
#include "lscheduler.h"
#include "lstate.h"
#include "ltask.h"
#include <errno.h>
#include <stdlib.h>

LUA_API void luthr_cli_set_interrupt_state (lua_State *L,
                                         LuthrCliInterrupt *interrupt) {
  G(L)->cli_interrupt = interrupt;
}

LUA_API int luthr_cli_group_exit_status (lua_State *L, int *status) {
  global_State *g = G(L);
  int requested = 0;
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  g->cli_group_active = (status == NULL);
  if (status != NULL && g->cli_exit_requested) {
    *status = g->cli_exit_status;
    requested = 1;
  }
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  return requested;
}

void luaQ_requestcliexit (lua_State *L, int status) {
  global_State *g = G(L);
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  if (!g->cli_group_active) {
    luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
    return;
  }
  if (!g->cli_exit_requested) {
    g->cli_exit_status = status;
    g->cli_exit_requested = 1;
  }
  __atomic_store_n(&g->task_vm_closing, 1, __ATOMIC_RELEASE);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  luaTK_shutdown(g);
  lua_lock(L);
  if (luaTK_pendingstop(L) != NULL) luaTK_throwstop(L);
  lua_unlock(L);
  luaL_error(L, "VM exit requested");
}

int luaQ_initmonotoniccond (pthread_cond_t *condition) {
#if defined(__APPLE__)
  return pthread_cond_init(condition, NULL);
#else
  pthread_condattr_t attributes;
  int status = pthread_condattr_init(&attributes);
  if (status == 0) {
    status = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (status == 0) status = pthread_cond_init(condition, &attributes);
    luaX_checksync(pthread_condattr_destroy(&attributes));
  }
  return status;
#endif
}

#if defined(__APPLE__)
int luaQ_timedwait (pthread_cond_t *condition, pthread_mutex_t *mutex,
                    const struct timespec *deadline) {
  struct timespec now, remaining;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return errno;
  if (deadline->tv_sec < now.tv_sec ||
      (deadline->tv_sec == now.tv_sec && deadline->tv_nsec <= now.tv_nsec))
    return ETIMEDOUT;
  remaining.tv_sec = deadline->tv_sec - now.tv_sec;
  remaining.tv_nsec = deadline->tv_nsec - now.tv_nsec;
  if (remaining.tv_nsec < 0) {
    remaining.tv_sec--;
    remaining.tv_nsec += 1000000000;
  }
  return pthread_cond_timedwait_relative_np(condition, mutex, &remaining);
}
#endif

LuaExecution *luaQ_current (void) {
  return luaE_getnativestackcontext()->execution;
}

static void checkcarrier (LuaExecution *execution) {
  /* A driver that ignores an accepted routing reservation must never enter
  ** foreign code on a different carrier. This is a private driver violation. */
  if (execution->pin_depth != 0 &&
      !pthread_equal(execution->pinned_carrier, pthread_self())) abort();
}

int luaQ_pincarrier (LuaCarrierPin *pin) {
  LuaExecution *execution = luaQ_current();
  if (pin->active) return LUA_PIN_INVALID;
  if (execution != NULL) {
    if (execution->pin_depth == ~0u) return LUA_PIN_OVERFLOW;
    if (execution->pin_depth != 0) {
      if (!pthread_equal(execution->pinned_carrier, pthread_self()))
        return LUA_PIN_INVALID;
    }
    else {
      if (execution->pin_carrier == NULL || execution->unpin_carrier == NULL ||
          !execution->pin_carrier(execution)) return LUA_PIN_UNAVAILABLE;
      execution->pinned_carrier = pthread_self();
    }
    execution->pin_depth++;
  }
  pin->execution = execution;
  pin->carrier = pthread_self();
  pin->active = 1;
  return LUA_OK;
}

int luaQ_pinowner (const LuaCarrierPin *pin) {
  return pin->active && pin->execution == luaQ_current() &&
         pthread_equal(pin->carrier, pthread_self());
}

int luaQ_unpincarrier (LuaCarrierPin *pin) {
  LuaExecution *execution = luaQ_current();
  if (!luaQ_pinowner(pin)) return LUA_PIN_INVALID;
  if (execution != NULL) {
    lua_assert(execution->pin_depth != 0);
    checkcarrier(execution);
    if (--execution->pin_depth == 0) execution->unpin_carrier(execution);
  }
  pin->active = 0;
  return LUA_OK;
}

void luaQ_entermanaged (lua_State *L, LuaExecution *execution) {
  if (execution != NULL) {
    checkcarrier(execution);
    if (execution->managed_depth == 0) {
      /* Admission may park before taking the state gate. A slot already
      ** assigned to this execution needs no scheduler entry. */
      if (execution->scheduler != NULL) {
        if (execution->allocation_cache == NULL) {
          luaSC_entermanaged(execution);
          checkcarrier(execution);
        }
      }
      else if (execution->managed_enter != NULL) {
        execution->managed_enter(execution, L);
        checkcarrier(execution);
      }
    }
    execution->managed_depth++;
  }
}

int luaQ_tryentermanaged (LuaExecution *execution) {
  checkcarrier(execution);
  if (execution->managed_depth == 0) {
    if (execution->scheduler != NULL) {
      if (!luaSC_trymanaged(execution)) return 0;
    }
    else if (execution->managed_enter != NULL) return 0;
  }
  execution->managed_depth++;
  return 1;
}

void luaQ_leavemanaged (LuaExecution *execution) {
  if (execution != NULL) {
    lua_assert(execution->managed_depth != 0);
    if (--execution->managed_depth == 0) {
      if (execution->scheduler != NULL) {
        if (execution->native_depth != 0) luaSC_leavemanaged(execution);
      }
      else if (execution->managed_leave != NULL)
        execution->managed_leave(execution);
    }
  }
}

void luaQ_beginnative (lua_State *L, LuaExecution *execution) {
  if (execution != NULL) {
    checkcarrier(execution);
    /* Validate the carrier before touching a possibly absent state. */
    if (L != NULL) L->private_spawn = 0;
    /* Admission runs before the foreign activation exists. */
    if (execution->scheduler != NULL) {
      if (execution->native_depth == 0) {
        LuaScheduledTask *task = execution->context;
        if (__atomic_load_n(&task->native, __ATOMIC_RELAXED) == 0 ||
            execution->managed_depth == 0) {
          luaSC_enternative(task, L);
          checkcarrier(execution);
        }
      }
    }
    else if (execution->native_enter != NULL) {
      execution->native_enter(execution, L);
      checkcarrier(execution);
    }
    execution->native_depth++;
  }
}

void luaQ_endnative (lua_State *L, LuaExecution *execution) {
  if (execution != NULL) {
    lua_assert(execution->native_depth != 0);
    execution->native_depth--;
    if (execution->scheduler != NULL) {
      if (execution->native_depth == 0) {
        LuaScheduledTask *task = execution->context;
        lua_assert(!task->native_pending &&
                   __atomic_load_n(&task->native, __ATOMIC_RELAXED) != 0);
        luaSC_endnative(task, L);
      }
    }
    else if (execution->native_leave != NULL)
      execution->native_leave(execution, L);
  }
}

void luaQ_restorenative (LuaExecution *execution, lua_State *L, unsigned depth) {
  if (execution != NULL) {
    unsigned previous = execution->native_depth;
    execution->native_depth = depth;
    if (execution->scheduler != NULL) luaSC_restorenative(execution);
    else if (execution->native_restore != NULL)
      execution->native_restore(execution, L, previous);
  }
}

void luaQ_poll (lua_State *L) {
  LuaExecution *execution = luaX_execution(L);
  if (execution != NULL) {
    checkcarrier(execution);
    if (execution->poll != NULL) execution->poll(execution, L);
    checkcarrier(execution);
  }
}

void luaQ_requesthandoff (lua_State *L) {
  LuaExecution *execution = luaX_execution(L);
  if (execution != NULL && execution->request_handoff != NULL)
    execution->request_handoff(execution, L);
}

void luaQ_workpoll (lua_State *L, unsigned *work, size_t amount) {
  while (amount >= LUA_NATIVE_WORK_SLICE - *work) {
    amount -= LUA_NATIVE_WORK_SLICE - *work;
    *work = 0;
    lua_lock(L);
    luaX_poll(L);
    lua_unlock(L);
  }
  *work += cast_uint(amount);
}

void luaQ_setmanagedhook (lua_State *L, lua_Hook hook) {
  lua_lock(L);
  __atomic_store_n(&G(L)->managed_hook, hook, __ATOMIC_SEQ_CST);
  lua_unlock(L);
}

int luaQ_ismanagedhook (lua_State *L, lua_Hook hook) {
  return hook == __atomic_load_n(&G(L)->managed_hook, __ATOMIC_SEQ_CST);
}

void luaQ_setowner (LuaOwner *owner) {
  __atomic_store_n(&owner->token, luaQ_ownertoken(), __ATOMIC_RELEASE);
}

int luaQ_isowner (const LuaOwner *owner) {
  return __atomic_load_n(&owner->token, __ATOMIC_ACQUIRE) == luaQ_ownertoken();
}

void *luaQ_ownertoken (void) {
  return luaE_getnativestackcontext();
}

/* The caller has published roots and withdrawn collection participation where
** necessary. Registration and wake selection share the predicate's mutex.
** The wait callback handles notification before outgoing context publication.
** Reacquire execution capacity without retaining the predicate mutex. */
static void linkwaiter (LuaWaiter *waiter, LuaExecution *execution,
                        LuaWaiter **waiters, LuaWaitQueue *queue) {
  waiter->execution = execution;
  waiter->queue = queue;
  waiter->transfer = NULL;
  if (queue != NULL) {
    lua_assert(execution != NULL);
    waiter->next = NULL;
    waiter->link = queue->tail != NULL ? queue->tail : &queue->head;
    queue->tail = &waiter->next;
  }
  else {
    waiter->next = *waiters;
    waiter->link = waiters;
    if (waiter->next != NULL) waiter->next->link = &waiter->next;
  }
  *waiter->link = waiter;
}

static void unlinkwaiter (LuaWaiter *waiter) {
  if (waiter->link != NULL) {
    *waiter->link = waiter->next;
    if (waiter->next != NULL) waiter->next->link = waiter->link;
    else if (waiter->queue != NULL) waiter->queue->tail = waiter->link;
    waiter->link = NULL;
  }
}

static int hostinterrupted (lua_State *L) {
  const LuthrCliInterrupt *interrupt = G(L)->cli_interrupt;
  return __atomic_load_n(&interrupt->requested, __ATOMIC_ACQUIRE) != 0 &&
         lua_gethook(mainthread(G(L))) == interrupt->hook;
}

void luaQ_cliinterrupt (lua_State *L) {
  luthr_cli_take_interrupt(G(L)->cli_interrupt);
  lua_sethook(mainthread(G(L)), NULL, 0, 0);
  luaL_error(L, "interrupted!");
  abort();
}

static void addmilliseconds (struct timespec *time, int milliseconds) {
  time->tv_sec += milliseconds / 1000;
  time->tv_nsec += (milliseconds % 1000) * 1000000;
  if (time->tv_nsec >= 1000000000) {
    time->tv_sec++;
    time->tv_nsec -= 1000000000;
  }
}

static int waitdeadline (pthread_mutex_t *mutex, pthread_cond_t *changed,
                         LuaWaiter *waiter, const struct timespec *deadline) {
  int status = luaQ_timedwait(changed, mutex, deadline);
  unlinkwaiter(waiter);
  return status;
}

/* A signal handler cannot notify a pthread condition. While the CLI is
** parked, periodically check the same interrupt used by its Lua hook. */
static int waitcli (lua_State *L, pthread_mutex_t *mutex, pthread_cond_t *changed,
                    LuaWaiter **waiters, const struct timespec *limit,
                    int *status) {
  struct timespec tick;
  const struct timespec *deadline = &tick;
  LuaWaiter waiter;
  if (hostinterrupted(L)) return 1;
  if (clock_gettime(CLOCK_MONOTONIC, &tick) != 0) luaX_checksync(errno);
  addmilliseconds(&tick, 50);
  if (limit != NULL && (limit->tv_sec < tick.tv_sec ||
      (limit->tv_sec == tick.tv_sec && limit->tv_nsec <= tick.tv_nsec)))
    deadline = limit;
  linkwaiter(&waiter, NULL, waiters, NULL);
  *status = waitdeadline(mutex, changed, &waiter, deadline);
  if (*status == ETIMEDOUT && deadline != limit) *status = 0;
  return hostinterrupted(L);
}

int luaQ_waitcli (lua_State *L, pthread_mutex_t *mutex, pthread_cond_t *changed,
                  LuaWaiter **waiters) {
  int status = 0;
  int interrupted = waitcli(L, mutex, changed, waiters, NULL, &status);
  luaX_checksync(status);
  return interrupted;
}

/* A scheduler wake publishes the receipt before the continuation resumes.
** A matched peer has no remaining right to access the transport. */
l_sinline int delivered (const LuaWaiter *waiter) {
  return waiter->transfer != NULL && waiter->transfer->committed;
}

static void waitregistered (lua_State *L, pthread_mutex_t *mutex,
                            pthread_cond_t *changed, LuaWaiter *waiter) {
  LuaExecution *execution = waiter->execution;
  if (execution != NULL) {
    unsigned depth = execution->managed_depth;
    execution->managed_depth = 0;
    if (depth != 0 && execution->managed_leave != NULL)
      execution->managed_leave(execution);
    execution->wait(execution, mutex, waiter);
    /* A scheduler dispatch already granted the slot. A withdrawn call
    ** reenters the VM only after retiring its resource wait. */
    if (depth != 0 || execution->scheduler == NULL ||
        execution->allocation_cache == NULL || execution->native_depth != 0 ||
        execution->pin_depth != 0) {
      luaQ_entermanaged(L, execution);
      if (depth == 0)
        luaQ_leavemanaged(execution);  /* An opaque wait needs no VM permit. */
      else
        execution->managed_depth = depth;
    }
    if (!delivered(waiter)) luaX_checksync(pthread_mutex_lock(mutex));
  }
  else {
    while (waiter->link != NULL)
      luaX_checksync(pthread_cond_wait(changed, mutex));
  }
  lua_assert(waiter->link == NULL);
}

void luaQ_wait (lua_State *L, pthread_mutex_t *mutex, pthread_cond_t *changed,
                 LuaWaiter **waiters) {
  LuaExecution *execution = luaQ_current();
  LuaWaiter waiter;
  linkwaiter(&waiter,
    execution != NULL && execution->wait != NULL && execution->wake != NULL
      ? execution : NULL, waiters, NULL);
  if (waiter.execution != NULL)
    waitregistered(L, mutex, changed, &waiter);
  else {
    luaX_checksync(pthread_cond_wait(changed, mutex));
    unlinkwaiter(&waiter);  /* also retire after a spurious/direct POSIX signal */
  }
}

void __attribute__((cold)) luaQ_waitcarrier (lua_State *L, pthread_mutex_t *mutex,
                         pthread_cond_t *changed, LuaWaiter **waiters) {
  LuaWaiter waiter;
  UNUSED(L);
  linkwaiter(&waiter, NULL, waiters, NULL);
  luaX_checksync(pthread_cond_wait(changed, mutex));
  unlinkwaiter(&waiter);
}

/* Called under the world mutex before releasing a cancelled wait. */
l_sinline int cleanupcancelled (LuaTaskRoot *task, int cleanup, int channel) {
  /* A failed scoped task must release its native permit before joining peers. */
  if (!channel)
    return cleanup && ((task->cleanup_cancelled & LUA_TASK_CLEANUP_REQUESTED) ||
                       task->phase == LUA_TASK_FINISHING);
  return (task->cleanup_cancelled & LUA_TASK_CLEANUP_REQUESTED) ||
    __atomic_load_n(&task->global->task_vm_closing, __ATOMIC_ACQUIRE);
}

int luaQ_cancelcleanupwait (lua_State *L, int record) {
  LuaExecution *execution = luaQ_current();
  LuaTaskRoot *task;
  LuaWorld *world;
  int cancelled;
  if (execution == NULL) return 0;
  task = __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE);
  if (task == NULL || task->global != G(L) || !luaTK_scoped(task)) return 0;
  world = &task->global->world;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  cancelled = cleanupcancelled(task, 1, 0);
  if (cancelled && record)
    task->cleanup_cancelled |= LUA_TASK_CLEANUP_WAIT_CANCELLED;
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  return cancelled;
}

/* The predicate lock protects the waiter links. A stop observer can
** borrow the stack record only after taking it out of the atomic slot.
** If the exchange fails, the shard protects the rest of its lifetime. */
l_sinline int retractwait (LuaTaskRoot *task, LuaStopWait *wait) {
  return __atomic_compare_exchange_n(&task->offered, &wait, NULL, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static LuaStopWait closedoffer;

/* Exclusive channel admission pins this detached task and its only
** offer. A stop can close the slot, but no new wait can replace it
** until the channel has cleared its direct reference. */
LuaWaiter *luaQ_claimoffer (lua_State *L, LuaTaskRoot *task) {
  LuaStopWait *wait = __atomic_load_n(&task->offered, __ATOMIC_RELAXED);
  lua_assert(task->detached && task->global == G(L));
  if (wait == NULL || wait == &closedoffer ||
      __atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE) ||
      !retractwait(task, wait)) return NULL;
  lua_assert(wait->waiter.next == NULL && wait->waiter.link != NULL);
  unlinkwaiter(&wait->waiter);
  return &wait->waiter;
}

/* Under world and shard, permanently close the single-driver slot before
** publishing stop. Either a peer already committed delivery, or we inherit
** the live wait and all subsequent registration uses the control lock. */
void luaQ_closeoffer (LuaTaskRoot *task) {
  if (task->detached) {
    LuaStopWait *wait = __atomic_exchange_n(&task->offered, &closedoffer,
                                            __ATOMIC_ACQ_REL);
    if (wait != NULL && wait != &closedoffer) {
      lua_assert(task->stop_wait == NULL);
      task->stop_wait = wait;
    }
  }
}

static int retirewait (lua_State *L, LuaTaskRoot *task, LuaStopWait *wait,
                       int same, int eligible, int cleanup, int channel) {
  LuaWorld *world = &task->global->world;
  pthread_mutex_t *mutex = wait->mutex;
  pthread_mutex_t *control = same ? mutex : luaTK_control(task->global, task);
  int borrowed, stopped, closed;
  if (!same) luaX_checksync(pthread_mutex_lock(control));
  lua_assert(task->stop_wait == wait);
  task->stop_wait = NULL;
  borrowed = !same && __atomic_load_n(&wait->observers, __ATOMIC_ACQUIRE) != 0;
  if (borrowed) {
    luaX_checksync(pthread_mutex_unlock(control));
    luaX_checksync(pthread_mutex_unlock(mutex));
    control = &world->mutex;
    luaX_checksync(pthread_mutex_lock(control));
  }
  /* Requesters own a borrow, never a world-to-resource lock nesting. The
  ** resource lease remains live until the last borrower has retired. */
  while (__atomic_load_n(&wait->observers, __ATOMIC_ACQUIRE) != 0)
    luaQ_wait(L, &world->mutex, &world->changed, &world->waiters);
  stopped = eligible && __atomic_load_n(&task->stop_requested, __ATOMIC_ACQUIRE);
  closed = cleanupcancelled(task, cleanup, channel);
  if (!same) {
    luaX_checksync(pthread_mutex_unlock(control));
    if (borrowed) luaX_checksync(pthread_mutex_lock(mutex));
  }
  if (stopped) return LUA_CHANNEL_STOPPED;
  return closed ? LUA_CHANNEL_CANCELLED : LUA_CHANNEL_READY;
}

/* A sole channel waiter can link before publishing. Receivers join the
** data FIFO and rendezvous senders wait for acceptance. A failed
** publication leaves the link private, so undo it and retry under the mutex. */
int luaQ_offertransfer (LuaTaskRoot *task, LuaStopWait *wait) {
  LuaWaiter *peer = &wait->waiter;
  LuaStopWait *empty = NULL;
  lua_assert(task->detached && *peer->link == NULL &&
             (peer->queue == NULL || peer->link == &peer->queue->head));
  wait->changed = NULL;
  wait->observers = 0;
  wait->close_only = 0;
  peer->next = NULL;
  peer->execution = task->execution;
  if (peer->queue != NULL) peer->queue->tail = &peer->next;
  *peer->link = peer;
  if (__atomic_compare_exchange_n(&task->offered, &empty, wait, 0,
                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 1;
  unlinkwaiter(peer);
  return 0;
}

int luaQ_retireoffer (lua_State *L, LuaStopWait *wait) {
  LuaTaskRoot *task = __atomic_load_n(&wait->waiter.execution->task,
                                     __ATOMIC_ACQUIRE);
  if (retractwait(task, wait))
    return __atomic_load_n(&task->global->task_vm_closing, __ATOMIC_ACQUIRE)
         ? LUA_CHANNEL_CANCELLED : LUA_CHANNEL_READY;
  return retirewait(L, task, wait, 0, 1, 1, 1);
}

l_sinline int waitstop (lua_State *L, pthread_mutex_t *mutex, pthread_cond_t *changed,
                       LuaWaiter **waiters, LuaWaitQueue *queue,
                       const struct timespec *deadline, int *status,
                       int channel, LuaChannelTransfer *transfer) {
  LuaExecution *execution = luaQ_current();
  LuaTaskRoot *task;
  LuaWorld *world;
  pthread_mutex_t *control;
  LuaStopWait wait;
  int same, eligible, cleanup, stopped, closed, offered = 0;
  if (execution == NULL) goto ordinary;
  task = __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE);
  if (task == NULL || task->global != G(L)) goto ordinary;
  world = &task->global->world;
  /* Only the driver changes phase while executing a wait. */
  same = mutex == &world->mutex;
  control = same ? mutex : luaTK_control(G(L), task);
  eligible = L->close_active == 0 &&
    ((task->phase == LUA_TASK_RUNNING && L->errorJmp != NULL &&
      L->errorJmp == execution->protected) ||
     (task->phase == LUA_TASK_ADMITTED && task->thread == L &&
      execution->protected == NULL && execution->native_depth == 0 &&
      execution->managed_depth == 0 &&
      luaE_getnativestackcontext()->coroutine_scopes == NULL));
  cleanup = channel || (deadline != NULL && luaTK_scoped(task));
  if (!eligible && !cleanup) goto ordinary;
  wait.mutex = mutex;
  wait.changed = changed;
  wait.observers = 0;
  wait.close_only = !eligible;
  /* A detached driver owns its registration until the first stop. The
  ** observer locks the predicate before touching the links, so the record
  ** can be published before we enqueue. Cleanup waits use the shard. */
  if (task->detached && eligible && !same &&
      !(channel && __atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE))) {
    LuaStopWait *empty = NULL;
    offered = __atomic_compare_exchange_n(&task->offered, &empty, &wait, 0,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  if (!offered) {
    if (!same) luaX_checksync(pthread_mutex_lock(control));
    stopped = eligible && __atomic_load_n(&task->stop_requested, __ATOMIC_ACQUIRE);
    closed = cleanupcancelled(task, cleanup, channel);
    if (stopped || closed) {
      if (!same) luaX_checksync(pthread_mutex_unlock(control));
      return stopped ? LUA_CHANNEL_STOPPED : LUA_CHANNEL_CANCELLED;
    }
    lua_assert(task->stop_wait == NULL);
    task->shutdown_notified = 0;
    task->stop_wait = &wait;
    if (!same) luaX_checksync(pthread_mutex_unlock(control));
  }
  linkwaiter(&wait.waiter,
    deadline == NULL && execution->wait != NULL && execution->wake != NULL
      ? execution : NULL,
    waiters, queue);
  if (eligible && wait.waiter.execution != NULL)
    wait.waiter.transfer = transfer;
  if (deadline != NULL)
    *status = waitdeadline(mutex, changed, &wait.waiter, deadline);
  else waitregistered(L, mutex, changed, &wait.waiter);
  if (delivered(&wait.waiter)) return LUA_CHANNEL_DELIVERED;
  if (offered && retractwait(task, &wait))
    return channel && __atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE)
           ? LUA_CHANNEL_CANCELLED : LUA_CHANNEL_READY;
  return retirewait(L, task, &wait, same, eligible, cleanup, channel);
 ordinary:
  if (channel && __atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE))
    return LUA_CHANNEL_CANCELLED;
  if (deadline != NULL) {
    LuaWaiter waiter;
    linkwaiter(&waiter, NULL, waiters, NULL);
    *status = waitdeadline(mutex, changed, &waiter, deadline);
  }
  else if (queue == NULL)
    luaQ_wait(L, mutex, changed, waiters);
  else {
    LuaWaiter waiter;
    linkwaiter(&waiter, execution, waiters, queue);
    waitregistered(L, mutex, changed, &waiter);
  }
  return 0;
}

int luaQ_waitstop (lua_State *L, pthread_mutex_t *mutex, pthread_cond_t *changed,
                    LuaWaiter **waiters) {
  return waitstop(L, mutex, changed, waiters, NULL, NULL, NULL, 0, NULL);
}

int luaQ_waitstopfifo (lua_State *L, pthread_mutex_t *mutex, LuaWaitQueue *queue) {
  return waitstop(L, mutex, NULL, &queue->head, queue, NULL, NULL, 0, NULL);
}

int luaQ_waitchannel (lua_State *L, pthread_mutex_t *mutex,
                      pthread_cond_t *changed, LuaWaiter **waiters) {
  /* Close handlers must be able to leave a wait without another injected
  ** task stop interrupting the rest of the unwind. */
  return waitstop(L, mutex, changed, waiters, NULL, NULL, NULL, 1, NULL);
}

int luaQ_waittransfer (lua_State *L, pthread_mutex_t *mutex, LuaWaitQueue *queue,
                       TValue *slot) {
  LuaChannelTransfer transfer = {slot, 0};
  return waitstop(L, mutex, NULL, &queue->head, queue, NULL, NULL, 1,
                  slot != NULL ? &transfer : NULL);
}

int luaQ_sleep (lua_State *L, int milliseconds) {
  LuaWorld *world = &G(L)->world;
  int cli = G(L)->cli_interrupt != NULL && luaQ_current() == NULL;
  struct timespec deadline;
  int stopped = 0, status = 0;
  if (milliseconds == 0) return 0;
  if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0)
    return luaL_error(L, "cannot read the clock");
  addmilliseconds(&deadline, milliseconds);
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  while (status == 0 && !stopped && !G(L)->task_admission_closed) {
    if (cli)
      stopped = waitcli(L, &world->mutex, &world->changed, &world->waiters,
                        &deadline, &status);
    else
      stopped = waitstop(L, &world->mutex, &world->changed, &world->waiters,
                         NULL, &deadline, &status, 0, NULL);
  }
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  if (stopped == LUA_CHANNEL_STOPPED) {
    if (cli) luaQ_cliinterrupt(L);
    lua_lock(L);
    luaTK_throwstop(L);
  }
  if (status != 0 && status != ETIMEDOUT) return luaL_error(L, "sleep failed");
  return 0;
}

/* Under the transport mutex, a successful claim selects and unlinks
** the waiter. The caller must commit the transfer and wake it. */
int luaQ_claimtransfer (lua_State *L, LuaWaiter *waiter) {
  LuaTaskRoot *task = __atomic_load_n(&waiter->execution->task, __ATOMIC_ACQUIRE);
  int claimed;
  if (task->detached) {
    /* LuaWaiter is the first member of the registered LuaStopWait. */
    claimed = !__atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE) &&
              retractwait(task, cast(LuaStopWait *, waiter));
  }
  else {
    pthread_mutex_t *control = luaTK_control(G(L), task);
    luaX_checksync(pthread_mutex_lock(control));
    lua_assert(task->stop_wait != NULL && &task->stop_wait->waiter == waiter);
    claimed = !__atomic_load_n(&task->stop_requested, __ATOMIC_ACQUIRE) &&
              !__atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE) &&
              !__atomic_load_n(&task->stop_wait->observers, __ATOMIC_ACQUIRE);
    if (claimed) task->stop_wait = NULL;
    luaX_checksync(pthread_mutex_unlock(control));
  }
  if (claimed) unlinkwaiter(waiter);
  return claimed;
}

void luaQ_takewaiter (LuaWaiter *waiter) {
  lua_assert(waiter->link != NULL && waiter->execution != NULL);
  unlinkwaiter(waiter);
}

void luaQ_wakewaiter (LuaWaiter *waiter) {
  lua_assert(waiter->link == NULL && waiter->execution != NULL);
  waiter->execution->wake(waiter->execution, waiter);
}

void luaQ_interrupt (LuaStopWait *wait) {
  LuaWaiter *waiter = &wait->waiter;
  luaX_checksync(pthread_mutex_lock(wait->mutex));
  if (wait->changed == NULL) {  /* scheduler wait with a single notifier */
    int selected = waiter->link != NULL;
    if (selected) luaQ_takewaiter(waiter);
    luaX_checksync(pthread_mutex_unlock(wait->mutex));
    if (selected) luaQ_wakewaiter(waiter);
    return;
  }
  if (waiter->link != NULL) {
    unlinkwaiter(waiter);
    luaX_checksync(pthread_cond_broadcast(wait->changed));
    if (waiter->execution != NULL)
      waiter->execution->wake(waiter->execution, waiter);
  }
  luaX_checksync(pthread_mutex_unlock(wait->mutex));
}

static void wake (pthread_cond_t *changed, LuaWaiter **waiters, int closed) {
  LuaWaiter *waiter = *waiters;
  if (waiter == NULL) return;
  *waiters = NULL;
  luaX_checksync(pthread_cond_broadcast(changed));
  while (waiter != NULL) {
    LuaWaiter *next = waiter->next;
    if (next != NULL && waiter->execution != NULL && next->execution != NULL &&
        waiter->execution->scheduler != NULL &&
        waiter->execution->scheduler == next->execution->scheduler) {
      waiter = luaSC_wakewaiters(waiter, closed);
      continue;
    }
    waiter->link = NULL;
    if (waiter->execution != NULL)
      waiter->execution->wake(waiter->execution, waiter);
    waiter = next;
  }
}

void luaQ_wake (pthread_cond_t *changed, LuaWaiter **waiters) {
  wake(changed, waiters, 0);
}

void luaQ_wakeclosed (pthread_cond_t *changed, LuaWaiter **waiters) {
  wake(changed, waiters, 1);
}
