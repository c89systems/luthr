/* Tasks, execution slots, reusable carriers and bounded work exchange. */
#define LUA_CORE
#include "lprefix.h"
#include "lscheduler.h"
#include "lapi.h"
#include "lauxlib.h"
#include "ldo.h"
#include "lmem.h"
#include "lgc.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { SC_READY, SC_CHILD, SC_PRODUCER, SC_CONTINUE, SC_RESOURCE,
       SC_NATIVE_BURST, SC_DONE, SC_RUNNING };
enum { CONTEXT_SAVED = 1, WAKE_PENDING = 2 };
enum { ROUTE_RECHECK = 1, ROUTE_STOP_ONLY = -1, NATIVE_NO_ROUTE = -1 };
enum { TURN_NORMAL, TURN_PEER, TURN_CONTINUATION, TURN_PRODUCER };
enum { LARGE_BROADCAST = 64, ORDINARY_TURNS = 8 };
enum { SUCCESSOR_BURST = 7, LOCAL_DISPATCH_BURST = 61 };
enum { LOCAL_WAKE_BATCH = 256 };
enum { HOST_SPINS = 4096, CARRIER_SPINS = 1536 };
enum { HOST_IDLE, HOST_POLLING, HOST_WAITING, HOST_NOTIFIED };
enum { SLOT_BUSY = 1, SLOT_DRAINING, SLOT_STREAM };
enum {
  DEFAULT_SLICE_NS = 2 * 1000 * 1000,
  FIRST_SERIAL_SLICE_NS = 250 * 1000,
  HOST_TURN_NS = 500 * 1000,
  SERIAL_SLICE_NS = 10 * 1000 * 1000,
  RETAINED_SERIAL_SLICE_NS = 40 * 1000 * 1000,
  RETAINED_HEAP_BYTES = 128 * 1024,
  QUEUE_DELAY_NS = 20 * 1000 * 1000,
  RECENT_BURST = 256,
  LOCAL_SPAWNS = 64,
  SPAWN_BATCH = 32,
  SPAWN_REFILL = 4,
  SPAWN_IDLE_SECONDS = 15 * 60,
  RETAINED_QUEUE_LOOKAHEAD = 16,
  NATIVE_SLOT_CHECK_NS = 100 * 1000
};

static uint64_t monotonicns (void);
static void *carrierentry (void *argument);
static void wakework (LuaScheduler *s, int all);
static void wakecollectors (LuaScheduler *s);
static void dropcachednative (LuaScheduledTask *task, int handoff);
static void returnnative (LuaScheduledTask *task, int handoff);
static void kickretirement (LuaScheduler *s);
static int transfer (LuaScheduledTask *task, LuaCarrier *carrier);
static void publishpark (LuaScheduler *s, LuaScheduledTask *task, int observed);
static int collecttask (lua_State *L, LuaScheduledTask *task,
                        int *status, int *results, LuaExecutionSlot *local);
static void reapspawnreserves (LuaCarrier *carrier);

/* Reservations cover initialization, startup, and join. A provider's own
** threads are outside this budget. Only worker lifecycle operations touch it. */
static uint64_t thread_budget = cast(uint64_t, LUA_DEFAULT_THREAD_LIMIT) << 32;

unsigned luaSC_threadlimit (void) {
  return cast_uint(__atomic_load_n(&thread_budget, __ATOMIC_ACQUIRE) >> 32);
}

int luaSC_setthreadlimit (unsigned limit) {
  uint64_t state = __atomic_load_n(&thread_budget, __ATOMIC_RELAXED);
  if (limit < 2 || limit > INT_MAX) return EINVAL;
  do {
    if (cast(uint32_t, state) > limit) return EBUSY;
  } while (!__atomic_compare_exchange_n(&thread_budget, &state,
      (cast(uint64_t, limit) << 32) | cast(uint32_t, state), 0,
      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
  return 0;
}

static int reservethread (void) {
  uint64_t state = __atomic_load_n(&thread_budget, __ATOMIC_RELAXED);
  do {
    if (cast(uint32_t, state) >= state >> 32) return EAGAIN;
  } while (!__atomic_compare_exchange_n(&thread_budget, &state, state + 1, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
  return 0;
}

static void releasethread (void) {
  __atomic_fetch_sub(&thread_budget, 1, __ATOMIC_RELEASE);
}

enum {
  NATIVE_SLOT_TAG = 1, TASK_SLOT_TAG = 2, PROVIDER_SLOT_TAG = 3, SLOT_TAGS = 3
};
_Static_assert(_Alignof(LuaScheduledTask) > SLOT_TAGS &&
               _Alignof(lua_State) > SLOT_TAGS &&
               _Alignof(LuaCarrier) > SLOT_TAGS &&
               _Alignof(LuaExecution) > SLOT_TAGS &&
               _Alignof(NativeStackContext) > SLOT_TAGS,
               "slot owners must leave their tag bits free");

/* Remove a selected sleeper before signalling it, so later submissions choose
** another carrier even if this one has not yet reacquired the engine mutex. */
static void wakecarrier (LuaCarrier **link) {
  LuaCarrier *carrier = *link;
  LuaScheduler *s = carrier->scheduler;
  lua_assert(carrier->idle_link == link);
  *link = carrier->idle_next;
  if (*link != NULL) (*link)->idle_link = link;
  carrier->idle_next = NULL;
  carrier->idle_link = NULL;
  s->sleeping--;
  s->spawn_deadline.tv_sec = 0;
  luaX_checksync(pthread_cond_signal(&carrier->changed));
}

static int serving (const LuaCarrier *carrier) {
  return !carrier->standby || luaSC_nativeactive(carrier->scheduler) != 0;
}

static int wakesearch (LuaScheduler *s) {
  LuaCarrier **head = &s->idle;
  if (*head == NULL && luaSC_nativeactive(s) != 0) head = &s->standby;
  if (*head == NULL) return 0;
  wakecarrier(head);
  return 1;
}

static void lock (LuaScheduler *s) {
  luaX_checksync(pthread_mutex_lock(&s->mutex));
}
static void unlock (LuaScheduler *s) {
  luaX_checksync(pthread_mutex_unlock(&s->mutex));
}
static void notify (LuaScheduler *s) {
  luaX_checksync(pthread_cond_broadcast(&s->changed));
  if (s->stopping) {
    while (s->idle != NULL) wakecarrier(&s->idle);
    while (s->standby != NULL) wakecarrier(&s->standby);
  }
}
static void changed (LuaScheduler *s) {
  luaX_checksync(pthread_cond_wait(&s->changed, &s->mutex));
}

static void appendrun (LuaScheduledTask **head, LuaScheduledTask **tail,
                       LuaScheduledTask *first, LuaScheduledTask *last) {
  lua_assert(first->previous == NULL && last->next == NULL);
  first->previous = *tail;
  if (*tail != NULL) (*tail)->next = first;
  else *head = first;
  *tail = last;
}

static LuaScheduledTask *take (LuaScheduledTask **head,
                               LuaScheduledTask **tail, LuaScheduledTask *task) {
  if (task->previous != NULL) task->previous->next = task->next;
  else *head = task->next;
  if (task->next != NULL) task->next->previous = task->previous;
  else *tail = task->previous;
  task->previous = task->next = NULL;
  return task;
}

static int preferwriter (const LuaScheduledTask *task, const LuaCarrier *candidate) {
  LuaCarrier *carrier = task->write_carrier;
  return carrier != NULL && carrier != candidate &&
    __atomic_load_n(&carrier->reserved, __ATOMIC_ACQUIRE) == NULL &&
    monotonicns() < task->write_deadline;
}

static int nativecarrier (const LuaScheduledTask *task, const LuaCarrier *carrier) {
  LuaScheduledTask *reserved = __atomic_load_n(&carrier->reserved, __ATOMIC_ACQUIRE);
  return reserved == NULL || reserved == task;
}

static int nativeroute (const LuaScheduledTask *task) {
  const LuaScheduler *s = task->scheduler;
  const LuaCarrier *affinity = __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE);
  unsigned i, started = luaSC_workercount(s);
  if (affinity != NULL) return nativecarrier(task, affinity);
  for (i = 0; i < started; i++)
    if (nativecarrier(task, luaSC_carrier(s, i))) return 1;
  return 0;
}

static int eligible (LuaScheduledTask *task, LuaCarrier *carrier) {
  LuaCarrier *affinity = __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE);
  if (affinity != NULL && affinity != carrier) return 0;
  if (task->write_carrier != NULL && affinity == NULL &&
      task->reason == SC_READY && !task->native_pending &&
      !__atomic_load_n(&task->root.stop_requested, __ATOMIC_RELAXED) &&
      preferwriter(task, carrier)) return 0;
  /* Resume an admission on a managed slot to resolve an exhausted route.
  ** No foreign activation can start on the reserved carrier. */
  return !task->native_pending || nativecarrier(task, carrier) ||
    (affinity == NULL &&
     (task->native_routing == ROUTE_RECHECK ? !nativeroute(task) :
      (luaSC_workercount(task->scheduler) < luaSC_carrierlimit(task->scheduler) ||
       (task->native_routing == ROUTE_STOP_ONLY &&
        __atomic_load_n(&task->root.stop_requested, __ATOMIC_ACQUIRE)))));
}

static int runnableon (LuaScheduledTask *task, LuaCarrier *carrier, int stopped) {
  /* Resource continuations can release a reservation or complete the stop.
  ** Fresh and voluntarily yielded tasks would only park at admission. */
  return (!stopped || task->reason == SC_RESOURCE) && eligible(task, carrier) &&
    (serving(carrier) || task->native_pending ||
     __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE) == carrier);
}

/* The engine and queue mutexes keep the queued task's routing fields stable.
** A pinned/native-pending task must wake an eligible carrier, not an arbitrary
** sleeper which might leave its required carrier asleep indefinitely. */
static int waketask (LuaCarrier **head, LuaScheduledTask *task) {
  LuaCarrier **link;
  int stopped = luaW_stopped(&task->scheduler->global->world);
  for (link = head; *link != NULL; link = &(*link)->idle_next) {
    if (runnableon(task, *link, stopped)) {
      wakecarrier(link);
      return 1;
    }
  }
  return 0;
}

static void wakequeued (LuaScheduler *s, LuaScheduledTask *task) {
  LuaCarrier *affinity;
  if (__atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) != 0) return;
  if (waketask(&s->idle, task) || s->standby == NULL) return;
  affinity = __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE);
  if (task->native_pending || (affinity != NULL && affinity->standby) ||
      luaSC_nativeactive(s) != 0)
    waketask(&s->standby, task);
}

l_sinline unsigned retainedwork (const LuaScheduledTask *task) {
  return task->ready_live >= RETAINED_HEAP_BYTES;
}

/* A skipped head keeps its deadline across steals and queue changes. */
static int canbypass (LuaScheduledTask *first) {
  uint64_t now = monotonicns();
  if (first->ready_deadline == 0)
    first->ready_deadline = now + QUEUE_DELAY_NS;
  return now < first->ready_deadline;
}

/* Resume a larger resident graph before opening another working set. */
static LuaScheduledTask *preferretained (LuaScheduledTask *first,
    LuaCarrier *carrier, int stopped) {
  LuaScheduledTask *prior = first, *best = first;
  unsigned remaining = RETAINED_QUEUE_LOOKAHEAD;
  for (; prior->next != NULL && remaining-- != 0; prior = prior->next) {
    LuaScheduledTask *candidate = prior->next;
    if (candidate->ready_live > best->ready_live &&
        runnableon(candidate, carrier, stopped)) {
      best = candidate;
    }
  }
  if (best->ready_live - first->ready_live < RETAINED_HEAP_BYTES) return first;
  return canbypass(first) ? best : first;
}

/* Finish nested work and resource handoffs while their stacks are hot.
** Thieves take older branches. A pinned, native or stopped head keeps
** its place, as does a peer whose dispatch or time limit has expired. */
l_sinline LuaScheduledTask *recentwork (LuaExecutionSlot *slot,
                                        LuaCarrier *carrier, int stopped) {
  LuaScheduledTask *first = slot->head, *tail = slot->tail;
  if (slot->count < 2 || slot->recent_turns >= RECENT_BURST ||
      slot->continuation != NULL || slot->retained != 0) return NULL;
  /* Drain short host continuations in FIFO order, including after steals. */
  if (first->batched) return NULL;
  /* A yielding peer at the back must not force a FIFO drain of every
  ** older branch. Look behind a bounded number of ordinary yields. */
  if (tail->reason == SC_READY) {
    unsigned n = RETAINED_QUEUE_LOOKAHEAD;
    while (tail->previous != NULL && n-- != 0 && tail->reason == SC_READY &&
           !tail->native_pending &&
           __atomic_load_n(&tail->affinity, __ATOMIC_ACQUIRE) == NULL &&
           !__atomic_load_n(&tail->root.stop_requested, __ATOMIC_ACQUIRE))
      tail = tail->previous;
  }
  if (first == tail || (tail->reason != SC_CHILD &&
      tail->reason != SC_RESOURCE && tail->reason != SC_PRODUCER &&
      (tail->reason != SC_NATIVE_BURST || first->dispatches != 0)) ||
      first->native_pending ||
      __atomic_load_n(&first->affinity, __ATOMIC_ACQUIRE) != NULL ||
      __atomic_load_n(&first->root.stop_requested, __ATOMIC_ACQUIRE) ||
      (stopped && tail->reason != SC_RESOURCE))
    return NULL;
  /* Only ordinary yields carry a writer preference. For these other
  ** turns an unpinned task needs no routing check on a regular carrier. */
  if ((tail->native_pending || carrier->standby ||
       __atomic_load_n(&tail->affinity, __ATOMIC_ACQUIRE) != NULL) &&
      !runnableon(tail, carrier, stopped))
    return NULL;
  if (!canbypass(first)) return NULL;
  slot->recent_turns++;
  tail->turn = tail->reason == SC_PRODUCER && tail->root.detached
             ? TURN_PRODUCER : TURN_NORMAL;
  return tail;
}

static __attribute__((noinline)) LuaScheduledTask *firstwork (
    LuaExecutionSlot *slot, LuaCarrier *carrier, int stopped, int local) {
  LuaScheduledTask *task = slot->head;
  while (task != NULL && !runnableon(task, carrier, stopped)) task = task->next;
  if (task == NULL) return NULL;
  if (slot->retained != 0 && task->next != NULL &&
      task->reason != SC_RESOURCE &&
      __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE) == NULL &&
      !__atomic_load_n(&task->root.stop_requested, __ATOMIC_ACQUIRE))
    task = preferretained(task, carrier, stopped);
  slot->recent_turns = 0;
  if (slot->continuation == task) {
    slot->continuation = NULL;
    task->turn = TURN_CONTINUATION;
  }
  else if (slot->continuation != NULL) task->turn = TURN_PEER;
  /* A FIFO turn can open a second tree of work above an unfinished one.
  ** When a batch is already queued, give each new child a chance to run
  ** before its producer adds more. An idle thief or a wait ends this preference. */
  else if (local && task->root.detached &&
           (task->reason == SC_PRODUCER ||
            (task == slot->head && task->reason == SC_CHILD &&
             slot->count >= SPAWN_BATCH)))
    task->turn = TURN_PRODUCER;
  else task->turn = TURN_NORMAL;
  return task;
}

l_sinline LuaScheduledTask *dequeueordinary (LuaExecutionSlot *slot,
                                            LuaScheduledTask *task) {
  slot->count--;
  slot->retained -= retainedwork(task);
  if (slot->broadcast_head != NULL && slot->ordinary_turns < ORDINARY_TURNS)
    slot->ordinary_turns++;
  lua_assert(slot->retained <= slot->count);
  return take(&slot->head, &slot->tail, task);
}

l_sinline LuaScheduledTask *takeordinary (LuaExecutionSlot *slot,
                                         LuaCarrier *carrier, int local) {
  int stopped = luaW_stopped(&carrier->scheduler->global->world);
  LuaScheduledTask *task = local ? recentwork(slot, carrier, stopped) : NULL;
  if (task == NULL) task = firstwork(slot, carrier, stopped, local);
  if (task == NULL) return NULL;
  return dequeueordinary(slot, task);
}

/* Broadcast continuations have no carrier affinity or pending native
** admission. They share the slot with ordinary work, with a bounded number
** of ordinary dispatches between turns when both queues have work. */
static LuaScheduledTask *takefor (LuaExecutionSlot *slot, LuaCarrier *carrier,
                                 int *broadcast, int local) {
  LuaScheduledTask *task = NULL;
  int canbroadcast = slot->broadcast_head != NULL && serving(carrier);
  *broadcast = 0;
  if (!canbroadcast || slot->ordinary_turns < ORDINARY_TURNS)
    task = takeordinary(slot, carrier, local);
  if (task == NULL && canbroadcast) {
    task = take(&slot->broadcast_head, &slot->broadcast_tail, slot->broadcast_head);
    task->turn = slot->continuation != NULL ? TURN_PEER : TURN_NORMAL;
    slot->ordinary_turns = 0;
    *broadcast = 1;
  }
  return task;
}

/* Change the global predicate only on transitions to or from empty.
** The slot mutex excludes removal before the first credit is published. */
static unsigned addready (LuaScheduler *s, LuaExecutionSlot *slot, unsigned n) {
  unsigned prior = __atomic_fetch_add(&slot->runnable, n, __ATOMIC_SEQ_CST);
  return prior != 0 ? prior :
         __atomic_fetch_add(&s->ready_slots, 1, __ATOMIC_SEQ_CST);
}

/* The slot mutex owns the queue. Return zero on the first publication. */
static unsigned queueordinary (LuaScheduler *s, LuaExecutionSlot *slot,
                               LuaScheduledTask *task) {
  unsigned prior;
  lua_assert(task->slot == NULL && task->fiber.execution.allocation_cache == NULL);
  if (task->reason == SC_CONTINUE && slot->continuation == NULL &&
      slot->head != NULL && slot->head->reason != SC_RESOURCE &&
      __atomic_load_n(&slot->head->affinity, __ATOMIC_ACQUIRE) == NULL) {
    LuaScheduledTask **link = &slot->head->next;
    /* The outgoing continuation still owns the slot. Publish it after the
    ** first FIFO peer, whose dispatch will select the shorter peer slice. */
    lua_assert(task->next == NULL);
    task->next = *link;
    task->previous = slot->head;
    if (task->next != NULL) task->next->previous = task;
    *link = task;
    if (task->next == NULL) slot->tail = task;
    slot->continuation = task;
  }
  else appendrun(&slot->head, &slot->tail, task, task);
  slot->count++;
  slot->retained += retainedwork(task);
  if (task->native_pending)
    __atomic_fetch_add(&s->native_runnable, 1, __ATOMIC_RELEASE);
  prior = addready(s, slot, 1);
  /* Only the carrier publishing an early wake still owns a saved context.
  ** Publish the runnable credit before retiring the notification. A thief
  ** can resume and finish the task as soon as the slot mutex is released. */
  if (task->reason == SC_RESOURCE &&
      __atomic_load_n(&task->published, __ATOMIC_RELAXED) == CONTEXT_SAVED) {
    __atomic_store_n(&task->published, 0, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&s->pending_ready, 1, __ATOMIC_RELEASE);
  }
  return prior;
}

/* These continuations enter the queue before their slot becomes free. */
l_sinline int keepsslot (int reason) {
  return reason == SC_CONTINUE || reason == SC_NATIVE_BURST;
}

/* The scheduler mutex protects routing and targeted wakes. */
static void enqueue (LuaScheduler *s, LuaScheduledTask *task) {
  LuaExecutionSlot *slot = &s->slots[task->home];
  luaX_checksync(pthread_mutex_lock(&slot->mutex));
  queueordinary(s, slot, task);
  if (!keepsslot(task->reason)) wakequeued(s, task);
  luaX_checksync(pthread_mutex_unlock(&slot->mutex));
}

/* Fresh children and unpinned resource continuations need no native permit.
** Publish before checking capacity. Either a free slot is visible or its return will
** observe runnable work. The first publication also starts a slot watcher.
** A thief may retire the task as soon as the slot mutex is released. */
static void enqueuelocal (LuaScheduler *s, LuaScheduledTask *task) {
  LuaExecutionSlot *slot = &s->slots[task->home];
  unsigned prior, i;
  int serial = s->config.slots == 1 && task->reason == SC_RESOURCE;
  luaX_checksync(pthread_mutex_lock(&slot->mutex));
  prior = queueordinary(s, slot, task);
  luaX_checksync(pthread_mutex_unlock(&slot->mutex));
  if (__atomic_load_n(&s->searching, __ATOMIC_SEQ_CST) == 0) return;
  if (prior != 0 && luaSC_nativeactive(s) == 0) {
    for (i = 0; i < s->config.slots; i++)
      if (!__atomic_load_n(&s->slots[i].busy, __ATOMIC_SEQ_CST)) break;
    if (i == s->config.slots) return;
  }
  /* One publisher checks all queues. Clear the claim under the lock
  ** before scanning so a later publication always gets a fresh check. */
  if (prior && __atomic_load_n(&s->waking, __ATOMIC_SEQ_CST)) return;
  if (__atomic_exchange_n(&s->waking, 1, __ATOMIC_SEQ_CST)) return;
  lock(s);
  __atomic_store_n(&s->waking, 0, __ATOMIC_SEQ_CST);
  /* On a single processor a host and its worker can repeatedly preempt
  ** each other on a resource handoff. Notify both regular carriers in one
  ** pass on the first arrival rather than signalling them on separate sends. */
  wakework(s, serial && !prior && !luaSC_nativeactive(s));
  unlock(s);
}

/* A channel peer can inherit this slot at the next suspension. Bound the
** reservation to the next full poll interval. Publish sooner if the owner
** enters native code or releases capacity. Only the owner moves the peer. */
l_sinline LuaScheduledTask *takesuccessor (LuaExecutionSlot *slot) {
  LuaScheduledTask *peer = __atomic_load_n(&slot->successor, __ATOMIC_RELAXED);
  if (peer != NULL)
    __atomic_store_n(&slot->successor, NULL, __ATOMIC_RELAXED);
  return peer;
}

l_sinline void publishsuccessor (LuaScheduledTask *task) {
  if (task->fiber.execution.allocation_cache != NULL) {
    LuaScheduledTask *peer = takesuccessor(task->slot);
    if (peer != NULL) enqueuelocal(task->scheduler, peer);
  }
}

/* Exchange at most eight queued tasks with a peer, rotating the first peer.
** Never hold two local-queue mutexes together. Queued batches remain rooted
** by the engine's admitted task registry. */
static LuaScheduledTask *stealwork (LuaScheduler *s, unsigned index,
                                    LuaCarrier *carrier, int idle) {
  LuaExecutionSlot *local = &s->slots[index];
  LuaScheduledTask *task;
  unsigned i;
  uint64_t now = idle ? 0 : monotonicns();
  for (i = 0; i < s->config.slots; i++) {
    unsigned peer_index = (local->steal_cursor + i) % s->config.slots;
    LuaExecutionSlot *peer = &s->slots[peer_index];
    LuaScheduledTask *head = NULL, *tail = NULL;
    unsigned count, moved = 0, retained = 0;
    int broadcast;
    if (peer_index == index) continue;
    /* A busy processor helps peers that have stopped dispatching. Idle
    ** processors always search every queue, regardless of this hint. */
    if (!idle && now < __atomic_load_n(&peer->progress, __ATOMIC_RELAXED) +
                        DEFAULT_SLICE_NS) continue;
    luaX_checksync(pthread_mutex_lock(&peer->mutex));
    count = peer->count / 2 + peer->count % 2;
    if (count > 8) count = 8;
    task = takefor(peer, carrier, &broadcast, !idle);
    /* A periodic peer turn runs one task. Only replenish an empty local
    ** queue in batches. Broadcast waiters always stay on their home queue. */
    if (idle && task != NULL && !broadcast) {
      while (moved + 1 < count && peer->ordinary_turns < ORDINARY_TURNS) {
        LuaScheduledTask *extra = takeordinary(peer, carrier, 0);
        if (extra == NULL) break;
        appendrun(&head, &tail, extra, extra);
        moved++;
        retained += retainedwork(extra);
      }
    }
    luaX_checksync(pthread_mutex_unlock(&peer->mutex));
    if (task != NULL) {
      if (head != NULL) {
        luaX_checksync(pthread_mutex_lock(&local->mutex));
        appendrun(&local->head, &local->tail, head, tail);
        local->count += moved;
        local->retained += retained;
        luaX_checksync(pthread_mutex_unlock(&local->mutex));
      }
      local->steal_cursor = (peer_index + 1) % s->config.slots;
      return task;
    }
  }
  return NULL;
}

/* Direct handoffs consume the same dispatch budget as ordinary turns.
** Only the slot owner advances it. Other carriers sample progress. */
l_sinline unsigned localdispatch (LuaExecutionSlot *slot) {
  if ((slot->local_dispatches & 7) == 0)
    __atomic_store_n(&slot->progress, monotonicns(), __ATOMIC_RELAXED);
  return ++slot->local_dispatches;
}

/* Periodically prefer peer work even when the local queue stays nonempty.
** A yielding local workload must not monopolize the available carriers while
** eligible work waits on a busy peer. The slot keeps its position across
** carrier changes, including native calls and managed reentry.
** Like Go's periodic global-queue check, this bounds a local scheduling burst
** without adding an engine-wide transaction to ordinary dispatch. */
static LuaScheduledTask *localwork (LuaScheduler *s, unsigned index,
                                    LuaCarrier *carrier) {
  LuaExecutionSlot *local = &s->slots[index];
  LuaScheduledTask *task;
  int broadcast;
  if (s->config.slots > 1 && localdispatch(local) == LOCAL_DISPATCH_BURST) {
    local->local_dispatches = 0;
    task = stealwork(s, index, carrier, 0);
    if (task != NULL) return task;
  }
  luaX_checksync(pthread_mutex_lock(&local->mutex));
  task = takefor(local, carrier, &broadcast, 1);
  luaX_checksync(pthread_mutex_unlock(&local->mutex));
  return task != NULL ? task : stealwork(s, index, carrier, 1);
}

static void bindslot (LuaScheduledTask *task, LuaExecutionSlot *slot) {
  task->slot = slot;
  task->fiber.execution.allocation_cache = slot != NULL ? &slot->allocation : NULL;
}

static void *workerowner (LuaScheduledTask *task) {
  lua_assert(!task->external);
  return cast(void *, cast(uintptr_t, task) | TASK_SLOT_TAG);
}

static void *taskowner (LuaScheduledTask *task) {
  if (!task->external) return workerowner(task);
  /* Provider tasks live on foreign stacks. Only expose the leased Lua
  ** thread to recall. During stack construction there is no lease yet. */
  if (task->root.thread == NULL) return task;
  return cast(void *, cast(uintptr_t, task->root.thread) | PROVIDER_SLOT_TAG);
}

/* A nested coroutine or an unencoded slot offers capacity here instead of
** publishing an offer on the scheduled root's stack gate. */
static void *nativeowner (LuaScheduledTask *task) {
  return cast(void *, cast(uintptr_t, task) | NATIVE_SLOT_TAG);
}

static int changeslot (LuaExecutionSlot *slot, void *previous, void *next) {
  return __atomic_compare_exchange_n(&slot->owner, &previous, next, 0,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static int takeoffer (lua_State *L, LuaStackWord offer) {
  LuaStackGate *gate = &L->stack_gate;
  LuaStackWord word = __atomic_load_n(&gate->word, __ATOMIC_SEQ_CST);
  do {
    if ((word & LUA_GATE_OFFER_MASK) != offer) return 0;
  } while (!__atomic_compare_exchange_n(&gate->word, &word,
               word & ~LUA_GATE_OFFER_MASK, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
  return 1;
}

/* Under the scheduler mutex the recall flag protects either a scheduled
** task's root or a provider's stack lease until the last gate access.
** The gate identifies this slot even if the owner changed in between. */
static int recallslot (LuaScheduler *s, LuaExecutionSlot *slot, void *owner,
                       void *next) {
  uintptr_t tagged = cast(uintptr_t, owner);
  if ((tagged & SLOT_TAGS) == NATIVE_SLOT_TAG) return changeslot(slot, owner, next);
  if (((tagged & SLOT_TAGS) == TASK_SLOT_TAG ||
       (tagged & SLOT_TAGS) == PROVIDER_SLOT_TAG) && slot->stack_offer != 0) {
    void *record = cast(void *, tagged & ~cast(uintptr_t, SLOT_TAGS));
    int taken = 0;
    /* Announce the borrow, then revalidate identity before dereferencing.
    ** Retirement either observes the borrow or has removed this owner. */
    __atomic_store_n(&s->recalling, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&slot->owner, __ATOMIC_SEQ_CST) == owner) {
      if ((tagged & SLOT_TAGS) == PROVIDER_SLOT_TAG)
        taken = takeoffer(record, slot->stack_offer);
      else {
        LuaScheduledTask *task = record;
        taken = !luaSC_complete(task) && takeoffer(task->root.thread, slot->stack_offer);
      }
    }
    if (taken) {
      __atomic_store_n(&slot->busy, 0, __ATOMIC_SEQ_CST);
      __atomic_store_n(&slot->owner, next, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&s->recalling, 0, __ATOMIC_SEQ_CST);
    return taken;
  }
  return 0;
}

/* After withdrawing the owner, join any recall that could still see
** its address before releasing the task root or callback stack. */
static void finishrecall (LuaScheduler *s) {
  if (__atomic_load_n(&s->recalling, __ATOMIC_SEQ_CST)) {
    lock(s);
    unlock(s);
  }
}

/* A slot has become available. Give a blocked native return first access.
** Task completion, saved contexts and other host predicates use changed. */
static void wakecapacity (LuaScheduler *s) {
  if (__atomic_load_n(&s->reentry_waiting, __ATOMIC_RELAXED) != 0)
    luaX_checksync(pthread_cond_signal(&s->reentry_changed));
  else wakework(s, 0);
}

static void cachereturned (void *context) {
  LuaScheduler *s = context;
  lock(s);
  wakecapacity(s);
  unlock(s);
}

static void slotreturned (LuaScheduler *s) {
  /* Demand publication precedes a waiter's final slot scan. Either that scan
  ** observes this return, or this observer check sees demand and signals under
  ** the scheduler mutex. A return with no demand needs no global transaction. */
  if (__atomic_load_n(&s->reentry_waiting, __ATOMIC_SEQ_CST) != 0 ||
      __atomic_load_n(&s->ready_slots, __ATOMIC_SEQ_CST) != 0 ||
      (s->config.slots > 1 && luaC_workerready(s->global))) {
    lock(s);
    wakecapacity(s);
    unlock(s);
  }
}

static void releaseownedslot (LuaExecutionSlot *slot, LuaScheduledTask *task) {
  lua_assert(__atomic_load_n(&slot->owner, __ATOMIC_RELAXED) == taskowner(task));
  /* Only dispatched carriers set this hint. Providers acquire an idle
  ** slot directly, or recall one whose busy bit has already been cleared. */
  if (!task->external) __atomic_store_n(&slot->busy, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n(&slot->owner, NULL, __ATOMIC_SEQ_CST);
}

static int releaseslot (LuaScheduledTask *task) {
  LuaExecutionSlot *slot = task->slot;
  int managed = task->fiber.execution.allocation_cache != NULL;
  LuaStackWord offer = task->stack_offer;
  if (slot == NULL) return 0;
  if (managed) {
    /* A resource wait can hold the engine mutex here. The caller wakes
    ** eligible carriers after the capacity return. */
    LuaScheduledTask *peer = takesuccessor(slot);
    if (peer != NULL) {
      luaX_checksync(pthread_mutex_lock(&slot->mutex));
      queueordinary(task->scheduler, slot, peer);
      luaX_checksync(pthread_mutex_unlock(&slot->mutex));
    }
  }
  bindslot(task, NULL);
  task->stack_offer = 0;
  if (offer != 0 && !takeoffer(task->root.thread, offer)) return 0;
  if (managed || offer != 0) releaseownedslot(slot, task);
  else if (!changeslot(slot, nativeowner(task), NULL)) return 0;
  return 1;
}

void luaSC_releaseslot (LuaScheduledTask *task) {
  if (releaseslot(task)) slotreturned(task->scheduler);
}

static void withdrawslot (LuaScheduledTask *task) {
  LuaScheduler *s = task->scheduler;
  LuaExecutionSlot *slot = task->slot;
  if (task->fiber.execution.allocation_cache == NULL) return;
  lua_assert(slot != NULL &&
             __atomic_load_n(&slot->owner, __ATOMIC_RELAXED) == taskowner(task));
  /* The remembered slot can be claimed by another task. Any allocator
  ** borrow ends before the owner word makes that slot recallable. */
  task->fiber.execution.allocation_cache = NULL;
  luaSC_noteoffer(slot);
  __atomic_store_n(&slot->busy, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n(&slot->owner, nativeowner(task), __ATOMIC_SEQ_CST);
  /* A reentry registered before publication may already be asleep. A later
  ** reentry can see and claim the reservation in its final slot scan. */
  if (__atomic_load_n(&s->reentry_waiting, __ATOMIC_SEQ_CST) != 0)
    luaSC_releaseslot(task);
}

/* Reservation hooks cannot acquire a bookkeeping mutex. */
static int pincarrier (LuaExecution *execution) {
  LuaScheduledTask *task = execution->context;
  LuaScheduledTask *expected = NULL;
  LuaCarrier *carrier = task->carrier;
  if (task->external) return 1;  /* the provider already owns this thread */
  if (!__atomic_compare_exchange_n(&carrier->reserved, &expected, task, 0,
        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && expected != task) return 0;
  __atomic_store_n(&task->affinity, carrier, __ATOMIC_RELEASE);
  return 1;
}

static void unpincarrier (LuaExecution *execution) {
  LuaScheduledTask *task = execution->context;
  if (!task->external &&
      __atomic_load_n(&task->native, __ATOMIC_RELAXED) == 0) {
    LuaCarrier *carrier = __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE);
    lua_assert(carrier == task->carrier);
    /* Only this running carrier gains eligibility for other tasks. It checks
    ** its queues again at dispatch, after publishing this task's outcome. */
    __atomic_store_n(&task->affinity, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&carrier->reserved, NULL, __ATOMIC_RELEASE);
  }
}

static void pause (LuaScheduledTask *task, int reason) {
  LuaExecution *execution = &task->fiber.execution;
  LuaCarrier *origin = task->carrier;
  LuaCarrier *affinity = __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE);
  lua_assert(!task->external && execution->managed_depth == 0);
  lua_assert(execution->native_depth == 0 || affinity != NULL);
  UNUSED(affinity);
  dropcachednative(task, 1);
  /* A carrier can pass managed capacity to its next task after a return
  ** or park. Native offers still use the ordinary release path. */
  if (!keepsslot(reason) && reason != SC_PRODUCER &&
      ((reason != SC_DONE && reason != SC_RESOURCE) ||
       execution->allocation_cache == NULL ||
       task->stack_offer != 0))
    luaSC_releaseslot(task);
  task->reason = reason;
  if (reason != SC_RESOURCE || !transfer(task, origin))
    luaCT_pause(&task->fiber);
  if (execution->native_depth == 0) {
    /* A standby record can be retired and started on another pthread.
    ** Base carriers keep their identity throughout the engine lifetime. */
    if (origin != task->carrier || origin->standby)
      luaD_rebindexecution(execution);
  }
  else lua_assert(task->carrier == affinity);  /* opaque frames never migrate */
  if (reason == SC_RESOURCE && task->carrier->outgoing != NULL) {
    /* The transfer has now saved the complete predecessor stack. This
    ** carrier may differ from the one on which we originally parked. */
    LuaScheduledTask *saved = task->carrier->outgoing;
    task->carrier->outgoing = NULL;
    publishpark(task->scheduler, saved, 0);
  }
}

static int tryslot (LuaScheduledTask *task, int reclaim) {
  LuaScheduler *s = task->scheduler;
  unsigned i;
  for (i = 0; i < s->config.slots; i++) {
    LuaExecutionSlot *slot = &s->slots[(task->home + i) % s->config.slots];
    void *owner = __atomic_load_n(&slot->owner, __ATOMIC_SEQ_CST);
    void *next = taskowner(task);
    if (owner == NULL ? changeslot(slot, NULL, next)
                      : reclaim && recallslot(s, slot, owner, next)) {
      bindslot(task, slot);
      return 1;
    }
  }
  return 0;
}

static int reclaimoffer (LuaExecution *execution) {
  LuaScheduledTask *task = execution->context;
  LuaExecutionSlot *slot = task->slot;
  LuaStackWord offer = task->stack_offer;
  if (slot == NULL) return 0;
  task->stack_offer = 0;
  if (offer != 0 ? !takeoffer(task->root.thread, offer)
                 : !changeslot(slot, nativeowner(task), taskowner(task))) return 0;
  execution->allocation_cache = &slot->allocation;
  return 1;
}

int luaSC_trymanaged (LuaExecution *execution) {
  LuaScheduler *s = execution->scheduler;
  lua_assert(s != NULL && execution->native_depth != 0);
  return execution->allocation_cache != NULL ||
    (__atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) == 0 &&
     reclaimoffer(execution));
}

void luaSC_entermanaged (LuaExecution *execution) {
  LuaScheduledTask *task = execution->context;
  LuaScheduler *s = task->scheduler;
  lua_assert(execution->allocation_cache == NULL);
  if (execution->native_depth == 0) {
    pause(task, SC_READY);
    lua_assert(task->slot != NULL);
  }
  else {
    /* Compete for a free slot without entering the queue's mutex. A waiter
    ** already blocked for a slot gets priority over newer returns. */
    if (__atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) == 0) {
      if (reclaimoffer(execution)) return;
      task->slot = NULL;
      if (tryslot(task, 0)) return;
    }
    else luaSC_releaseslot(task);
    /* A synchronous reentry cannot move an opaque native activation. There
    ** are slots + native_limit carriers, so a waiting callback cannot occupy
    ** the last carrier able to dispatch queued managed work. */
    task->queued_return = 1;
    lock(s);
    __atomic_fetch_add(&s->reentry_waiting, 1, __ATOMIC_SEQ_CST);
    while (!tryslot(task, 1))
      luaX_checksync(pthread_cond_wait(&s->reentry_changed, &s->mutex));
    if (__atomic_sub_fetch(&s->reentry_waiting, 1, __ATOMIC_SEQ_CST) == 0)
      wakework(s, 1);
    unlock(s);
  }
}

void luaSC_leavemanaged (LuaExecution *execution) {
  LuaScheduledTask *task = execution->context;
  lua_assert(execution->native_depth != 0);
  /* Retain a slot through owner-local host/API sequences. Parking and native
  ** withdrawal release it. Ordinary API calls don't transact on a VM permit. */
  if (execution->trusted == NULL ||
      execution->native_depth > execution->trusted->native_depth) {
    if (task->external) luaSC_releaseslot(task);
    else withdrawslot(task);
  }
}

enum { NATIVE_WAITING = 1, NATIVE_PERMIT = 2 };

static unsigned permitcount (uint64_t state) {
  return cast(uint32_t, state) / NATIVE_PERMIT;
}

unsigned luaSC_nativeactive (const LuaScheduler *s) {
  return permitcount(__atomic_load_n(&s->native, __ATOMIC_ACQUIRE));
}

static unsigned backednative (const LuaScheduler *s) {
  return cast_uint(__atomic_load_n(&s->native, __ATOMIC_ACQUIRE) >> 32);
}

static unsigned nativeceiling (const LuaScheduler *s) {
  unsigned spare = luaSC_carrierlimit(s) - s->config.slots;
  return spare < s->config.native_limit ? spare : s->config.native_limit;
}

/* Publish backed capacity in the same word as outstanding grants. A grant
** based on the old capacity cannot race a reduction of the worker prefix. */
static void publishcapacity (LuaScheduler *s, unsigned started) {
  unsigned available = started > s->config.slots ? started - s->config.slots : 0;
  unsigned ceiling = nativeceiling(s);
  uint64_t state = __atomic_load_n(&s->native, __ATOMIC_RELAXED);
  uint64_t limit = cast(uint64_t, available < ceiling ? available : ceiling) << 32;
  do {
    if ((state >> 32) == (limit >> 32)) return;
  } while (!__atomic_compare_exchange_n(&s->native, &state,
      limit | cast(uint32_t, state), 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
}

static size_t carrierbytes (size_t block) {
  return (block < LUA_CARRIER_BLOCK / LUA_CARRIER_SMALL
          ? LUA_CARRIER_SMALL : LUA_CARRIER_BLOCK) * sizeof(LuaCarrier);
}

static int ensurecarrierblock (lua_State *L, LuaScheduler *s, unsigned index) {
  LuaCarrier **block = &s->carriers[index];
  size_t size = carrierbytes(index);
  LuaCarrier *fresh, *empty = NULL;
  if (__atomic_load_n(block, __ATOMIC_ACQUIRE) != NULL) return 0;
  fresh = luaM_allocscheduler(L, size);
  if (fresh == NULL)
    return __atomic_load_n(block, __ATOMIC_ACQUIRE) != NULL ? 0 : ENOMEM;
  if (!__atomic_compare_exchange_n(block, &empty, fresh, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED))
    luaM_freescheduler(L, fresh, size);
  return 0;
}

static int preparecarrier (LuaScheduler *s, unsigned index) {
  LuaCarrier *carrier;
  int status;
  if (index < s->initialized_carriers) return 0;
  lua_assert(index == s->initialized_carriers);
  carrier = luaSC_carrier(s, index);
  memset(carrier, 0, sizeof(*carrier));
  carrier->scheduler = s;
  carrier->index = index;
  carrier->cursor = index % s->config.slots;
  carrier->standby = index > s->config.slots;
  status = luaQ_initmonotoniccond(&carrier->changed);
  if (status == 0) s->initialized_carriers++;
  return status;
}

static int startcarrier (LuaScheduler *s, unsigned index) {
  int status = reservethread();
  if (status != 0) return status;
  status = preparecarrier(s, index);
  if (status == 0) {
    LuaCarrier *carrier = luaSC_carrier(s, index);
    /* A reused record can have cached bounds from its previous pthread. */
    carrier->collector_context = (NativeStackContext){0};
    status = pthread_create(&carrier->thread, NULL, carrierentry, carrier);
  }
  if (status != 0) releasethread();
  return status;
}

static void joincarrier (LuaCarrier *carrier) {
  luaX_checksync(pthread_join(carrier->thread, NULL));
  releasethread();
}

/* A retired carrier is outside the live prefix and can no longer touch the
** scheduler. Join outside bookkeeping locks before its slot can be reused. */
static void reapcarrier (LuaScheduler *s) {
  LuaCarrier *carrier = s->retiring;
  if (carrier == NULL || s->joining) return;
  s->joining = 1;
  unlock(s);
  joincarrier(carrier);
  lock(s);
  s->retiring = NULL;
  s->joining = 0;
  kickretirement(s);
  notify(s);
}

static int growcarrier (lua_State *L, LuaScheduledTask *task, int route) {
  LuaScheduler *s = task->scheduler;
  unsigned started;
  int status;
 retry:
  lock(s);
  while ((s->creating || s->joining) && !s->closed) changed(s);
  if (!s->closed) reapcarrier(s);
  while ((s->creating || s->joining) && !s->closed) changed(s);
  started = luaSC_workercount(s);
  if (route ? nativeroute(task)
                    : luaSC_nativeactive(s) < backednative(s)) status = 0;
  else if (s->closed) status = ECANCELED;
  else if (started >= luaSC_carrierlimit(s) ||
           (!route && backednative(s) == nativeceiling(s)))
    status = route ? NATIVE_NO_ROUTE : 0;
  else if (__atomic_load_n(&s->carriers[luaSC_blockindex(started)],
                          __ATOMIC_ACQUIRE) == NULL) {
    /* A backing allocation can enter the collector or the host allocator.
    ** Hold neither the scheduler lock nor its creation reservation. */
    unlock(s);
    lua_lock(L);
    status = ensurecarrierblock(L, s, luaSC_blockindex(started));
    lua_unlock(L);
    luaSC_releaseslot(task);
    if (status != 0) return status;
    goto retry;
  }
  else {
    s->creating = 1;
    unlock(s);
    status = startcarrier(s, started);
    lock(s);
    if (status == 0) {
      __atomic_store_n(&s->created, started + 1, __ATOMIC_RELEASE);
      publishcapacity(s, started + 1);
    }
    s->creating = 0;
    kickretirement(s);
    notify(s);
    if (s->closed) status = ECANCELED;
  }
  unlock(s);
  return status;
}

/* No opaque frames exist yet. Yield the managed slot while creating or
** waiting for the publication of a new carrier. */
static int provision (lua_State *L, LuaScheduledTask *task, int route, int detached) {
  LuaExecution *execution = &task->fiber.execution;
  LuaWorldScope scope = {0};
  int status, owns = !detached && execution->managed_depth != 0;
  if (owns) scope = luaW_detach(L);
  luaSC_releaseslot(task);
  status = growcarrier(L, task, route);
  luaSC_entermanaged(execution);
  if (owns) luaW_attach(L, scope);
  return status;
}

static int trynative (LuaScheduler *s) {
  uint64_t state = __atomic_load_n(&s->native, __ATOMIC_SEQ_CST);
  while (permitcount(state) < state >> 32) {
    if (__atomic_compare_exchange_n(&s->native, &state, state + NATIVE_PERMIT, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
      unsigned admitted = permitcount(state) + 1;
      unsigned peak = __atomic_load_n(&s->native_peak, __ATOMIC_RELAXED);
      while (peak < admitted &&
             !__atomic_compare_exchange_n(&s->native_peak, &peak, admitted, 0,
                                           __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
      return 1;
    }
  }
  return 0;
}

static void clearnativequeue (LuaScheduler *s) {
  if (s->native_waiters.head == NULL)
    __atomic_fetch_and(&s->native, ~cast(uint64_t, NATIVE_WAITING),
                      __ATOMIC_SEQ_CST);
}

int luaSC_setcarrierlimit (LuaScheduler *s, unsigned limit, int remember) {
  unsigned old;
  if (limit <= s->config.slots || limit > s->config.carriers) return EINVAL;
  lock(s);
  if (s->closed) { unlock(s); return ECANCELED; }
  old = luaSC_carrierlimit(s);
  __atomic_store_n(&s->carrier_limit, limit, __ATOMIC_RELEASE);
  if (remember)
    __atomic_store_n(&s->global->scheduler_thread_limit, limit, __ATOMIC_RELEASE);
  publishcapacity(s, luaSC_workercount(s));
  if (limit < old) kickretirement(s);
  if (limit > old) wakework(s, 1);
  unlock(s);
  if (limit > old) {
    LuaWaiter *waiter;
    /* A larger ceiling can let sleepers provision a thread even when no
    ** existing native call is able to return a permit. */
    luaX_checksync(pthread_mutex_lock(&s->native_mutex));
    waiter = s->native_waiters.head;
    s->native_waiters.head = NULL;
    s->native_waiters.tail = &s->native_waiters.head;
    clearnativequeue(s);
    if (waiter != NULL) luaSC_wakewaiters(waiter, 0);
    luaX_checksync(pthread_mutex_unlock(&s->native_mutex));
  }
  return 0;
}

/* Wake enough contenders to cover currently free permits. An opaque short
** call can reuse the permit while a contender dispatches. A direct transfer
** gives a queued waiter ownership before wake. */
static LuaWaiter *selectnative (LuaScheduler *s, int transfer) {
  LuaWaiter *waiter = s->native_waiters.head;
  LuaScheduledTask *task;
  uint64_t state;
  if (waiter == NULL) return NULL;
  task = waiter->execution->context;
  lua_assert(!__atomic_load_n(&task->native, __ATOMIC_RELAXED) &&
             !task->native_notified);
  state = __atomic_load_n(&s->native, __ATOMIC_SEQ_CST);
  if (transfer) {
    if (permitcount(state) > state >> 32) return NULL;
    __atomic_store_n(&task->native, 1, __ATOMIC_RELAXED);
  }
  else {
    if (permitcount(state) +
        __atomic_load_n(&s->native_notices, __ATOMIC_SEQ_CST) >=
          state >> 32) return NULL;
    __atomic_fetch_add(&s->native_notices, 1, __ATOMIC_SEQ_CST);
    task->native_notified = 1;
  }
  luaQ_takewaiter(waiter);
  clearnativequeue(s);
  return waiter;
}

static int awaitnative (lua_State *L, LuaScheduledTask *task, int detached) {
  LuaScheduler *s = task->scheduler;
  LuaWaiter *handoff = NULL, *notice;
  int status = 0, growth_open = 1;
  luaX_checksync(pthread_mutex_lock(&s->native_mutex));
  /* Publish the queue bit before the final capacity check. A returning
  ** permit either precedes that check or will take this mutex to grant it. */
  while (!__atomic_load_n(&task->native, __ATOMIC_RELAXED) && status == 0) {
    __atomic_fetch_or(&s->native, NATIVE_WAITING, __ATOMIC_SEQ_CST);
    if (trynative(s)) {
      __atomic_store_n(&task->native, 1, __ATOMIC_RELAXED);
      break;
    }
    if (growth_open && backednative(s) < nativeceiling(s)) {
      clearnativequeue(s);
      luaX_checksync(pthread_mutex_unlock(&s->native_mutex));
      status = provision(L, task, 0, detached);
      luaX_checksync(pthread_mutex_lock(&s->native_mutex));
      if (status == ECANCELED) { growth_open = 0; status = 0; }
      continue;
    }
    if (luaQ_waitstopfifo(L, &s->native_mutex, &s->native_waiters)) status = ECANCELED;
    if (task->native_notified) {
      task->native_notified = 0;
      __atomic_fetch_sub(&s->native_notices, 1, __ATOMIC_SEQ_CST);
    }
  }
  if (status != 0 && __atomic_load_n(&task->native, __ATOMIC_RELAXED)) {
    __atomic_store_n(&task->native, 0, __ATOMIC_RELAXED);
    handoff = selectnative(s, 1);  /* cancellation raced with a direct grant */
    if (handoff == NULL)
      __atomic_fetch_sub(&s->native, NATIVE_PERMIT, __ATOMIC_SEQ_CST);
  }
  /* If a selected task canceled or took one of several available permits,
  ** another waiter can use the remaining capacity. */
  notice = selectnative(s, 0);
  clearnativequeue(s);
  luaX_checksync(pthread_mutex_unlock(&s->native_mutex));
  if (handoff != NULL) luaQ_wakewaiter(handoff);
  if (notice != NULL) luaQ_wakewaiter(notice);
  return status;
}

static void __attribute__((noinline)) enternewnative (LuaExecution *execution,
                                                       lua_State *L) {
  LuaScheduledTask *task = execution->context;
  LuaScheduler *s = task->scheduler;
  LuaWorldScope depth = {0};
  int stoppable = L->close_active == 0 && L->errorJmp != NULL &&
                  L->errorJmp == execution->protected;
  int detached = 0, status = 0, managed = execution->managed_depth != 0;
  task->native_pending = 1;
  task->native_routing = ROUTE_RECHECK;
 retryroute:
  while (!nativecarrier(task, task->carrier)) {
    lua_assert(execution->pin_depth == 0);
    if (!nativeroute(task)) {
      status = luaSC_workercount(s) >= luaSC_carrierlimit(s) ? NATIVE_NO_ROUTE
                                                           : provision(L, task, 1, detached);
      if (status == 0) continue;
      if (status != NATIVE_NO_ROUTE && status != ECANCELED) goto failed;
      /* With every route reserved, wait for a pin owner to release its
      ** carrier. A stopped admission can still unwind on this carrier. */
      if (stoppable && __atomic_load_n(&task->root.stop_requested, __ATOMIC_ACQUIRE))
        goto failed;
      task->native_routing = stoppable ? ROUTE_STOP_ONLY : 0;
    }
    if (managed && !detached) { depth = luaW_detach(L); detached = 1; }
    pause(task, SC_READY);
    task->native_routing = ROUTE_RECHECK;
    if (stoppable && __atomic_load_n(&task->root.stop_requested, __ATOMIC_ACQUIRE))
      goto failed;
  }
  if (!__atomic_load_n(&task->native, __ATOMIC_RELAXED)) {
    if (trynative(s))
      __atomic_store_n(&task->native, 1, __ATOMIC_RELAXED);
    else {
      if (managed && !detached) { depth = luaW_detach(L); detached = 1; }
      status = awaitnative(L, task, detached);
      if (status != 0) goto failed;
      if (!nativecarrier(task, task->carrier)) {
        returnnative(task, 0);
        goto retryroute;
      }
    }
  }
  if (!pincarrier(execution)) abort();
  /* With one slot, a queued task normally waits for the running Lua
  ** task to yield or finish. Wake a sleeper when native admission can
  ** turn that slot into a recallable offer. A later enqueue wakes its
  ** own carrier after publishing the runnable count. */
  if (s->config.slots == 1 &&
      __atomic_load_n(&s->ready_slots, __ATOMIC_SEQ_CST) != 0) {
    lock(s);
    if (s->slot_watcher == NULL) wakesearch(s);
    unlock(s);
  }
  /* Admission still owns this grant if reattachment parks for GC. */
  if (detached) luaW_attach(L, depth);
  task->native_pending = task->native_routing = 0;
  if (l_unlikely(luaTK_hasstops(L))) {
    if (!managed) lua_lock(L);
    luaTK_checkstop(L);
    if (!managed) lua_unlock(L);
  }
  if (!managed) luaSC_releaseslot(task); /* trusted hook/adapter now enters opaque C */
  return;
 failed:
  task->native_pending = task->native_routing = 0;
  if (detached) luaW_attach(L, depth);
  else if (!managed) lua_lock(L);
  luaTK_checkstop(L);
  luaD_throw(L, LUA_ERRMEM);
}

static struct timespec deadlineafter (long ns) {
  struct timespec until;
  luaX_checksync(clock_gettime(CLOCK_MONOTONIC, &until));
  until.tv_nsec += ns;
  if (until.tv_nsec >= 1000000000) {
    until.tv_nsec -= 1000000000;
    until.tv_sec++;
  }
  return until;
}

/* Give the carrier a bounded turn before the host competes for buffered
** replies. Only a short burst with another CPU available merits polling.
** Publish and withdraw first. The VM outlives the turn, but the scheduler
** and channel may change while the host is outside managed execution. */
void luaSC_yieldbatch (lua_State *L) {
  global_State *g = G(L);
  LuaWorldScope scope;
  unsigned idle = HOST_IDLE;
  unsigned state;
  state = L->wake_tail != NULL && L->wake_tail->batched == LUA_SC_BATCH_LOCAL &&
          L->wake_tail->scheduler->config.slots > 1
        ? HOST_POLLING : HOST_WAITING;
  if (!__atomic_compare_exchange_n(&g->host_turn, &idle, state, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return;
  /* A poll or full publication can leave no private group. Register
  ** before checking the published work. The world lock protects the
  ** scheduler pointer even if the previous group has already retired. */
  if (L->wake_count <= 1 || state == HOST_WAITING) {
    LuaScheduler *s;
    int queued;
    luaX_checksync(pthread_mutex_lock(&g->world.mutex));
    s = __atomic_load_n(&g->scheduler, __ATOMIC_ACQUIRE);
    queued = s != NULL && __atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) &&
             __atomic_load_n(&s->ready_slots, __ATOMIC_SEQ_CST);
    /* Check for a deferred wake even if withdrawal will publish a
    ** partial group. A short group may otherwise share a pending wake. */
    if (queued && s->config.slots > 1 && luaSC_runnable(s) > LOCAL_WAKE_BATCH) {
      lock(s);
      wakework(s, 0);
      unlock(s);
    }
    luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
    if (!queued && L->wake_count <= 1) {
      __atomic_store_n(&g->host_turn, HOST_IDLE, __ATOMIC_RELEASE);
      return;
    }
  }
  scope = luaW_suspendapi();
  if (state == HOST_POLLING) {
    for (unsigned i = 0; i < HOST_SPINS; ++i) {
      if (__atomic_load_n(&g->host_turn, __ATOMIC_ACQUIRE) != HOST_POLLING)
        break;
      lua_spinpause();
    }
    /* Either the notifier finished without the mutex or it must take
    ** the mutex and recheck before signalling a sleeping host. */
    if (!__atomic_compare_exchange_n(&g->host_turn, &state, HOST_WAITING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      lua_assert(state == HOST_NOTIFIED);
      __atomic_store_n(&g->host_turn, HOST_IDLE, __ATOMIC_RELEASE);
      luaW_restoreapi(scope);
      return;
    }
  }
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  if (__atomic_load_n(&g->host_turn, __ATOMIC_RELAXED) == HOST_WAITING) {
    struct timespec until = deadlineafter(HOST_TURN_NS);
    int status = luaQ_timedwait(&g->world.changed, &g->world.mutex, &until);
    if (status != ETIMEDOUT) luaX_checksync(status);
  }
  __atomic_store_n(&g->host_turn, HOST_IDLE, __ATOMIC_RELEASE);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  luaW_restoreapi(scope);
}

static void signalhost (global_State *g) {
  unsigned state = __atomic_load_n(&g->host_turn, __ATOMIC_ACQUIRE);
  if (state == HOST_POLLING &&
      __atomic_compare_exchange_n(&g->host_turn, &state, HOST_NOTIFIED, 0,
                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return;
  if (state != HOST_WAITING) return;
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  if (__atomic_load_n(&g->host_turn, __ATOMIC_RELAXED) == HOST_WAITING) {
    __atomic_store_n(&g->host_turn, HOST_NOTIFIED, __ATOMIC_RELEASE);
    luaX_checksync(pthread_cond_broadcast(&g->world.changed));
  }
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
}

/* A batch drainer can suppress redundant wakes. Withdraw that promise
** before entering native code or continuing past a full poll interval.
** Publication and the final check pair just as they do on slot return. */
static void longturn (LuaScheduledTask *task) {
  LuaScheduler *s = task->scheduler;
  task->short_polls = 0;
  if (task->fiber.execution.allocation_cache == NULL ||
      __atomic_load_n(&task->slot->busy, __ATOMIC_RELAXED) < SLOT_DRAINING)
    return;
  __atomic_store_n(&task->slot->busy, SLOT_BUSY, __ATOMIC_SEQ_CST);
  signalhost(s->global);
  if (__atomic_load_n(&s->ready_slots, __ATOMIC_SEQ_CST) != 0) {
    lock(s);
    /* A large native reserve must not turn a batch into a broadcast. */
    wakework(s, luaSC_nativeactive(s) == 0);
    unlock(s);
  }
}

void luaSC_enternative (LuaScheduledTask *task, lua_State *L) {
  LuaExecution *execution = &task->fiber.execution;
  lua_assert(execution->native_depth == 0);
  lua_assert(!task->native_pending);
  if (task->short_polls) longturn(task);
  publishsuccessor(task);
  if (__atomic_load_n(&task->native, __ATOMIC_RELAXED) == 0)
    enternewnative(execution, L);
  else if (execution->managed_depth == 0) luaSC_releaseslot(task);
}

/* A queued return has already removed itself from reentry_waiting.
** Check for competing work once the outer frame can give up its permit.
** A caller that never queued still gets a short burst before handing off. */
void luaSC_endnative (LuaScheduledTask *task, lua_State *L) {
  enum { RETURN_BURST = 8 };
  LuaScheduler *s = task->scheduler;
  int queued = task->queued_return;
  task->queued_return = 0;
  if (s->config.slots == 1 || s->config.quantum_polls != 0 ||
      task->external || task->fiber.execution.pin_depth != 0 ||
      (!queued && !__atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE))) {
    task->native_used = 1;
    return;
  }
  if (queued) task->native_used = 1;
  else {
    if (task->native_used == 0) task->native_used = 1;
    if (task->native_used < 1 + RETURN_BURST) task->native_used++;
    if (task->native_used < 1 + RETURN_BURST) return;
  }
  task->polls = 1;
  L->poll_remaining = 1;
}

static void returnnative (LuaScheduledTask *task, int handoff) {
  LuaScheduler *s = task->scheduler;
  LuaWaiter *waiter = NULL;
  __atomic_store_n(&task->native, 0, __ATOMIC_RELAXED);
  if (handoff &&
      (__atomic_load_n(&s->native, __ATOMIC_ACQUIRE) & NATIVE_WAITING)) {
    luaX_checksync(pthread_mutex_lock(&s->native_mutex));
    waiter = selectnative(s, 1);
    luaX_checksync(pthread_mutex_unlock(&s->native_mutex));
  }
  if (waiter == NULL) {
    uint64_t previous = __atomic_fetch_sub(&s->native, NATIVE_PERMIT,
                                          __ATOMIC_SEQ_CST);
    lua_assert(permitcount(previous) != 0);
    if (previous & NATIVE_WAITING) {
      if (permitcount(previous) +
          __atomic_load_n(&s->native_notices, __ATOMIC_SEQ_CST) <=
            backednative(s)) {
        luaX_checksync(pthread_mutex_lock(&s->native_mutex));
        waiter = selectnative(s, 0);
        clearnativequeue(s);
        luaX_checksync(pthread_mutex_unlock(&s->native_mutex));
      }
    }
  }
  if (waiter != NULL) luaQ_wakewaiter(waiter);
  if (l_unlikely(luaSC_workercount(s) > luaSC_carrierlimit(s))) {
    lock(s);
    kickretirement(s);
    unlock(s);
  }
}

/* A grant belongs to admission until it finishes, including a grant by
** another execution while the waiter's context is still being saved. */
l_sinline int cachednative (const LuaScheduledTask *task) {
  return __atomic_load_n(&task->native, __ATOMIC_RELAXED) != 0 &&
    task->fiber.execution.native_depth == 0 && !task->native_pending;
}

/* A cached permit cannot follow a task into a park. */
static void dropcachednative (LuaScheduledTask *task, int handoff) {
  if (cachednative(task)) {
    task->native_deadline = 0;
    task->native_used = 0;
    returnnative(task, handoff);
    if (task->fiber.execution.pin_depth == 0)
      unpincarrier(&task->fiber.execution);
  }
}

void luaSC_restorenative (LuaExecution *execution) {
  LuaScheduledTask *task = execution->context;
  if (execution->native_depth == 0) {
    task->native_pending = task->native_routing = 0;
    task->queued_return = 0;
    dropcachednative(task, 1);
  }
}

static int haswork (LuaScheduler *s, LuaCarrier *carrier) {
  unsigned i, j;
  int stopped = luaW_stopped(&s->global->world);
  if (carrier != NULL && !serving(carrier) &&
      __atomic_load_n(&carrier->reserved, __ATOMIC_ACQUIRE) == NULL &&
      __atomic_load_n(&s->native_runnable, __ATOMIC_ACQUIRE) == 0) return 0;
  for (i = 0; i < s->config.slots; i++) {
    LuaExecutionSlot *slot = &s->slots[i];
    LuaScheduledTask *task;
    int found = 0;
    luaX_checksync(pthread_mutex_lock(&slot->mutex));
    found = slot->broadcast_head != NULL && (carrier == NULL || serving(carrier));
    for (task = slot->head; task != NULL && !found; task = task->next) {
      if (carrier != NULL) found = runnableon(task, carrier, stopped);
      else for (j = 0; j < luaSC_workercount(s); j++)
        if (runnableon(task, luaSC_carrier(s, j), stopped)) { found = 1; break; }
    }
    luaX_checksync(pthread_mutex_unlock(&slot->mutex));
    if (found) return 1;
  }
  return 0;
}

/* Capacity or routing changed without a newly queued task. Normal release
** wakes one eligible sleeper; unpin/reentry can enable several routes. */
static int wakeready (LuaScheduler *s, LuaCarrier **head, int all) {
  LuaCarrier **link;
  for (link = head; *link != NULL;) {
    if (haswork(s, *link)) {
      wakecarrier(link);
      if (!all) return 1;
    }
    else link = &(*link)->idle_next;
  }
  return 0;
}

static void wakework (LuaScheduler *s, int all) {
  if (__atomic_load_n(&s->ready_slots, __ATOMIC_ACQUIRE) == 0 ||
      __atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) != 0) {
    wakecollectors(s);
    return;
  }
  if (!wakeready(s, &s->idle, all)) wakeready(s, &s->standby, all);
  wakecollectors(s);
}

static int collectorready (LuaScheduler *s) {
  return s->gc_active < s->config.slots - 1 && luaC_workerready(s->global) &&
    __atomic_load_n(&s->minor_driver, __ATOMIC_ACQUIRE) == NULL &&
    !luaW_stopped(&s->global->world) &&
    __atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) == 0;
}

static void wakecollectors (LuaScheduler *s) {
  unsigned i, available = 0;
  if ((s->idle == NULL && s->standby == NULL) ||
      s->stopping || !collectorready(s)) return;
  for (i = 0; i < s->config.slots; i++)
    available += __atomic_load_n(&s->slots[i].owner, __ATOMIC_ACQUIRE) == NULL;
  if (available > s->config.slots - 1 - s->gc_active)
    available = s->config.slots - 1 - s->gc_active;
  /* Start a timed sleeper if the collector has work but needs a slot. */
  if (available == 0 && s->slot_watcher == NULL) available = 1;
  while (available != 0 && wakesearch(s)) available--;
}

void luaSC_notifygc (global_State *g) {
  LuaScheduler *s = __atomic_load_n(&g->scheduler, __ATOMIC_ACQUIRE);
  if (s == NULL || !__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) ||
      s->config.slots == 1 || !luaC_workerready(g) ||
      __atomic_load_n(&s->minor_driver, __ATOMIC_ACQUIRE) != NULL ||
      luaW_stopped(&g->world)) return;
  LuaGCFrame *frame = luaC_gcframe();
  if (frame && frame->global == g && frame->host_mark && luaC_scanready(g))
    return;
  lock(s);
  wakecollectors(s);
  unlock(s);
}

void luaSC_worldresumed (global_State *g) {
  LuaScheduler *s = __atomic_load_n(&g->scheduler, __ATOMIC_ACQUIRE);
  if (s == NULL || !__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) ||
      (__atomic_load_n(&s->ready_slots, __ATOMIC_ACQUIRE) == 0 &&
       (s->config.slots == 1 || !luaC_workerready(g)))) return;
  lock(s);
  wakework(s, 1);
  unlock(s);
}

static void requesthandoff (LuaExecution *execution, lua_State *L) {
  LuaScheduledTask *task = execution->context;
  LuaScheduler *s = task->scheduler;
  unsigned i;
  if (execution->allocation_cache != NULL) {
    /* A free slot can run the recipient without preempting useful work.
    ** Only shorten this owner's quantum when every managed slot is busy. */
    for (i = 0; i < s->config.slots; i++)
      if (__atomic_load_n(&s->slots[i].owner, __ATOMIC_RELAXED) == NULL)
        return;
    task->polls = 1;
    L->poll_remaining = 1;  /* defer until initialized values are published */
  }
}

static uint64_t monotonicns (void) {
  struct timespec now;
  luaX_checksync(clock_gettime(CLOCK_MONOTONIC, &now));
  return cast(uint64_t, now.tv_sec) * 1000000000 + cast(uint64_t, now.tv_nsec);
}

/* A synchronous minor has a driver even when all other requesters park.
** Let that driver claim short batches locally before waking idle carriers. */
void luaSC_leadminor (lua_State *L) {
  LuaExecution *execution = luaX_execution(L);
  LuaScheduler *s = execution != NULL ? execution->scheduler : NULL;
  LuaScheduledTask *task;
  if (s == NULL || s->global != G(L) || s->config.slots == 1) return;
  task = execution->context;
  task->minor_deadline = s->config.quantum_polls != 0
    ? UINT64_MAX : monotonicns() + DEFAULT_SLICE_NS;
  __atomic_store_n(&s->minor_driver, execution, __ATOMIC_RELEASE);
}

/* Limit reuse by time under contention, and return the permit once a Lua
** poll interval did no native work. A runtime C poll can precede a wait of
** its own, so it releases the cached permit immediately. */
static void pollnative (LuaScheduledTask *task, lua_State *L) {
  LuaScheduler *s = task->scheduler;
  if (!cachednative(task)) return;
  if (task->native_used && isLua(L->ci)) {
    task->native_used = 0;
    if (__atomic_load_n(&s->native, __ATOMIC_ACQUIRE) & NATIVE_WAITING) {
      uint64_t now = monotonicns();
      if (task->native_deadline == 0)
        task->native_deadline = now + DEFAULT_SLICE_NS;
      if (now < task->native_deadline) return;
    }
    else {
      task->native_deadline = 0;
      return;
    }
  }
  dropcachednative(task, 1);
}

/* The previous survivor count is stable until an incremental trace finishes.
** Count its current cohort so a growing job keeps its continuation turn. */
l_sinline size_t taskfootprint (lua_State *L, LuaScheduledTask *task) {
  if (L->task_owner != &task->root) return 0;
  return L->task_mark_scan != 0 ? task->root.heap.live_bytes
                                : task->root.heap.old_bytes;
}

/* The outgoing task can release the slot before it rejoins the queue.
** Sample one or two consecutive heaps only at a handoff decision.
** Only read the saved footprints while the queue owns them. */
static int retainedpeers (LuaExecutionSlot *slot, unsigned count) {
  LuaScheduledTask *peer;
  luaX_checksync(pthread_mutex_lock(&slot->mutex));
  for (peer = slot->tail; peer != NULL && count != 0; peer = peer->previous) {
    if (peer->slice_live < RETAINED_HEAP_BYTES) break;
    count--;
  }
  luaX_checksync(pthread_mutex_unlock(&slot->mutex));
  return count == 0;
}

/* The first serial turn is short so new peers can start. Let an active
** native burst use the normal serial slice. If another large heap is
** queued, allow up to the parallel deadline for a new heap that exceeds
** the reuse budget. Recheck on each poll. */
static int extendfirstslice (LuaScheduledTask *task, lua_State *L,
                             uint64_t overrun) {
  if (L->task_finalizable && cachednative(task) &&
      overrun < SERIAL_SLICE_NS - FIRST_SERIAL_SLICE_NS)
    return 1;
  task->slice_live = taskfootprint(L, task);
  return task->turn == TURN_NORMAL && task->slice_live >= RETAINED_HEAP_BYTES &&
         task->slice_live >= luaM_sparelimit(task->scheduler->global) &&
         !cachednative(task) &&
         overrun < DEFAULT_SLICE_NS - FIRST_SERIAL_SLICE_NS &&
         retainedpeers(task->slot, 1);
}

/* No slot or gate changes here. Return SC_RUNNING to keep this turn, or
** the queue position to request when handing off. Only a single-slot
** scheduler adjusts a turn based on retained private heaps. */
static int timedslice (LuaScheduledTask *task, lua_State *L, unsigned publishing) {
  LuaScheduler *s = task->scheduler;
  LuaExecution *execution = &task->fiber.execution;
  int serial = s->config.slots == 1;
  uint64_t now = monotonicns();
  if (task->slice_deadline == 0) {
    unsigned slice = DEFAULT_SLICE_NS;
    if (serial && task->dispatches == 1) slice = FIRST_SERIAL_SLICE_NS;
    else if (serial && task->turn != TURN_PEER) slice = SERIAL_SLICE_NS;
    task->slice_deadline = now + slice;
    task->slice_live = serial ? taskfootprint(L, task) : 0;
  }
  if (now < task->slice_deadline) {
    /* Check for two suspended heaps only when the first large cohort
    ** survives. A waiting peer can then run before this heap grows more. */
    size_t live;
    if (!serial || task->dispatches != 1 || task->turn != TURN_NORMAL ||
        task->slice_live >= RETAINED_HEAP_BYTES) return SC_RUNNING;
    live = taskfootprint(L, task);
    if (live < RETAINED_HEAP_BYTES) return SC_RUNNING;
    task->slice_live = live;
    if (task->external || publishing || execution->allocation_cache == NULL ||
        execution->native_depth != 0 || cachednative(task) ||
        luaM_sparelimit(s->global) <= RETAINED_HEAP_BYTES ||
        !retainedpeers(task->slot, 2)) return SC_RUNNING;
    return SC_READY;
  }
  if (!serial || task->external || task->turn == TURN_PEER || publishing ||
      execution->allocation_cache == NULL || execution->native_depth != 0 ||
      __atomic_load_n(&s->external_yields, __ATOMIC_ACQUIRE)) return SC_READY;

  uint64_t overrun = now - task->slice_deadline;
  if (task->dispatches == 1)
    return extendfirstslice(task, L, overrun) ? SC_RUNNING : SC_READY;

  size_t live = taskfootprint(L, task);
  if (live < RETAINED_HEAP_BYTES) return SC_READY;
  int changing = live != task->slice_live;
  if ((changing || task->turn == TURN_CONTINUATION) &&
      overrun < RETAINED_SERIAL_SLICE_NS - SERIAL_SLICE_NS) return SC_RUNNING;
  return changing ? SC_CONTINUE : SC_READY;
}

static void handoff (LuaScheduledTask *task, lua_State *L, int reason) {
  LuaScheduler *s = task->scheduler;
  LuaWorldScope depth;
  unsigned epoch = 0;
  task->slice_deadline = 0;
  publishsuccessor(task);
  if (task->external) {
    /* Detaching can release the slot. Register before either release path. */
    epoch = __atomic_load_n(&s->handoff_epoch, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&s->external_yields, 1, __ATOMIC_SEQ_CST);
  }
  depth = luaW_detach(L);
  if (task->fiber.execution.allocation_cache == NULL) reason = SC_READY;
  if (!keepsslot(reason))
    luaSC_releaseslot(task);  /* retire trusted helper capacity too */
  task->handoffs++;
  if (task->external) {
    lock(s);
    notify(s);
    wakework(s, 1);
    while (epoch == __atomic_load_n(&s->handoff_epoch, __ATOMIC_SEQ_CST) &&
           __atomic_load_n(&s->ready_slots, __ATOMIC_ACQUIRE) != 0 &&
           haswork(s, NULL)) changed(s);
    __atomic_fetch_sub(&s->external_yields, 1, __ATOMIC_RELEASE);
    unlock(s);
  }
  else pause(task, reason);
  luaW_attach(L, depth);
}

static void poll (LuaExecution *execution, lua_State *L) {
  LuaScheduledTask *task = execution->context;
  LuaScheduler *s = task->scheduler;
  int timed = task->polls == 0;  /* requests set polls to 1 in either mode */
  int serial = s->config.slots == 1;
  int reason = SC_READY;
  int move = 0;
  unsigned publishing, reentry;
  if (task->short_polls && --task->short_polls == 0) longturn(task);
  /* The first timer poll can fall between a send and the very next
  ** instruction. Allow one complete interval before advertising work. */
  if (execution->allocation_cache != NULL &&
      __atomic_load_n(&task->slot->successor, __ATOMIC_RELAXED) != NULL &&
      (!timed || task->slot->successor_polls++ != 0))
    publishsuccessor(task);
  if (!serial && L == task->root.thread)
    task->ready_live = task->root.heap.live_bytes;
  pollnative(task, L);
  if (!timed && --task->polls != 0) return;
  task->polls = s->config.quantum_polls;
  if (l_unlikely(task->write_move)) {
    task->write_move = 0;
    move = execution->native_depth == 0 && execution->pin_depth == 0 &&
           preferwriter(task, task->carrier);
  }
  if (l_unlikely(task->minor_deadline != 0)) {
    LuaExecution *driver = __atomic_load_n(&s->minor_driver, __ATOMIC_ACQUIRE);
    if (driver != execution) task->minor_deadline = 0;
    else if (!timed || monotonicns() >= task->minor_deadline) {
      task->minor_deadline = 0;
      if (__atomic_compare_exchange_n(&s->minor_driver, &driver, NULL, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        luaSC_notifygc(s->global);
    }
  }
  /* Read publication before the runnable predicate: observing its completion
  ** also publishes the recipient's queue entry to the following load. */
  publishing = __atomic_load_n(&s->pending_ready, __ATOMIC_ACQUIRE);
  reentry = __atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE);
  if (!move && __atomic_load_n(&s->ready_slots, __ATOMIC_ACQUIRE) == 0 &&
      reentry == 0 &&
      __atomic_load_n(&s->external_yields, __ATOMIC_ACQUIRE) == 0) {
    /* A notified waiter cannot enter the runnable queue until its outgoing
    ** context is saved. Keep the handoff prompt across that publication gap. */
    if (publishing != 0)
      task->polls = 1;
    return;
  }
  /* A native return needs prompt access to the sole managed slot. */
  if (!move && timed && (!serial || reentry == 0)) {
    reason = timedslice(task, L, publishing);
    if (reason == SC_RUNNING) return;
  }
  /* When native calls overlap on a single slot, repeated preemption can
  ** leave a full queue of live foreign resources. Let a local carrier
  ** finish interrupted work ahead of fresh starts, within the usual
  ** bypass limits. Pause still releases the slot and the native permit. */
  if (serial && timed && reason == SC_READY && !task->external &&
      task->turn != TURN_PEER && L->task_finalizable &&
      cachednative(task) && execution->pin_depth == 0 &&
      luaSC_nativeactive(s) > 1)
    reason = SC_NATIVE_BURST;
  handoff(task, L, reason);
}

/* Repeated conflicts on one hash cell or channel indicate contention. Move
** the next Lua quantum toward a shared carrier and let resource and
** native continuations retain their ordinary eligibility. */
void luaSC_writeconflict (lua_State *L, const void *cell) {
  LuaExecution *execution = luaX_execution(L);
  LuaScheduledTask *task;
  LuaScheduler *s;
  uintptr_t identity;
  if (execution == NULL || execution->poll != poll ||
      execution->native_depth != 0 || execution->pin_depth != 0) return;
  task = execution->context;
  s = task->scheduler;
  if (task->external || s->config.slots <= 1 || !isLua(L->ci)) return;
  identity = cast(uintptr_t, cell);
  if (identity != task->write_cell) {
    task->write_cell = identity;
    task->write_collisions = 0;
  }
  if (++task->write_collisions != 4) return;
  task->write_carrier = luaSC_carrier(s, (identity >> 6) % s->config.slots);
  task->write_deadline = monotonicns() + 4 * DEFAULT_SLICE_NS;
  if (task->carrier != task->write_carrier) {
    task->write_move = 1;
    task->polls = 1;
    L->poll_remaining = 1;
  }
}

static void resourcewait (LuaExecution *execution, pthread_mutex_t *mutex,
                          LuaWaiter *waiter) {
  LuaScheduledTask *task = execution->context;
  LuaScheduler *s = task->scheduler;
  /* Observers of a host or joined record may wait for its slot before the
  ** context is saved. Metadata and native waits have the same dependency. */
  int local = task->root.detached && !task->external &&
    mutex != &s->global->world.mutex && execution->allocation_cache != NULL &&
    execution->native_depth == 0 && !task->native_pending && task->stack_offer == 0 &&
    !__atomic_load_n(&task->native, __ATOMIC_RELAXED) &&
    __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE) == NULL;
  if (!local) lock(s);
  lua_assert(task->waiter == NULL &&
             __atomic_load_n(&task->published, __ATOMIC_RELAXED) == 0);
  task->waiter = waiter;
  task->notified = 0;
  task->parks++;
  /* Registration is visible before the predicate is released. A notifier may
  ** run before context publication; only the outgoing carrier can then queue
  ** the task, after saving its complete context. */
  if (!local) {
    int returned = releaseslot(task);
    luaX_checksync(pthread_mutex_unlock(mutex));
    if (returned) wakecapacity(s);
    if (task->external) {
      while (!task->notified) changed(s);
      task->waiter = NULL;
    }
    unlock(s);
  }
  else luaX_checksync(pthread_mutex_unlock(mutex));
  if (!task->external) {
    pause(task, SC_RESOURCE);
    /* A queued resume has already retired the scheduler's waiter record. */
    lua_assert(task->notified && task->waiter == NULL);
  }
}

/* The predicate lock gives a wait exactly one notifier. The second side
** to arrive owns the saved context. Neither side may follow the record
** after handing it off, even to inspect the task's home queue. */
l_sinline LuaScheduledTask *readywaiter (LuaScheduler *s, LuaWaiter *waiter) {
  LuaScheduledTask *task = waiter->execution->context;
  lua_assert(task->waiter == waiter && !task->notified);
  task->notified = 1;
  if (task->external) return NULL;
  if (__atomic_load_n(&task->published, __ATOMIC_ACQUIRE) != CONTEXT_SAVED) {
    __atomic_fetch_add(&s->pending_ready, 1, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&task->published, WAKE_PENDING,
                            __ATOMIC_ACQ_REL) == 0) return NULL;
    __atomic_fetch_sub(&s->pending_ready, 1, __ATOMIC_RELEASE);
  }
  __atomic_store_n(&task->published, 0, __ATOMIC_RELAXED);
  task->waiter = NULL;
  return task;
}

static void enqueueawake (LuaScheduler *s, LuaScheduledTask *task) {
  if (!task->native_pending &&
      __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE) == NULL)
    enqueuelocal(s, task);
  else {
    lock(s);
    enqueue(s, task);
    unlock(s);
  }
}

/* Both the carrier stack and a resumed peer can finish publication.
** Only the regular carrier path handles host or joined records. */
static void publishpark (LuaScheduler *s, LuaScheduledTask *task, int observed) {
  if (observed) lock(s);
  if (__atomic_exchange_n(&task->published, CONTEXT_SAVED,
                          __ATOMIC_ACQ_REL) == WAKE_PENDING) {
    /* queueordinary retires CONTEXT_SAVED under the destination lock. */
    task->early_wakes++;
    task->waiter = NULL;
    if (observed) enqueue(s, task);
    else enqueueawake(s, task);
  }
  if (observed) {
    notify(s);
    unlock(s);
  }
}

static void resourcewake (LuaExecution *execution, LuaWaiter *waiter) {
  LuaScheduler *s = execution->scheduler;
  LuaScheduledTask *ready;
  /* Host-owned records also publish changes to observers of s->changed. */
  if (cast(LuaScheduledTask *, execution->context)->root.detached) {
    ready = readywaiter(s, waiter);
    if (ready != NULL) enqueueawake(s, ready);
    return;
  }
  lock(s);
  ready = readywaiter(s, waiter);
  if (ready != NULL) enqueue(s, ready);
  notify(s);
  unlock(s);
}

/* The gate excludes competing admissions. Make the scheduler record
** visible before publishing the interruptible wait. The notifier can
** arrive before pause saves our context, just as in resourcewait. */
LuaTaskRoot *luaSC_offerchannel (lua_State *L, LuaExecution *e,
                                 LuaStopWait *wait) {
  LuaScheduledTask *task = e->context;
  if (e->wait != resourcewait || e->wake != resourcewake ||
      !task->root.detached || task->external || task->root.thread != L ||
      task->root.phase != LUA_TASK_RUNNING || L->close_active ||
      L->errorJmp == NULL || L->errorJmp != e->protected ||
      e->allocation_cache == NULL || e->pin_depth || task->native_pending ||
      task->stack_offer || __atomic_load_n(&task->native, __ATOMIC_RELAXED) ||
      __atomic_load_n(&task->affinity, __ATOMIC_ACQUIRE) ||
      __atomic_load_n(&G(L)->task_vm_closing, __ATOMIC_ACQUIRE) ||
      !luaX_canwithdraw(L)) return NULL;
  lua_assert(task->waiter == NULL && task->root.execution == e &&
             __atomic_load_n(&task->published, __ATOMIC_RELAXED) == 0);
  task->waiter = &wait->waiter;
  task->notified = 0;
  if (!luaQ_offertransfer(&task->root, wait)) {
    task->waiter = NULL;
    return NULL;
  }
  task->parks++;
  return &task->root;
}

void luaSC_parkoffer (LuaExecution *e) {
  LuaScheduledTask *task = e->context;
  pause(task, SC_RESOURCE);
  lua_assert(task->notified && task->waiter == NULL);
}

/* A host running Lua has no local run queue. Combine short, committed
** transfers until the next poll, call, stack handoff or withdrawal. The
** admitted task registry keeps every member rooted, even across a GC.
** Publish the entire list before deciding whether to recruit a carrier. */
void luaSC_flushwakes (lua_State *L) {
  LuaScheduledTask *first = L->wake_head;
  LuaScheduler *s = first->scheduler;
  LuaExecutionSlot *slot = &s->slots[first->home];
  unsigned prior;
  int pending, local = L->wake_tail->batched == LUA_SC_BATCH_LOCAL;
  /* A lone wake has no following peer to take the slot. Keep ordinary
  ** placement and carrier notification for these individual handoffs. */
  if (s->config.slots == 1 && L->wake_count == 1) {
    L->wake_head = L->wake_tail = NULL;
    L->wake_count = 0;
    first->batched = 0;
    enqueuelocal(s, first);
    return;
  }
  luaX_checksync(pthread_mutex_lock(&slot->mutex));
  /* A poll can split a short burst. Share the queued head's wake
  ** while both groups still fit in a local batch. Sample before
  ** appending under the queue lock so the drainer sees the new tail. */
  pending = slot->head != NULL && slot->head->batched &&
            (s->config.slots == 1 ||
             (local && slot->count + L->wake_count <= LOCAL_WAKE_BATCH));
  appendrun(&slot->head, &slot->tail, first, L->wake_tail);
  slot->count += L->wake_count;
  prior = addready(s, slot, L->wake_count);
  L->wake_head = L->wake_tail = NULL;
  L->wake_count = 0;
  luaX_checksync(pthread_mutex_unlock(&slot->mutex));
  if (__atomic_load_n(&s->searching, __ATOMIC_SEQ_CST) == 0) return;
  /* A regular carrier polling for another group must recheck the
  ** queues after dropping its claim. A sustained stream can recruit
  ** another worker immediately. */
  if (!prior && local && __atomic_load_n(&s->spinning, __ATOMIC_SEQ_CST)) return;
  /* An empty queue can still have a carrier running its last task.
  ** A drainer leaving the batch rechecks demand or returns its slot. */
  if (!luaSC_nativeactive(s)) {
    unsigned draining = 0;
    if (pending || (prior && s->config.slots == 1 &&
        __atomic_load_n(&slot->busy, __ATOMIC_SEQ_CST))) return;
    for (unsigned i = 0; i < s->config.slots; i++)
      draining += __atomic_load_n(&s->slots[i].busy, __ATOMIC_SEQ_CST) >=
                  SLOT_DRAINING;
    /* One active drainer can also cover a short burst split across
    ** queues. Preserve ordinary recruitment for larger backlogs. */
    if (local && draining && luaSC_runnable(s) <= LOCAL_WAKE_BATCH) return;
    /* Count a host publishing a burst as a running producer. Leave the
    ** last CPU to it until a host offers the workers a turn. */
    if (draining && draining + 1 == s->config.slots &&
        __atomic_load_n(&s->global->host_turn, __ATOMIC_ACQUIRE) == HOST_IDLE)
      return;
    if (draining >= 3 || draining + 1 == s->config.slots) {
      unsigned allowance = LUA_SC_WAKE_BATCH * (draining + 1);
      if (allowance > LOCAL_WAKE_BATCH) allowance = LOCAL_WAKE_BATCH;
      if (luaSC_runnable(s) <= allowance * draining) return;
    }
  }
  lock(s);
  /* Grow by one eligible carrier per publication. */
  wakework(s, 0);
  unlock(s);
}

/* Only a single selected channel waiter can borrow the caller's next
** dispatch. Early notifications still belong to the outgoing carrier.
** Keep host notifications, native reservations and routing on their
** normal paths. A second publication exposes work for other processors. */
void luaSC_wakechannel (lua_State *L, LuaWaiter *waiter) {
  LuaExecution *sender = luaX_execution(L);
  LuaExecution *receiver = waiter->execution;
  if (sender != NULL && sender->wait == resourcewait &&
      receiver->wake == resourcewake && sender->scheduler == receiver->scheduler &&
      sender->allocation_cache != NULL && sender->native_depth == 0 &&
      sender->pin_depth == 0 &&
      cast(LuaScheduledTask *, receiver->context)->root.detached) {
    LuaScheduledTask *owner = sender->context;
    LuaScheduler *s = owner->scheduler;
    LuaExecutionSlot *slot = owner->slot;
    LuaScheduledTask *peer = readywaiter(s, waiter);
    if (peer == NULL) return;
    if (!peer->native_pending &&
        __atomic_load_n(&peer->affinity, __ATOMIC_ACQUIRE) == NULL) {
      peer->home = cast_uint(slot - s->slots);
      if (owner->root.detached && !owner->native_pending &&
          __atomic_load_n(&owner->native, __ATOMIC_RELAXED) == 0 &&
          __atomic_load_n(&slot->successor, __ATOMIC_RELAXED) == NULL) {
        slot->successor_polls = 0;
        __atomic_store_n(&slot->successor, peer, __ATOMIC_RELAXED);
        return;
      }
    }
    enqueueawake(s, peer);
  }
  else if (sender == NULL && receiver->wake == resourcewake &&
           waiter->transfer != NULL && waiter->transfer->committed &&
           isLua(L->ci) && L->stack_peer == NULL &&
           cast(LuaScheduledTask *, receiver->context)->root.detached) {
    LuaScheduler *s = receiver->scheduler;
    LuaScheduledTask *peer = readywaiter(s, waiter);
    if (peer == NULL) return;
    if (!peer->short_polls || peer->native_pending || retainedwork(peer) ||
        __atomic_load_n(&peer->affinity, __ATOMIC_ACQUIRE)) {
      /* Publish short peers before a longer turn can take the only slot. */
      if (s->config.slots == 1 && L->wake_head != NULL) luaSC_flushwakes(L);
      enqueueawake(s, peer);
      return;
    }
    /* Count across VM polls, which publish partial groups. A host that
    ** keeps sending beyond a local group opens work to thieves sooner. */
    if (s->config.slots > 1 && L->wake_burst < LOCAL_WAKE_BATCH)
      L->wake_burst++;
    peer->batched = L->wake_burst == LOCAL_WAKE_BATCH
                  ? LUA_SC_BATCH_SHARED : LUA_SC_BATCH_LOCAL;
    if (L->wake_head != NULL) peer->home = L->wake_head->home;
    appendrun(&L->wake_head, &L->wake_tail, peer, peer);
    if (++L->wake_count >= (peer->batched == LUA_SC_BATCH_SHARED
                            ? LUA_SC_WAKE_BATCH : LOCAL_WAKE_BATCH))
      luaSC_flushwakes(L);
  }
  else luaQ_wakewaiter(waiter);
}

typedef struct LuaWakeRun {
  LuaExecutionSlot *slot;
  LuaScheduledTask *head, *tail;
  unsigned count, retained, native;
} LuaWakeRun;

static void publishwakes (LuaScheduler *s, LuaWakeRun *run, int broadcast) {
  LuaExecutionSlot *slot = run->slot;
  LuaScheduledTask *task;
  luaX_checksync(pthread_mutex_lock(&slot->mutex));
  if (broadcast) {
    appendrun(&slot->broadcast_head, &slot->broadcast_tail, run->head, run->tail);
  }
  else {
    appendrun(&slot->head, &slot->tail, run->head, run->tail);
    slot->count += run->count;
    slot->retained += run->retained;
  }
  if (run->native != 0)
    __atomic_fetch_add(&s->native_runnable, run->native, __ATOMIC_RELEASE);
  addready(s, slot, run->count);
  for (task = run->head; task != NULL &&
       (s->idle != NULL || s->standby != NULL); task = task->next)
    wakequeued(s, task);
  luaX_checksync(pthread_mutex_unlock(&slot->mutex));
  run->head = run->tail = NULL;
  run->count = run->retained = run->native = 0;
}

static int largebroadcast (LuaScheduler *s, LuaWaiter *waiter) {
  unsigned count;
  for (count = 0; count < LARGE_BROADCAST; count++, waiter = waiter->next)
    if (waiter == NULL || waiter->execution == NULL ||
        waiter->execution->scheduler != s) return 0;
  return 1;
}

LuaWaiter *luaSC_wakewaiters (LuaWaiter *waiter, int closed) {
  enum { WAKE_RUNS = 8 };
  LuaWakeRun runs[WAKE_RUNS] = {0};
  LuaScheduler *s = waiter->execution->scheduler;
  unsigned i;
  int broadcast;
  lock(s);
  broadcast = closed && largebroadcast(s, waiter);
  do {
    LuaWaiter *next = waiter->next;
    LuaScheduledTask *ready;
    lua_assert(waiter->execution->wake == resourcewake);
    waiter->link = NULL;
    ready = readywaiter(s, waiter);
    if (ready != NULL && broadcast &&
        (ready->native_pending ||
         __atomic_load_n(&ready->affinity, __ATOMIC_ACQUIRE) != NULL))
      enqueue(s, ready);
    else if (ready != NULL) {
      LuaExecutionSlot *slot = &s->slots[ready->home];
      LuaWakeRun *run = &runs[ready->home % WAKE_RUNS];
      lua_assert(ready->slot == NULL && ready->fiber.execution.allocation_cache == NULL);
      /* Flush collisions so stack usage stays bounded at any worker count. */
      if (run->count != 0 && run->slot != slot) publishwakes(s, run, broadcast);
      run->slot = slot;
      appendrun(&run->head, &run->tail, ready, ready);
      run->count++;
      run->retained += retainedwork(ready);
      run->native += ready->native_pending != 0;
    }
    waiter = next;
  } while (waiter != NULL && waiter->execution != NULL &&
           waiter->execution->scheduler == s);
  for (i = 0; i < WAKE_RUNS; i++)
    if (runs[i].count != 0) publishwakes(s, &runs[i], broadcast);
  notify(s);
  unlock(s);
  return waiter;
}

static void warnspawn (lua_State *L, void *unused) {
  UNUSED(unused);
  luaE_warnerror(L, "coroutine.spawn");
}

typedef struct LuaJoin {
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  LuaWaiter *waiters;
  LuaWorker *workers;
  LuaScheduledTask *failed;
  unsigned finished;
  void *data;
} LuaJoin;

/* Failure and retirement are separate notifications. Cleanup may need a
** native permit held by a sibling that only the waiting caller can stop. */
static void failworker (LuaScheduledTask *task) {
  LuaJoin *join = cast(LuaWorker *, task)->join;
  luaX_checksync(pthread_mutex_lock(&join->mutex));
  if (join->failed == NULL) {
    join->failed = task;
    luaQ_wake(&join->changed, &join->waiters);
  }
  luaX_checksync(pthread_mutex_unlock(&join->mutex));
}

static void taskentry (void *argument) {
  LuaScheduledTask *task = argument;
  int status, results, nargs = task->nargs;
  do {
    status = luaTK_resume(&task->root, nargs, &results);
    nargs = 0;
    if (status == LUA_YIELD) {
      /* Scheduler tasks treat a Lua yield as a voluntary scheduling boundary.
      ** Yielded values are discarded; final outcomes remain rooted. */
      if (results != 0) lua_pop(task->root.thread, results);
      pause(task, SC_READY);
    }
  } while (status == LUA_YIELD);
  /* Check the completion marker even if self-close already notified us. */
  if (task->root.joined && (status != LUA_OK || results != 1)) failworker(task);
  else if (status != LUA_OK && task->root.cli_group) {
    LuaScheduler *s = task->scheduler;
    LuaScheduledTask *expected = NULL;
    int first;
    lock(s);
    first = __atomic_compare_exchange_n(&s->cli_failure, &expected, task, 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
    unlock(s);
    if (first && s->completed != NULL)
      s->completed(s->completion_context);
  }
  if ((!task->root.detached || status != LUA_OK) &&
      luaTK_finish(&task->root, &status, &results) != LUA_OK) abort();
  if (task->root.detached && status != LUA_OK &&
      !__atomic_load_n(&task->root.stop_delivered, __ATOMIC_ACQUIRE)) {
    lua_State *L = task->root.thread;
    ptrdiff_t top;
    lua_lock(L);
    top = savestack(L, L->top.p);
    luaD_rawrunprotected(L, warnspawn, NULL);
    L->top.p = restorestack(L, top);
    lua_unlock(L);
  }
  /* Completion frees capacity immediately, including when the notified
  ** contender is still saving its context. */
  dropcachednative(task, 0);
  if (task->policy != NULL) __atomic_store_n(&task->policy->active, 0, __ATOMIC_RELEASE);
  lua_assert(task->fiber.execution.pin_depth == 0 &&
             !__atomic_load_n(&task->native, __ATOMIC_RELAXED) &&
             task->fiber.execution.trusted == NULL && task->affinity == NULL);
  pause(task, SC_DONE);
  abort();
}

l_sinline void assignslot (LuaCarrier *carrier, LuaScheduledTask *task,
                             LuaExecutionSlot *slot, unsigned index) {
  LuaScheduler *s = carrier->scheduler;
  unsigned cursor = index + 1 == s->config.slots ? 0 : index + 1;
  __atomic_store_n(&slot->owner, workerowner(task), __ATOMIC_SEQ_CST);
  bindslot(task, slot);
  task->slice_deadline = 0;
  task->ready_deadline = 0;
  task->home = index;
  if (carrier->cursor != cursor) carrier->cursor = cursor;
}

static void binddispatched (LuaCarrier *carrier, LuaScheduledTask *task,
                             LuaExecutionSlot *slot, unsigned index) {
  LuaScheduler *s = carrier->scheduler;
  if (task->native_pending)
    __atomic_fetch_sub(&s->native_runnable, 1, __ATOMIC_RELEASE);
  if (__atomic_fetch_sub(&s->slots[task->home].runnable, 1, __ATOMIC_SEQ_CST) == 1)
    __atomic_fetch_sub(&s->ready_slots, 1, __ATOMIC_SEQ_CST);
  assignslot(carrier, task, slot, index);
}

/* The locked scan is the last chance before sleeping. A provider can
** stay outside Lua indefinitely, even with no worker native permits.
** Take its offer immediately. Worker offers keep their grace period. */
static int claimdispatchslot (LuaScheduler *s, LuaExecutionSlot *slot,
                              void *next, int locked) {
  void *owner = NULL;
  if (__atomic_compare_exchange_n(&slot->owner, &owner, next, 0,
                                  __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 1;
  return locked && (cast(uintptr_t, owner) & SLOT_TAGS) == PROVIDER_SLOT_TAG &&
         recallslot(s, slot, owner, next);
}

static LuaScheduledTask *dispatch (LuaCarrier *carrier, int locked) {
  LuaScheduler *s = carrier->scheduler;
  unsigned i;
  if (__atomic_load_n(&s->ready_slots, __ATOMIC_SEQ_CST) == 0) return NULL;
  if (__atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) != 0) return NULL;
  /* An ineligible carrier sleeps without repeatedly reserving/releasing a
  ** slot and waking its peers solely because pinned work exists elsewhere. */
  if (!haswork(s, carrier)) return NULL;
  for (i = 0; i < s->config.slots; i++) {
    unsigned index = (carrier->cursor + i) % s->config.slots;
    LuaExecutionSlot *slot = &s->slots[index];
    LuaScheduledTask *task;
    /* The carrier address is a temporary reservation until bindslot. */
    if (!claimdispatchslot(s, slot, carrier, locked)) continue;
    task = localwork(s, index, carrier);
    if (task == NULL) {
      __atomic_store_n(&slot->owner, NULL, __ATOMIC_SEQ_CST);
      if (!locked) lock(s);
      wakecapacity(s);
      if (!locked) unlock(s);
      continue;
    }
    __atomic_store_n(&slot->busy, SLOT_BUSY, __ATOMIC_SEQ_CST);
    binddispatched(carrier, task, slot, index);
    return task;
  }
  return NULL;
}

/* Only an otherwise idle carrier borrows managed capacity. These payload
** batches cannot allocate, park, invoke foreign code or run finalizers. The
** normal driver retains phase completion and destruction, including its
** native callback and full-collection completion contracts. */
static LuaExecutionSlot *dispatchcollector (LuaCarrier *carrier) {
  LuaScheduler *s = carrier->scheduler;
  unsigned i;
  if (!serving(carrier) || !collectorready(s)) return NULL;
  for (i = 0; i < s->config.slots; i++) {
    LuaExecutionSlot *slot = &s->slots[(carrier->cursor + i) % s->config.slots];
    if (claimdispatchslot(s, slot, &slot->collector_execution, 1)) {
      s->gc_active++;
      return slot;
    }
  }
  return NULL;
}

static int needslots (LuaScheduler *s) {
  return !s->stopping &&
    (s->config.slots != 1 ||
     luaSC_nativeactive(s) != 0) &&
    __atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) == 0 &&
    ((__atomic_load_n(&s->ready_slots, __ATOMIC_ACQUIRE) != 0 &&
      (!luaW_stopped(&s->global->world) || haswork(s, NULL))) || collectorready(s));
}

static void pollcapacity (LuaScheduler *s) {
  unsigned i, available = 0, released = 0;
  for (i = 0; i < s->config.slots; i++) {
    LuaExecutionSlot *slot = &s->slots[i];
    void *owner = __atomic_load_n(&slot->owner, __ATOMIC_ACQUIRE);
    unsigned offers = __atomic_load_n(&slot->offers, __ATOMIC_ACQUIRE);
    if (owner == NULL) available = 1;
    /* A recently refreshed offer indicates progress through native calls.
    ** Keep it with its owner until a watcher interval passes without one. */
    else if (offers == slot->sampled_offers && recallslot(s, slot, owner, NULL))
      released++;
    if (offers != slot->sampled_offers) slot->sampled_offers = offers;
  }
  /* A carrier preference can expire while a free slot is already idle. */
  if (available || released != 0) wakework(s, released > 1);
}

/* Wake a sleeper to arm the timer without taking it off the idle list. */
static void watchspawnreserves (LuaScheduler *s) {
  LuaCarrier *carrier = s->spawn_watcher;
  if (carrier == NULL) carrier = s->idle != NULL ? s->idle : s->standby;
  if (carrier != NULL)
    luaX_checksync(pthread_cond_signal(&carrier->changed));
}

static int hasspawnreserves (LuaScheduler *s) {
  if (LUA_SPAWN_SPARE_LIMIT == 0) return 0;
  if (s->idle_stack_count != 0 ||
      __atomic_load_n(&s->spare_count, __ATOMIC_RELAXED) != 0) return 1;
  for (unsigned i = 0; i < s->config.slots; i++)
    if (__atomic_load_n(&s->slots[i].idle_spawn_count, __ATOMIC_RELAXED) != 0)
      return 1;
  return s->batch_stacks &&
    __atomic_load_n(&s->stack_reserve.remaining, __ATOMIC_RELAXED) != 0;
}

static int spawnquiescent (LuaScheduler *s) {
  return !s->stopping && s->sleeping == luaSC_workercount(s) &&
    __atomic_load_n(&s->ready_slots, __ATOMIC_SEQ_CST) == 0 &&
    __atomic_load_n(&s->reentry_waiting, __ATOMIC_SEQ_CST) == 0;
}

/* The last sleeper starts the interval. A wake clears it before dispatch,
** so even a short task handled by another carrier restarts the full window.
** Publish the callback observer before looking for the final provider. */
static void armspawnreserves (LuaScheduler *s) {
  if (s->spawn_deadline.tv_sec != 0 || !spawnquiescent(s)) return;
  if (!hasspawnreserves(s)) {
    if (__atomic_load_n(&s->spawn_observed, __ATOMIC_RELAXED))
      __atomic_store_n(&s->spawn_observed, 0, __ATOMIC_RELAXED);
    return;
  }
  __atomic_store_n(&s->spawn_observed, 1, __ATOMIC_SEQ_CST);
  if (luaSC_callbacks(s) != 0) return;
  s->spawn_deadline = deadlineafter(0);
  s->spawn_deadline.tv_sec += SPAWN_IDLE_SECONDS;
}

/* Host collection can return storage after every carrier has gone to sleep. */
static void restartspawnreserves (LuaScheduler *s) {
  s->spawn_deadline.tv_sec = 0;
  armspawnreserves(s);
  if (s->spawn_deadline.tv_sec != 0) watchspawnreserves(s);
}

static int waitspawnreserves (LuaCarrier *carrier) {
  LuaScheduler *s = carrier->scheduler;
  armspawnreserves(s);
  if (s->spawn_watcher != NULL || s->spawn_deadline.tv_sec == 0) return 0;
  s->spawn_watcher = carrier;
  do {
    struct timespec until = s->spawn_deadline;
    int status = luaQ_timedwait(&carrier->changed, &s->mutex, &until);
    if (status == ETIMEDOUT) {
      if (until.tv_sec != s->spawn_deadline.tv_sec ||
          until.tv_nsec != s->spawn_deadline.tv_nsec) continue;
      s->spawn_deadline.tv_sec = 0;
      if (carrier->idle_link != NULL && spawnquiescent(s) &&
          luaSC_callbacks(s) == 0)
        reapspawnreserves(carrier);
      break;
    }
    luaX_checksync(status);
  } while (s->spawn_deadline.tv_sec != 0 && carrier->idle_link != NULL &&
           !needslots(s));
  s->spawn_watcher = NULL;
  return 1;
}

/* One idle carrier checks recallable reservations while there is work
** to dispatch. Cached native permits keep their grace period, while a
** single-slot run without native permits can wait for a notification.
** Keep the blocking path out of the dispatch loop. */
static __attribute__((noinline)) void waitforwork (LuaCarrier *carrier) {
  int burst = 0;
  LuaScheduler *s = carrier->scheduler;
  LuaCarrier **head = carrier->standby ? &s->standby : &s->idle;
  lua_assert(carrier->idle_link == NULL && carrier->idle_next == NULL);
  carrier->idle_next = *head;
  if (*head != NULL) (*head)->idle_link = &carrier->idle_next;
  carrier->idle_link = head;
  *head = carrier;
  s->sleeping++;
  do {
    if ((s->slot_watcher == NULL || s->slot_watcher == carrier) &&
        serving(carrier) && needslots(s)) {
      int serial = s->config.slots == 1;
      unsigned start;
      struct timespec until;
      int status;
      /* Ignore offers made before this watch began. In parallel runs
      ** reuse the samples from pollcapacity between checks to avoid
      ** scanning all slots twice per interval. */
      if (serial || s->slot_watcher == NULL) {
        unsigned i;
        for (i = 0; i < s->config.slots; i++) {
          LuaExecutionSlot *slot = &s->slots[i];
          slot->sampled_offers =
            __atomic_load_n(&slot->offers, __ATOMIC_ACQUIRE);
        }
      }
      start = s->slots[0].sampled_offers;
      until = deadlineafter(burst ? DEFAULT_SLICE_NS : NATIVE_SLOT_CHECK_NS);
      s->slot_watcher = carrier;
      burst = 0;
      status = luaQ_timedwait(&carrier->changed, &s->mutex, &until);
      if (status == ETIMEDOUT) {
        if (carrier->idle_link != NULL && needslots(s)) {
          pollcapacity(s);
          burst = serial && s->config.native_limit == 1 &&
                  s->config.quantum_polls == 0 &&
                  s->slots[0].sampled_offers - start > 1;
        }
      }
      else luaX_checksync(status);
    }
    else {
      if (s->slot_watcher == carrier) s->slot_watcher = NULL;
      burst = 0;
      if (!waitspawnreserves(carrier))
        luaX_checksync(pthread_cond_wait(&carrier->changed, &s->mutex));
    }
  } while (carrier->idle_link != NULL);
  if (s->slot_watcher == carrier) {
    s->slot_watcher = NULL;
    if (needslots(s)) wakesearch(s);
  }
}

/* Only the tail can leave. Stable records still identify earlier dispatches,
** and none of the base carriers used by write-affinity hints can retire. */
static void kickretirement (LuaScheduler *s) {
  unsigned started = luaSC_workercount(s);
  if (!s->stopping && !s->creating && s->retiring == NULL &&
      started > luaSC_carrierlimit(s)) {
    LuaCarrier *tail = luaSC_carrier(s, started - 1);
    if (tail->idle_link != NULL &&
        __atomic_load_n(&tail->reserved, __ATOMIC_ACQUIRE) == NULL &&
        luaSC_nativeactive(s) < started - s->config.slots)
      wakecarrier(tail->idle_link);
  }
}

static int leavecarrier (LuaScheduler *s, LuaCarrier *carrier) {
  unsigned started = luaSC_workercount(s);
  if (s->creating || s->retiring != NULL || started <= luaSC_carrierlimit(s) ||
      carrier->index != started - 1 ||
      __atomic_load_n(&carrier->reserved, __ATOMIC_ACQUIRE) != NULL ||
      luaSC_nativeactive(s) >= started - s->config.slots) return 0;
  s->retiring = carrier;
  __atomic_store_n(&s->created, started - 1, __ATOMIC_RELEASE);
  if (s->standby != NULL) wakecarrier(&s->standby);
  else if (s->idle != NULL) wakecarrier(&s->idle);
  return 1;
}

#define SPAWN_FINISHED (UINT64_C(1) << 32)

static void publishcomplete (LuaScheduler *s, LuaScheduledTask *task) {
  if (task->root.joined) {
    LuaJoin *join = cast(LuaWorker *, task)->join;
    luaX_checksync(pthread_mutex_lock(&join->mutex));
    __atomic_store_n(&task->complete, 1, __ATOMIC_SEQ_CST);
    join->finished++;
    luaQ_wake(&join->changed, &join->waiters);
    luaX_checksync(pthread_mutex_unlock(&join->mutex));
    return;
  }
  /* Final publication transfers the task record to its collector. Only the
  ** scheduler remains live on this carrier after the store. */
  if (task->root.detached)
    __atomic_fetch_add(&s->slots[task->root.shard].detached, SPAWN_FINISHED, __ATOMIC_SEQ_CST);
  __atomic_store_n(&task->complete, 1, __ATOMIC_SEQ_CST);
  if (s->completed != NULL) s->completed(s->completion_context);
  /* A waiter registers before its final predicate check. It either sees
  ** the completed context or makes this publisher take the wake mutex. */
  if (__atomic_load_n(&s->completion_waiters, __ATOMIC_SEQ_CST) != 0 ||
      __atomic_load_n(&s->external_yields, __ATOMIC_SEQ_CST) != 0) {
    lock(s);
    notify(s);
    unlock(s);
  }
}

/* Closing and the last retirement publish before checking each other.
** No waiter can start sleeping between the final check and notification. */
static void endspawn (LuaScheduler *s, unsigned shard, uint64_t decrement) {
  uint64_t previous = __atomic_fetch_sub(&s->slots[shard].detached, decrement,
                                           __ATOMIC_SEQ_CST);
  if (previous == decrement && __atomic_load_n(&s->closed, __ATOMIC_SEQ_CST)) {
    lock(s);
    notify(s);
    unlock(s);
  }
}

/* An idle record owns a participant root only if its last invocation
** left a private, reusable stack. Drop it before overwriting the record. */
static void unpinspawn (LuaScheduledTask *task) {
  lua_State *thread = task->root.thread;
  if (thread != NULL) {
    task->root.thread = NULL;
    __atomic_fetch_sub(&thread->operation_roots, 1, __ATOMIC_RELEASE);
  }
}

/* Amortize the slot return and VM admission needed to free surplus
** records. Detach the batch before relinquishing exclusive slot ownership. */
static LuaScheduledTask *trimspawns (LuaExecutionSlot *slot) {
  LuaScheduledTask *batch = slot->idle_spawns, *last = batch;
  unsigned count = slot->idle_spawn_count;
  if (count > SPAWN_BATCH) count = SPAWN_BATCH;
  lua_assert(count != 0);
  for (unsigned i = 1; i < count; i++) last = last->next;
  slot->idle_spawns = last->next;
  last->next = NULL;
  __atomic_store_n(&slot->idle_spawn_count, slot->idle_spawn_count - count,
                   __ATOMIC_RELAXED);
  return batch;
}

/* Cross-processor bursts can drain one local cache while overflowing
** another. Transfer the private root pin with the guarded mapping and
** retired record. Serialize mapping misses outside the scheduler locks. */
static LuaScheduledTask *poolspawns (LuaScheduler *s, LuaScheduledTask *batch) {
  unsigned limit = s->shared_spawn_limit;
  luaX_checksync(pthread_mutex_lock(&s->stack_mutex));
  while (batch != NULL &&
         __atomic_load_n(&s->spare_count, __ATOMIC_RELAXED) < limit) {
    LuaScheduledTask *next = batch->next;
    batch->next = s->spare;
    s->spare = batch;
    __atomic_fetch_add(&s->spare_count, 1, __ATOMIC_RELAXED);
    batch = next;
  }
  luaX_checksync(pthread_mutex_unlock(&s->stack_mutex));
  return batch;
}

/* Retired stacks have already surrendered their sanitizer registrations.
** Join adjacent mappings in either order, never crossing a live stack or
** an unissued part of a reserve. No scheduler lock or allocation needed. */
static void releasespawns (LuaScheduledTask *batch) {
  LuaFiberStack run;
  if (batch == NULL) return;
  run = batch->fiber.stack;
  unpinspawn(batch);
  while ((batch = batch->next) != NULL) {
    LuaFiberStack stack = batch->fiber.stack;
    uintptr_t start = cast(uintptr_t, run.mapping);
    uintptr_t next = cast(uintptr_t, stack.mapping);
    unpinspawn(batch);
    if (next < start && start - next == stack.mapping_size)
      run.mapping = stack.mapping;
    else if (next < start || next - start != run.mapping_size) {
      luaCT_unmap(run);
      run = stack;
      continue;
    }
    run.mapping_size += stack.mapping_size;
  }
  luaCT_unmap(run);
}

static void freespawnrecords (lua_State *L, LuaScheduledTask *batch) {
  while (batch != NULL) {
    LuaScheduledTask *next = batch->next;
    luaM_freescheduler(L, batch, sizeof(*batch));
    batch = next;
  }
}

/* Detach from each owner before releasing backing. A slot in use keeps
** its records for the next idle check. Never acquire a Lua stack gate
** or enter the host allocator while holding a scheduler lock. */
static void reapspawnreserves (LuaCarrier *carrier) {
  LuaScheduler *s = carrier->scheduler;
  LuaScheduledTask *batch = NULL, **tail = &batch;
  LuaFiberStack idle[LUA_SCHEDULER_IDLE_STACKS];
  unsigned count = s->idle_stack_count;
  LuaStackReserve reserve;
  int released = 0;
  memcpy(idle, s->idle_stacks, count * sizeof(*idle));
  s->idle_stack_count = 0;
  for (unsigned i = 0; i < s->config.slots; i++) {
    LuaExecutionSlot *slot = &s->slots[i];
    if (__atomic_load_n(&slot->idle_spawn_count, __ATOMIC_RELAXED) != 0 &&
        changeslot(slot, NULL, carrier)) {
      *tail = slot->idle_spawns;
      slot->idle_spawns = NULL;
      __atomic_store_n(&slot->idle_spawn_count, 0, __ATOMIC_RELAXED);
      __atomic_store_n(&slot->owner, NULL, __ATOMIC_SEQ_CST);
      released = 1;
      while (*tail != NULL) tail = &(*tail)->next;
    }
  }
  luaX_checksync(pthread_mutex_lock(&s->stack_mutex));
  *tail = s->spare;
  s->spare = NULL;
  __atomic_store_n(&s->spare_count, 0, __ATOMIC_RELAXED);
  reserve = s->stack_reserve;
  s->stack_reserve.next = NULL;
  __atomic_store_n(&s->stack_reserve.remaining, 0, __ATOMIC_RELAXED);
  luaX_checksync(pthread_mutex_unlock(&s->stack_mutex));
  if (count == 0 && batch == NULL && reserve.remaining == 0) {
    if (released) wakecapacity(s);
    return;
  }
  wakecarrier(carrier->idle_link);
  if (released) wakecapacity(s);
  unlock(s);
  luaCT_freereserve(&reserve);
  while (count != 0) luaCT_unmap(idle[--count]);
  if (batch != NULL) {
    lua_State *L = mainthread(s->global);
    releasespawns(batch);
    lua_lock(L);
    freespawnrecords(L, batch);
    lua_unlock(L);
  }
  lock(s);
}

static void retirespawned (LuaScheduler *s, LuaScheduledTask *task,
                           LuaExecutionSlot *local, LuaScheduledTask *batch) {
  unsigned shard = task->root.shard;
  lua_State *thread = task->root.thread;
  int status, results;
  if (local != NULL) {
    /* No Lua stack or policy access after dropping the task root. */
    if (collecttask(NULL, task, &status, &results, local) != LUA_OK) abort();
    return;
  }
  /* Hand the registered root over to retirement before collecting the task.
  ** Carriers must not wait on the host's stack: the host may need them to
  ** resume other tasks that are entering the world after a GC stop. */
  __atomic_fetch_add(&thread->operation_roots, 1, __ATOMIC_RELEASE);
  if (luaSC_collect(NULL, task, &status, &results) != LUA_OK) abort();
  if (batch != NULL) batch = poolspawns(s, batch);
  releasespawns(batch);
  lua_lock(thread);
  freespawnrecords(thread, batch);
  luaCP_release(thread, task->policy);
  luaM_freescheduler(thread, task, sizeof(*task));
  lua_unlock(thread);
  __atomic_fetch_sub(&thread->operation_roots, 1, __ATOMIC_RELEASE);
  endspawn(s, shard, 1);
}

l_sinline void startdispatch (LuaCarrier *carrier, LuaScheduledTask *task) {
  if (task->carrier != NULL && task->carrier != carrier) task->migrations++;
  task->carrier = carrier;
  task->dispatches++;
  /* A first poll can fall immediately after resumption. Only a second
  ** poll proves the task used a full interval without parking. */
  task->short_polls = 2;
  if (task->batched) {
    unsigned state = task->batched == LUA_SC_BATCH_SHARED
                   ? SLOT_STREAM : SLOT_DRAINING;
    task->batched = 0;
    if (__atomic_load_n(&task->slot->busy, __ATOMIC_RELAXED) != state)
      __atomic_store_n(&task->slot->busy, state, __ATOMIC_SEQ_CST);
  }
  else if (__atomic_load_n(&task->slot->busy, __ATOMIC_RELAXED) >= SLOT_DRAINING) {
    __atomic_store_n(&task->slot->busy, SLOT_BUSY, __ATOMIC_SEQ_CST);
    slotreturned(task->scheduler);
  }
  if (l_unlikely(task->write_collisions != 0)) task->write_collisions = 0;
  carrier->active = task;
}

/* Bound competing handoffs before returning to ordinary selection,
** including its FIFO, broadcast and peer-processor fairness checks. */
l_sinline int candelegate (LuaScheduler *s, LuaExecutionSlot *slot) {
  return __atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) == 0 &&
         (__atomic_load_n(&s->ready_slots, __ATOMIC_ACQUIRE) == 0 ||
          slot->successor_turns++ < SUCCESSOR_BURST);
}

/* Select under the same queue lock as a thief. Pass the slot only
** when ordinary selection would take the same FIFO continuation.
** Leave competing routes, broadcasts and native returns to the carrier. */
static LuaScheduledTask *takebatchhead (LuaCarrier *carrier,
                                        LuaScheduledTask *task) {
  LuaScheduler *s = task->scheduler;
  LuaExecutionSlot *slot = task->slot;
  LuaScheduledTask *peer;
  if (!task->root.detached || slot->local_dispatches + 1 >= LOCAL_DISPATCH_BURST ||
      __atomic_load_n(&slot->busy, __ATOMIC_RELAXED) < SLOT_DRAINING ||
      __atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE)) return NULL;
  luaX_checksync(pthread_mutex_lock(&slot->mutex));
  peer = slot->head;
  if (peer == NULL || !peer->batched || slot->broadcast_head != NULL ||
      slot->continuation != NULL) {
    luaX_checksync(pthread_mutex_unlock(&slot->mutex));
    return NULL;
  }
  /* A batched head is an unpinned resource continuation, eligible
  ** even during a world stop. No selection or routing scan is needed. */
  lua_assert(runnableon(peer, carrier, 1) && !retainedwork(peer));
  slot->recent_turns = 0;
  peer->turn = TURN_NORMAL;
  /* The queue lock pins the following continuation. Bring its stack
  ** gate and saved context into cache while this one runs. */
  if (peer->next != NULL && peer->next->batched) {
    LuaScheduledTask *next = peer->next;
    __builtin_prefetch(&next->root.thread->stack_gate, 1, 3);
    __builtin_prefetch(next->root.thread, 1, 3);
    __builtin_prefetch(&next->fiber.context, 0, 3);
    __builtin_prefetch(&next->fiber.execution, 1, 3);
  }
  dequeueordinary(slot, peer);
  luaX_checksync(pthread_mutex_unlock(&slot->mutex));
  if (s->config.slots > 1) localdispatch(slot);
  slot->successor_turns = 0;
  bindslot(task, NULL);
  binddispatched(carrier, peer, slot,
                 s->config.slots == 1 ? 0 : cast_uint(slot - s->slots));
  return peer;
}

/* Both tasks are detached, unpinned resource continuations. Transfer
** the slot without visiting the carrier stack. The receiver publishes
** the saved context before doing any work, including another transfer. */
static int transfer (LuaScheduledTask *task, LuaCarrier *carrier) {
  LuaScheduler *s = task->scheduler;
  LuaExecutionSlot *slot = task->slot;
  LuaScheduledTask *peer;
  if (slot == NULL || carrier->standby ||
      __atomic_load_n(&s->external_yields, __ATOMIC_SEQ_CST) != 0) return 0;
  if (__atomic_load_n(&slot->successor, __ATOMIC_RELAXED) != NULL) {
    if (!candelegate(s, slot)) return 0;
    peer = takesuccessor(slot);
    bindslot(task, NULL);
    peer->turn = TURN_NORMAL;
    assignslot(carrier, peer, slot, peer->home);
  }
  else if ((peer = takebatchhead(carrier, task)) == NULL)
    return 0;
  lua_assert(task->root.detached && peer->root.detached &&
             peer->reason == SC_RESOURCE && carrier->outgoing == NULL &&
             task->stack_offer == 0 && !peer->native_pending &&
             peer->fiber.execution.allocation_cache == &slot->allocation);
  startdispatch(carrier, peer);
  carrier->outgoing = task;
  luaCT_transfer(&task->fiber, &peer->fiber);
  return 1;
}

static LuaScheduledTask *takefinishedslot (LuaCarrier *carrier,
                                           LuaScheduledTask *finished, int reuse) {
  LuaScheduler *s = carrier->scheduler;
  LuaExecutionSlot *slot = finished->slot;
  if (slot != NULL) {
    LuaScheduledTask *next = NULL;
    unsigned index = cast_uint(slot - s->slots);
    lua_assert(finished->stack_offer == 0 &&
               finished->fiber.execution.allocation_cache == &slot->allocation);
    bindslot(finished, NULL);
    next = takesuccessor(slot);
    if (next != NULL) {
      if (reuse && serving(carrier) && candelegate(s, slot)) {
        next->turn = TURN_NORMAL;
        assignslot(carrier, next, slot, index);
        return next;
      }
      enqueuelocal(s, next);
    }
    slot->successor_turns = 0;
    if (reuse && __atomic_load_n(&s->ready_slots, __ATOMIC_ACQUIRE) != 0 &&
        __atomic_load_n(&s->reentry_waiting, __ATOMIC_ACQUIRE) == 0) {
      next = localwork(s, index, carrier);
      if (next != NULL) {
        binddispatched(carrier, next, slot, index);
        return next;
      }
    }
    if (reuse && finished->reason == SC_DONE && finished->root.detached) {
      /* Keep the cache exclusively on this carrier even when there is no
      ** successor. Remove the task identity before collecting its root. */
      __atomic_store_n(&slot->owner, carrier, __ATOMIC_SEQ_CST);
    }
    else {
      releaseownedslot(slot, finished);
      slotreturned(s);
    }
  }
  return NULL;
}

/* Keep one recently active carrier near its last queue between short
** bursts. It holds no slot or lock. Publication precedes the spinner
** check in flushwakes, and dispatch rechecks demand after we clear it. */
static void pollbatch (LuaScheduler *s) {
  unsigned idle = 0;
  if (!__atomic_compare_exchange_n(&s->spinning, &idle, 1, 0,
                                   __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
  for (unsigned i = 0; i < CARRIER_SPINS; ++i) {
    if (__atomic_load_n(&s->ready_slots, __ATOMIC_ACQUIRE)) break;
    lua_spinpause();
  }
  __atomic_store_n(&s->spinning, 0, __ATOMIC_SEQ_CST);
}

static void *carrierentry (void *argument) {
  LuaCarrier *carrier = argument;
  LuaScheduler *s = carrier->scheduler;
  LuaScheduledTask *next = NULL;
  lock(s);
  while (carrier->index >= luaSC_workercount(s)) changed(s);
  unlock(s);
  for (;;) {
    LuaScheduledTask *task = next;
    LuaExecutionSlot *collector = NULL;
    next = NULL;
    if (task == NULL && s->config.slots == 1) signalhost(s->global);
    if (task == NULL) task = dispatch(carrier, 0);
    if (task == NULL) {
      lock(s);
      while (!s->stopping) {
        reapcarrier(s);
        if (s->stopping || leavecarrier(s, carrier)) { unlock(s); return NULL; }
        /* Register before the final queue check. A publisher that misses
        ** this registration is visible to dispatch before we can sleep. */
        __atomic_fetch_add(&s->searching, 1, __ATOMIC_SEQ_CST);
        task = dispatch(carrier, 1);
        if (task == NULL) collector = dispatchcollector(carrier);
        if (task == NULL && collector == NULL) waitforwork(carrier);
        __atomic_fetch_sub(&s->searching, 1, __ATOMIC_SEQ_CST);
        if (task != NULL || collector != NULL) break;
      }
      if (s->stopping) { unlock(s); return NULL; }
      unlock(s);
    }
    if (collector != NULL) {
      luaSC_collectidle(carrier, collector);
      __atomic_store_n(&collector->owner, NULL, __ATOMIC_SEQ_CST);
      lock(s);
      lua_assert(s->gc_active != 0);
      s->gc_active--;
      wakecapacity(s);
      unlock(s);
      continue;
    }
    startdispatch(carrier, task);
    /* A provider can reclaim its slot as soon as the queued peer dispatches.
    ** The peer may block in native code before it yields or completes. */
    if (__atomic_load_n(&s->external_yields, __ATOMIC_SEQ_CST) != 0) {
      lock(s);
      __atomic_fetch_add(&s->handoff_epoch, 1, __ATOMIC_SEQ_CST);
      notify(s);
      unlock(s);
    }
    luaCT_resume(&task->fiber, &carrier->context);
    /* The original task may already have resumed elsewhere and retired. */
    task = carrier->active;
    carrier->active = NULL;
    lua_assert(luaQ_current() == NULL && carrier->outgoing == NULL);
    if (task->reason == SC_DONE) {
      int detached = task->root.detached;
      /* Retiring a result or policy can need capacity. Only pass the
      ** slot on when collection can finish without entering the VM. */
      LuaScheduledTask *batch = detached && task->slot != NULL &&
        s->local_spawn_limit != 0 &&
        task->slot->idle_spawn_count == s->local_spawn_limit
        ? trimspawns(task->slot) : NULL;
      int reuse = !detached || (task->policy == NULL && task->root.results == 0 &&
                                task->slot != NULL && batch == NULL &&
                                s->local_spawn_limit != 0);
      LuaExecutionSlot *cache = detached && reuse ? task->slot : NULL;
      next = takefinishedslot(carrier, task, reuse);
      publishcomplete(s, task);
      if (detached) retirespawned(s, task, cache, batch);
      if (cache != NULL && next == NULL) {
        lua_assert(__atomic_load_n(&cache->owner, __ATOMIC_RELAXED) == carrier);
        __atomic_store_n(&cache->busy, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&cache->owner, NULL, __ATOMIC_SEQ_CST);
        slotreturned(s);
      }
      if (next == NULL && s->config.slots > 1) signalhost(s->global);
      continue;
    }
    if (task->reason == SC_PRODUCER) {
      /* Select before requeueing the parent. The usual dispatch rules
      ** still give older work, broadcasts and other processors their turn. */
      next = takefinishedslot(carrier, task, 1);
      enqueuelocal(s, task);
      continue;
    }
    if (task->reason == SC_RESOURCE) {
      int observed = !task->root.detached;
      unsigned state = s->config.slots > 1 && task->slot != NULL
                     ? __atomic_load_n(&task->slot->busy, __ATOMIC_RELAXED) : 0;
      if (state == SLOT_DRAINING)
        carrier->cursor = cast_uint(task->slot - s->slots);
      next = takefinishedslot(carrier, task, 1);
      publishpark(s, task, observed);
      if (state >= SLOT_DRAINING && !next) {
        signalhost(s->global);
        if (state == SLOT_DRAINING && !carrier->standby) pollbatch(s);
      }
      continue;
    }
    lock(s);
    if (keepsslot(task->reason)) {
      LuaExecutionSlot *slot = task->slot;
      bindslot(task, NULL);
      enqueue(s, task);
      releaseownedslot(slot, task);
      wakecapacity(s);
    }
    else enqueue(s, task);
    notify(s);
    unlock(s);
  }
}

static void initcollectors (lua_State *L, void *argument) {
  LuaScheduler *s = argument;
  unsigned i;
  if (s->config.slots == 1) return;  /* payload helpers need a concurrent driver */
  luaD_checkstack(L, 1);
  for (i = 0; i < s->config.slots; i++) {
    lua_State *worker = luaE_newthread(L, 1, 0);
    s->slots[i].collector = worker;
    L->top.p--;
  }
}

static void freecollectors (LuaScheduler *s) {
  unsigned i;
  LuaWorld *world = &s->global->world;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  for (i = 0; i < s->config.slots; i++) {
    lua_State *worker = s->slots[i].collector;
    if (worker != NULL) {
      lua_assert(worker->native_depth == 0 && worker->participation.collector);
      worker->participation.collector = 0;
      s->slots[i].collector = NULL;
    }
  }
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
}

static void destroywaits (LuaScheduler *s) {
  luaX_checksync(pthread_mutex_destroy(&s->stack_mutex));
  luaX_checksync(pthread_cond_destroy(&s->reentry_changed));
  luaX_checksync(pthread_cond_destroy(&s->changed));
  luaX_checksync(pthread_mutex_destroy(&s->mutex));
  luaX_checksync(pthread_mutex_destroy(&s->native_mutex));
}

static size_t carrierdirectory (unsigned limit) {
  return cast_sizet(luaSC_blockindex(limit - 1)) + 1;
}

static void freecarriers (lua_State *L, LuaScheduler *s) {
  size_t count = carrierdirectory(s->config.carriers);
  if (s->carriers == NULL) return;
  for (unsigned i = 0; i < s->initialized_carriers; i++)
    luaX_checksync(pthread_cond_destroy(&luaSC_carrier(s, i)->changed));
  for (size_t i = 0; i < count && s->carriers[i] != NULL; i++)
    luaM_freescheduler(L, s->carriers[i], carrierbytes(i));
  luaM_freescheduler(L, s->carriers, sizeof(*s->carriers) * count);
  s->carriers = NULL;
}

static void freeengine (lua_State *L, LuaScheduler *s) {
  unsigned i;
  luaCT_freereserve(&s->stack_reserve);
  while (s->idle_stack_count != 0)
    luaCT_unmap(s->idle_stacks[--s->idle_stack_count]);
  lua_lock(L);
  luaW_stop(L);
  __atomic_store_n(&G(L)->scheduler_slots, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&s->ready, 0, __ATOMIC_RELEASE);
  freecollectors(s);
  releasespawns(s->spare);
  while (s->spare != NULL) {
    LuaScheduledTask *task = s->spare;
    s->spare = task->next;
    s->spare_count--;
    luaM_freescheduler(L, task, sizeof(*task));
  }
  lua_assert(s->spare_count == 0);
  for (i = 0; i < s->config.slots; i++) {
    LuaAllocationCache **link = &G(L)->slot_caches;
    LuaExecutionSlot *slot = &s->slots[i];
    /* Carriers have joined and cached stacks have surrendered their
    ** execution contexts and sanitizer registrations. */
    releasespawns(slot->idle_spawns);
    while (slot->idle_spawns != NULL) {
      LuaScheduledTask *task = slot->idle_spawns;
      slot->idle_spawns = task->next;
      slot->idle_spawn_count--;
      luaM_freescheduler(L, task, sizeof(*task));
    }
    lua_assert(slot->idle_spawn_count == 0);
    luaM_releasecache(L, &slot->allocation);
    while (*link != &slot->allocation) link = &(*link)->next;
    *link = (*link)->next;
    luaX_checksync(pthread_mutex_destroy(&slot->mutex));
  }
  luaM_free_(L, s->slots, sizeof(*s->slots) * s->config.slots);
  freecarriers(L, s);
  s->slots = NULL;
  __atomic_store_n(&G(L)->scheduler, NULL, __ATOMIC_RELEASE);
  luaW_start(L);
  lua_unlock(L);
  destroywaits(s);
}

static void spawnlimits (LuaScheduler *s) {
  _Static_assert(LUA_SPAWN_SPARE_LIMIT >= 0 &&
                 LUA_SPAWN_SPARE_LIMIT <= 64u * 1024u * 1024u,
                 "spawn reserve exceeds its memory budget");
  size_t stride = luaCT_stackstride();
  unsigned fields = LUA_HOST_REGISTRY_FIELDS > LUA_REGISTRY_FIELDS
                  ? LUA_HOST_REGISTRY_FIELDS : LUA_REGISTRY_FIELDS;
  /* Growing the value stack leaves its embedded backing in the coroutine. */
  size_t entry = stride + sizeof(LuaScheduledTask) + LUA_ALLOC_MAX +
    luaE_inlinebytes(luaE_managedcapacity()) +
    luaE_stackbytes(LUA_SPAWN_STACK_LIMIT) + luaE_stringcachebytes(fields);
  unsigned entries = stride != 0 ? cast_uint(LUA_SPAWN_SPARE_LIMIT / entry) : 0;
  s->batch_stacks = entries >= LUA_FIBER_STACK_BATCH * 2;
  if (s->batch_stacks) entries -= LUA_FIBER_STACK_BATCH - 1;
  s->idle_stack_limit = entries / 8;
  if (s->idle_stack_limit > LUA_SCHEDULER_IDLE_STACKS)
    s->idle_stack_limit = LUA_SCHEDULER_IDLE_STACKS;
  entries -= s->idle_stack_limit;
  s->local_spawn_limit = (entries - entries / 4) / s->config.slots;
  if (s->local_spawn_limit > LOCAL_SPAWNS + SPAWN_BATCH)
    s->local_spawn_limit = LOCAL_SPAWNS + SPAWN_BATCH;
  s->shared_spawn_limit = entries - s->local_spawn_limit * s->config.slots;
}

int luaSC_init (lua_State *L, LuaScheduler *s, const LuaSchedulerConfig *config) {
  unsigned i, initialized = 0;
  size_t directories;
  int status;
  if (s->ready || luaQ_current() != NULL || config == NULL ||
      config->slots == 0 || config->native_limit == 0 ||
      config->carriers <= config->slots || config->carriers > INT_MAX ||
      config->native_limit > config->carriers - config->slots ||
      (config->carrier_target != 0 &&
       (config->carrier_target <= config->slots ||
        config->carrier_target > config->carriers)) ||
      luaM_testsize(config->slots, sizeof(*s->slots))) return EINVAL;
  directories = carrierdirectory(config->carriers);
  memset(s, 0, sizeof(*s));
  s->config = *config;
  spawnlimits(s);
  s->carrier_limit = config->carrier_target != 0
    ? config->carrier_target : config->carriers;
  s->global = G(L);
  status = pthread_mutex_init(&s->mutex, NULL);
  if (status != 0) return status;
  status = luaQ_initmonotoniccond(&s->changed);
  if (status != 0) {
    luaX_checksync(pthread_mutex_destroy(&s->mutex));
    return status;
  }
  status = pthread_mutex_init(&s->native_mutex, NULL);
  if (status != 0) {
    luaX_checksync(pthread_cond_destroy(&s->changed));
    luaX_checksync(pthread_mutex_destroy(&s->mutex));
    return status;
  }
  status = pthread_mutex_init(&s->stack_mutex, NULL);
  if (status == 0) {
    status = pthread_cond_init(&s->reentry_changed, NULL);
    if (status != 0) luaX_checksync(pthread_mutex_destroy(&s->stack_mutex));
  }
  if (status != 0) {
    luaX_checksync(pthread_mutex_destroy(&s->native_mutex));
    luaX_checksync(pthread_cond_destroy(&s->changed));
    luaX_checksync(pthread_mutex_destroy(&s->mutex));
    return status;
  }
  lua_lock(L);
  {
    global_State *g = G(L);
    LuaScheduler *expected = NULL;
    luaX_checksync(pthread_mutex_lock(&g->world.mutex));
    if (g->task_admission_closed) status = ECANCELED;
    else if (__atomic_load_n(&g->scheduler_thread_limit, __ATOMIC_ACQUIRE) !=
             config->startup_limit) status = EBUSY;
    else if (!__atomic_compare_exchange_n(&g->scheduler, &expected, s, 0,
              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) status = EBUSY;
    luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  }
  if (status != 0) {
    lua_unlock(L);
    destroywaits(s);
    return status;
  }
  s->slots = luaM_realloc_(L, NULL, 0, config->slots * sizeof(*s->slots));
  s->carriers = luaM_allocscheduler(L, directories * sizeof(*s->carriers));
  if (s->carriers != NULL)
    memset(s->carriers, 0, directories * sizeof(*s->carriers));
  if (s->slots == NULL || s->carriers == NULL) status = ENOMEM;
  else {
    memset(s->slots, 0, config->slots * sizeof(*s->slots));
    for (i = 0; i < config->slots; i++) {
      status = pthread_mutex_init(&s->slots[i].mutex, NULL);
      if (status != 0) break;
      initialized++;
    }
  }
  if (status == 0) {
    ptrdiff_t top = savestack(L, L->top.p);
    if (luaD_rawrunprotected(L, initcollectors, s) != LUA_OK) status = ENOMEM;
    L->top.p = restorestack(L, top);
  }
  for (i = 0; status == 0 && i <= luaSC_blockindex(config->slots); i++)
    status = ensurecarrierblock(L, s, i);
  if (status != 0) {
    if (initialized != 0) freecollectors(s);
    while (initialized != 0)
      luaX_checksync(pthread_mutex_destroy(&s->slots[--initialized].mutex));
    luaM_free_(L, s->slots, s->slots ? config->slots * sizeof(*s->slots) : 0);
    freecarriers(L, s);
    s->slots = NULL;
    luaX_checksync(pthread_mutex_lock(&G(L)->world.mutex));
    __atomic_store_n(&G(L)->scheduler, NULL, __ATOMIC_RELEASE);
    luaX_checksync(pthread_mutex_unlock(&G(L)->world.mutex));
    lua_unlock(L);
    destroywaits(s);
    return status;
  }
  luaX_checksync(pthread_mutex_lock(&G(L)->world.mutex));
  for (i = 0; i < config->slots; i++) {
    s->slots[i].allocation.global = G(L);
    s->slots[i].allocation.permission = &s->slots[i].owner;
    if (i < LUA_GATE_OFFER_MASK >> LUA_GATE_OFFER_SHIFT)
      s->slots[i].stack_offer = (cast(LuaStackWord, i) + 1) << LUA_GATE_OFFER_SHIFT;
    s->slots[i].allocation.slot_pages = &s->slots[i].stack_pages;
    s->slots[i].allocation.returned = cachereturned;
    s->slots[i].allocation.context = s;
    s->slots[i].allocation.next = G(L)->slot_caches;
    G(L)->slot_caches = &s->slots[i].allocation;
  }
  luaX_checksync(pthread_mutex_unlock(&G(L)->world.mutex));
  lua_unlock(L);
  for (i = 0; i <= config->slots; i++) {
    status = startcarrier(s, i);
    if (status != 0) break;
    lock(s);
    __atomic_store_n(&s->created, i + 1, __ATOMIC_RELEASE);
    publishcapacity(s, i + 1);
    notify(s);
    unlock(s);
  }
  if (status != 0) {
    lock(s);
    s->stopping = 1;
    notify(s);
    unlock(s);
    while (i != 0)
      joincarrier(luaSC_carrier(s, --i));
    freeengine(L, s);
    return status;
  }
  __atomic_store_n(&s->global->scheduler_slots, config->slots, __ATOMIC_RELAXED);
  __atomic_store_n(&s->ready, 1, __ATOMIC_RELEASE);
  luaSC_notifygc(G(L));
  return 0;
}

static void configureexecution (LuaScheduler *s, LuaScheduledTask *task) {
  LuaExecution *execution = &task->fiber.execution;
  execution->context = task;
  execution->scheduler = s;
  execution->policy = task->policy;
  execution->empty_policy = s->global->policy_factory != NULL ? s->global : NULL;
  execution->poll = poll;
  execution->request_handoff = requesthandoff;
  execution->wait = resourcewait;
  execution->wake = resourcewake;
  execution->pin_carrier = pincarrier;
  execution->unpin_carrier = unpincarrier;
  task->polls = s->config.quantum_polls;
}

/* The slot owner has already admitted a detached child. Publish both
** counters before making it available to thieves. */
static void publishchild (LuaScheduler *s, LuaScheduledTask *task,
                          LuaExecutionSlot *slot, int nargs) {
  LuaExecutionSlot *shard = &s->slots[task->root.shard];
  task->scheduler = s;
  task->home = cast_uint(slot - s->slots);
  task->nargs = nargs;
  task->reason = SC_CHILD;
  __atomic_fetch_add(&shard->detached, 1, __ATOMIC_SEQ_CST);
  __atomic_fetch_add(&shard->submitted, 1, __ATOMIC_SEQ_CST);
  enqueuelocal(s, task);
}

int luaSC_submit (LuaScheduler *s, LuaScheduledTask *task, lua_State *L,
                  int nargs) {
  LuaFiberStack stack = {0};
  LuaExecution *execution;
  LuaExecution *caller = luaQ_current();
  int status;
  if (!s->ready || task->scheduler != NULL || s->global != G(L) ||
      (caller != NULL && ((!task->root.detached && !task->root.joined) ||
                          caller->scheduler != s)) ||
      nargs < 0) return EINVAL;
  if (task->root.detached && task->fiber.stack.mapping != NULL) {
    if (__atomic_load_n(&s->closed, __ATOMIC_ACQUIRE)) return ESHUTDOWN;
    stack = task->fiber.stack;
  }
  else {
    lock(s);
    if (s->closed) {
      unlock(s);
      return ESHUTDOWN;
    }
    if (s->idle_stack_count != 0)
      stack = s->idle_stacks[--s->idle_stack_count];
    unlock(s);
  }
  if (stack.mapping == NULL) {
    luaX_checksync(pthread_mutex_lock(&s->stack_mutex));
    if (task->root.detached && s->batch_stacks)
      stack = luaCT_takestack(&s->stack_reserve);
    /* A reserved mapping belongs exclusively to this task. Fault in its
    ** initial frame outside the lock. Serialize only individual map misses. */
    if (stack.mapping != NULL) luaX_checksync(pthread_mutex_unlock(&s->stack_mutex));
  }
  status = luaCT_create(&task->fiber, stack, taskentry, task);
  if (stack.mapping == NULL) luaX_checksync(pthread_mutex_unlock(&s->stack_mutex));
  if (status != 0) return status;
  configureexecution(s, task);
  execution = &task->fiber.execution;
  if (task->root.detached && caller != NULL && caller->poll == poll &&
      caller->allocation_cache != NULL) {
    LuaExecutionSlot *slot = cast(LuaScheduledTask *, caller->context)->slot;
    task->root.shard = cast_byte((slot - s->slots) % LUA_TASK_SHARDS);
  }
  else if (task->root.detached) {
    /* A host has no current slot. Spread stop registration over the
    ** same processors that receive its initial dispatches. */
    task->home = __atomic_fetch_add(&s->next_home, 1, __ATOMIC_RELAXED)
                 % s->config.slots;
    task->root.shard = cast_byte(task->home % LUA_TASK_SHARDS);
  }
  /* Admission may wait for GC. The VM owns every root before publication. */
  status = luaTK_admit(L, nargs, &task->root, execution);
  if (status != LUA_OK) {
    luaCT_unmap(luaCT_release(&task->fiber));
    if (task->root.detached && s->batch_stacks) {
      lock(s);
      restartspawnreserves(s);
      unlock(s);
    }
    return status;
  }
  /* Work created on a processor starts there. External submissions have
  ** no processor and enter the queues in round-robin order. */
  if (caller != NULL && caller->poll == poll && caller->allocation_cache != NULL) {
    LuaExecutionSlot *slot = cast(LuaScheduledTask *, caller->context)->slot;
    lua_assert(!task->root.cli_group && caller->allocation_cache == &slot->allocation);
    if (task->root.detached) {
      publishchild(s, task, slot, nargs);
      return LUA_OK;
    }
    task->home = cast_uint(slot - s->slots);
    task->reason = SC_CHILD;
  }
  /* Register completion ownership before publishing runnable work. */
  lock(s);
  if (task->root.detached)
    __atomic_fetch_add(&s->slots[task->root.shard].detached, 1, __ATOMIC_SEQ_CST);
  else {
    /* Failure publication and enqueue share this admission boundary. */
    if (task->root.cli_group &&
        __atomic_load_n(&s->cli_failure, __ATOMIC_RELAXED) != NULL) {
      unlock(s);
      luaTK_unadmit(&task->root);
      luaCT_unmap(luaCT_release(&task->fiber));
      return ECANCELED;
    }
    task->registered_next = s->tasks;
    task->registered_link = &s->tasks;
    if (s->tasks != NULL) s->tasks->registered_link = &task->registered_next;
    s->tasks = task;
  }
  task->scheduler = s;
  task->nargs = nargs;
  __atomic_fetch_add(&s->slots[task->root.shard].submitted, 1, __ATOMIC_SEQ_CST);
  if (task->reason == SC_CHILD) {
    unlock(s);
    enqueuelocal(s, task);
  }
  else {
    if (!task->root.detached)
      task->home = __atomic_fetch_add(&s->next_home, 1, __ATOMIC_RELAXED)
                   % s->config.slots;
    enqueue(s, task);
    notify(s);
    unlock(s);
  }
  return LUA_OK;
}

/* The shared reserve serves short bursts. Keep most of it available
** to other processors even when one local queue runs dry. */
static LuaScheduledTask *takespare (LuaScheduler *s) {
  LuaScheduledTask *task = s->spare;
  if (task != NULL) {
    s->spare = task->next;
    __atomic_fetch_sub(&s->spare_count, 1, __ATOMIC_RELAXED);
  }
  return task;
}

/* A stale miss just creates a fresh record. Never wait behind a cold map
** to inspect an empty reserve. The list itself stays under stack_mutex. */
static int hasspares (LuaScheduler *s) {
  return __atomic_load_n(&s->spare_count, __ATOMIC_RELAXED) != 0;
}

static void refillspawns (LuaScheduler *s, LuaExecutionSlot *slot) {
  luaX_checksync(pthread_mutex_lock(&s->stack_mutex));
  unsigned limit = s->local_spawn_limit < SPAWN_REFILL ? s->local_spawn_limit : SPAWN_REFILL;
  while (slot->idle_spawn_count < limit && s->spare != NULL) {
    LuaScheduledTask *task = takespare(s);
    task->next = slot->idle_spawns;
    slot->idle_spawns = task;
    __atomic_store_n(&slot->idle_spawn_count, slot->idle_spawn_count + 1,
                     __ATOMIC_RELAXED);
  }
  luaX_checksync(pthread_mutex_unlock(&s->stack_mutex));
}

/* luaCT_create initializes the leading fiber, including its saved
** registers, native stack state and execution, exactly once. */
static void resetspawn (LuaScheduledTask *task, LuaFiberStack stack, int linger) {
  size_t offset = offsetof(LuaScheduledTask, root);
  _Static_assert(offsetof(LuaScheduledTask, fiber) == 0, "fiber must be first");
  memset(cast(char *, task) + offset, 0, sizeof(*task) - offset);
  task->fiber.stack = stack;
  task->root.detached = 1;
  task->root.managed_pipe = !linger;
}

/* Arguments have already been promoted. From reservation until enqueue
** there are no allocations or suspension points. A collector borrowing
** the child gate wins immediately and we construct a fresh thread. */
int luaSC_tryspawn (lua_State *L, int entries, int linger) {
  LuaExecution *caller = luaQ_current();
  LuaScheduler *s;
  LuaExecutionSlot *slot;
  LuaScheduledTask *task;
  LuaFiberStack stack;
  lua_State *child;
  if (caller == NULL || caller->poll != poll || caller->allocation_cache == NULL ||
      caller->scheduler->global != G(L)) return 0;
  s = caller->scheduler;
  if (__atomic_load_n(&s->closed, __ATOMIC_ACQUIRE)) return 0;
  slot = cast(LuaScheduledTask *, caller->context)->slot;
  if (slot->idle_spawns == NULL && hasspares(s)) refillspawns(s, slot);
  task = slot->idle_spawns;
  if (task == NULL || (child = task->root.thread) == NULL ||
      luaX_tryreserve(child) != 1) return 0;
  lua_assert(child->private_spawn && child->ci == &child->base_ci &&
             child->top.p == child->stack.p + 1 && child->openupval == NULL &&
             child->stack_last.p - child->top.p >= entries);
  luaE_resetspawn(L, child, entries);
  slot->idle_spawns = task->next;
  __atomic_store_n(&slot->idle_spawn_count, slot->idle_spawn_count - 1,
                   __ATOMIC_RELAXED);
  stack = task->fiber.stack;
  resetspawn(task, stack, linger);
  /* The record already owns a guarded stack. Readmission runs under
  ** the parent's participation and cannot transfer the current slot. */
  if (luaCT_create(&task->fiber, stack, taskentry, task) == 0) {
    configureexecution(s, task);
    task->root.shard = cast_byte((slot - s->slots) % LUA_TASK_SHARDS);
    if (luaTK_readmit(L, child, entries - 1, &task->root,
                      &task->fiber.execution) == LUA_OK) {
      /* Transfer the pin to the registry before publishing runnable work. */
      __atomic_fetch_sub(&child->operation_roots, 1, __ATOMIC_RELEASE);
      luaX_endreserve(child, 1);
      publishchild(s, task, slot, entries - 1);
      return 1;
    }
    task->fiber.stack = luaCT_release(&task->fiber);
  }
  child->top.p = child->stack.p + 1;
  task->root.thread = child;
  task->next = slot->idle_spawns;
  slot->idle_spawns = task;
  __atomic_store_n(&slot->idle_spawn_count, slot->idle_spawn_count + 1,
                   __ATOMIC_RELAXED);
  luaX_endreserve(child, 1);
  return 0;
}

int luaSC_spawn (lua_State *L, LuaScheduler *s, lua_State *child, int nargs,
                  int linger) {
  LuaScheduledTask *task = NULL;
  LuaFiberStack stack = {0};
  LuaWorldScope scope = luaW_suspendapi();
  LuaExecution *caller = luaQ_current();
  int status;
  if (caller != NULL && caller->scheduler == s && caller->poll == poll &&
      caller->allocation_cache != NULL) {
    LuaScheduledTask *parent = caller->context;
    LuaExecutionSlot *slot = parent->slot;
    lua_assert(slot != NULL && caller->allocation_cache == &slot->allocation &&
               __atomic_load_n(&slot->owner, __ATOMIC_RELAXED) == taskowner(parent));
    task = slot->idle_spawns;
    if (task != NULL) {
      slot->idle_spawns = task->next;
      __atomic_store_n(&slot->idle_spawn_count, slot->idle_spawn_count - 1,
                       __ATOMIC_RELAXED);
      stack = task->fiber.stack;
      unpinspawn(task);
    }
  }
  if (task == NULL && hasspares(s)) {
    luaX_checksync(pthread_mutex_lock(&s->stack_mutex));
    task = takespare(s);
    luaX_checksync(pthread_mutex_unlock(&s->stack_mutex));
    if (task != NULL) {
      unpinspawn(task);
      stack = task->fiber.stack;
    }
  }
  if (task == NULL) {
    lua_lock(L);
    task = luaM_allocscheduler(L, sizeof(*task));
    lua_unlock(L);
  }
  if (task == NULL) status = ENOMEM;
  else {
    resetspawn(task, stack, linger);
    if (s->global->policy_factory != NULL &&
        !s->global->policy_factory(child, NULL, s->global->policy_context,
                                    &task->policy)) status = ENOMEM;
    else status = luaSC_submit(s, task, child, nargs);
    if (status != 0) {
      if (task->fiber.stack.mapping != NULL) luaCT_unmap(task->fiber.stack);
      lua_lock(L);
      luaCP_release(L, task->policy);
      luaM_freescheduler(L, task, sizeof(*task));
      lua_unlock(L);
    }
  }
  luaW_restoreapi(scope);
  return status;
}

/* The child is independently admitted and runnable. Only the outer managed
** spawn call can hand off here, after the temporary child root is gone. */
void luaSC_afterspawn (lua_State *L) {
  LuaExecution *execution = luaX_execution(L);
  LuaScheduledTask *task;
  LuaWorldScope scope;
  if (execution == NULL || execution->poll != poll) return;
  task = execution->context;
  if (task->turn != TURN_PRODUCER || task->root.thread != L ||
      execution->managed_depth != 1 || execution->allocation_cache == NULL ||
      execution->native_depth != 0 || execution->pin_depth != 0 ||
      L->native_depth != 1 || L->object_scopes != NULL || luaW_ownsheap(L))
    return;
  scope = luaW_detach(L);
  task->handoffs++;
  pause(task, SC_PRODUCER);
  luaW_attach(L, scope);
}

void luaSC_drainspawned (LuaScheduler *s) {
  lock(s);
  while (s->closed && luaSC_spawns(s) != 0) changed(s);
  unlock(s);
}

void luaSC_waituntil (LuaScheduledTask *task, const struct timespec *deadline) {
  LuaScheduler *s = task->scheduler;
  int status = 0;
  lua_assert(s != NULL && luaQ_current() == NULL);
  if (luaSC_complete(task)) return;
  lock(s);
  __atomic_fetch_add(&s->completion_waiters, 1, __ATOMIC_SEQ_CST);
  while (!luaSC_complete(task) && status != ETIMEDOUT) {
    if (deadline == NULL) changed(s);
    else {
      status = luaQ_timedwait(&s->changed, &s->mutex, deadline);
      if (status != ETIMEDOUT) luaX_checksync(status);
    }
  }
  __atomic_fetch_sub(&s->completion_waiters, 1, __ATOMIC_SEQ_CST);
  unlock(s);
}

void luaSC_wait (LuaScheduledTask *task) {
  luaSC_waituntil(task, NULL);
}

static int collecttask (lua_State *L, LuaScheduledTask *task,
                        int *status, int *results, LuaExecutionSlot *local) {
  LuaScheduler *s = task->scheduler;
  int result;
  if (s == NULL || (luaQ_current() != NULL && !task->root.joined))
    return LUA_TK_INVALID;
  /* Slot recall holds this mutex while inspecting an incomplete task's
  ** Lua root. Wait for that inspection before removing the root. */
  if (!luaSC_complete(task)) return LUA_TK_PENDING;
  finishrecall(s);
  if (local != NULL && task->root.reusable)
    __atomic_fetch_add(&task->root.thread->operation_roots, 1, __ATOMIC_RELEASE);
  result = luaTK_collect(L, &task->root, status, results);
  if (local != NULL && !task->root.reusable) task->root.thread = NULL;
  if (result == LUA_OK) {
    LuaFiberStack stack = luaCT_release(&task->fiber);
    if (local != NULL) {
      lua_assert(task->root.detached && local->idle_spawn_count < s->local_spawn_limit);
      task->fiber.stack = stack;
      task->next = local->idle_spawns;
      local->idle_spawns = task;
      __atomic_store_n(&local->idle_spawn_count, local->idle_spawn_count + 1,
                       __ATOMIC_RELAXED);
      endspawn(s, task->root.shard, SPAWN_FINISHED + 1);
      return result;
    }
    lock(s);
    if (task->root.detached)
      __atomic_fetch_sub(&s->slots[task->root.shard].detached, SPAWN_FINISHED, __ATOMIC_RELAXED);
    else {
      *task->registered_link = task->registered_next;
      if (task->registered_next != NULL)
        task->registered_next->registered_link = task->registered_link;
      task->registered_link = NULL;
    }
    if (!s->closed && s->idle_stack_count < s->idle_stack_limit) {
      s->idle_stacks[s->idle_stack_count++] = stack;
      stack.mapping = NULL;
      restartspawnreserves(s);
    }
    unlock(s);
    if (stack.mapping != NULL) luaCT_unmap(stack);
  }
  return result;
}

int luaSC_collect (lua_State *L, LuaScheduledTask *task,
                    int *status, int *results) {
  return collecttask(L, task, status, results, NULL);
}

/* Nested coroutines share the execution but do not own the worker. */
static LuaWorker *currentworker (lua_State *L) {
  LuaExecution *execution = luaQ_current();
  if (execution != NULL && execution->poll == poll) {
    LuaScheduledTask *task = execution->context;
    if (task->root.joined && task->root.thread == L)
      return cast(LuaWorker *, task);
  }
  return NULL;
}

void luaSC_workerselfclose (lua_State *L) {
  LuaWorker *worker = currentworker(L);
  /* Self-close runs handlers inside resume, before taskentry sees failure. */
  if (worker != NULL) failworker(&worker->task);
}

/* Worker entry points can be observed through debug.getinfo. Only the
** scheduler's initial call may borrow the parent's native state. */
void *luaSC_workerdata (lua_State *L, unsigned *index) {
  LuaWorker *worker = currentworker(L);
  if (worker == NULL || L->ci->previous != &L->base_ci) return NULL;
  *index = cast_uint(worker - worker->join->workers);
  return worker->join->data;
}

void luaSC_runworkers (lua_State *L, LuaScheduler *s, LuaWorker *workers,
                       unsigned count, void *data) {
  LuaExecution *caller = luaQ_current();
  LuaTaskRoot *parent = caller == NULL ? NULL :
    __atomic_load_n(&caller->task, __ATOMIC_ACQUIRE);
  LuaJoin join = {0};
  LuaWorldScope scope;
  unsigned i, started;
  int stopped = 0, interrupted = 0, incomplete = 0;
  join.workers = workers;
  join.data = data;
  if (pthread_mutex_init(&join.mutex, NULL) != 0)
    luaL_error(L, "cannot initialize worker lock");
  if (luaQ_initmonotoniccond(&join.changed) != 0) {
    luaX_checksync(pthread_mutex_destroy(&join.mutex));
    luaL_error(L, "cannot initialize worker wait");
  }
  /* No throwing operations from admission until the last worker retires.
  ** Release the caller's slot while waiting, including on the error path. */
  scope = luaW_suspendapi();
  for (started = 0; started < count; started++) {
    LuaWorker *worker = workers + started;
    worker->task.root.joined = 1;
    worker->task.root.managed_shell = parent != NULL && parent->managed_shell;
    worker->task.root.managed_pipe = parent != NULL && parent->managed_pipe;
    worker->join = &join;
    if (luaSC_submit(s, &worker->task, worker->thread, 0) != LUA_OK)
      break;
  }
  luaX_checksync(pthread_mutex_lock(&join.mutex));
  while (join.finished < started && started == count && join.failed == NULL &&
         !stopped && !interrupted) {
    if (G(L)->cli_interrupt != NULL && luaQ_current() == NULL)
      interrupted = luaQ_waitcli(L, &join.mutex, &join.changed, &join.waiters);
    else
      stopped = luaQ_waitchannel(L, &join.mutex, &join.changed, &join.waiters);
  }
  if (join.finished < started) {
    luaX_checksync(pthread_mutex_unlock(&join.mutex));
    for (i = 0; i < started; i++)
      luaTK_requeststop(&workers[i].task.root);
    luaX_checksync(pthread_mutex_lock(&join.mutex));
    while (join.finished < started)
      luaQ_wait(L, &join.mutex, &join.changed, &join.waiters);
  }
  luaX_checksync(pthread_mutex_unlock(&join.mutex));
  for (i = 0; i < started; i++) {
    int status, results;
    lua_State *receiver = join.failed == &workers[i].task ? L : NULL;
    if (luaSC_collect(receiver, &workers[i].task, &status, &results) != LUA_OK)
      abort();  /* parent reserved the single error slot before admission */
    if (receiver != NULL && status == LUA_OK) incomplete = 1;
  }
  luaX_checksync(pthread_cond_destroy(&join.changed));
  luaX_checksync(pthread_mutex_destroy(&join.mutex));
  luaW_restoreapi(scope);
  if (interrupted) luaQ_cliinterrupt(L);
  if (stopped == LUA_CHANNEL_CANCELLED) {
    luaTK_cancelledwait(L);
    luaL_error(L, "worker wait cancelled");
  }
  lua_lock(L);
  luaTK_checkstop(L);
  lua_unlock(L);
  if (started != count) luaL_error(L, "cannot start sort worker");
  if (incomplete) luaL_error(L, "sort worker closed before completion");
  if (join.failed != NULL) lua_error(L);
}

int luaSC_shutdown (LuaScheduler *s) {
  int status;
  if (!s->ready) return EINVAL;
  lock(s);
  __atomic_fetch_or(&s->callbacks, UINT64_C(1) << 32, __ATOMIC_SEQ_CST);
  __atomic_store_n(&s->closed, 1, __ATOMIC_SEQ_CST);
  notify(s);
  unlock(s);
  status = luaTK_shutdown(s->global);
  lock(s);
  if (luaSC_spawns(s) != 0 || luaSC_callbacks(s) != 0) status = LUA_TK_PENDING;
  unlock(s);
  return status;
}

static void callbackoutcome (LuaCallbackOutcome *out, int status,
                              LuaExecution *execution, LuaTaskRoot *root) {
  if (out != NULL && status >= 0) {
    out->lua_status = status;
    out->exhausted = execution != NULL && execution->policy != NULL &&
      __atomic_load_n(&execution->policy->exhausted, __ATOMIC_ACQUIRE);
    out->stopped = root != NULL &&
      __atomic_load_n(&root->stop_delivered, __ATOMIC_ACQUIRE);
  }
}

/* Closing and admission compete on one word. An admitted provider is
** counted until its root, policy and any capacity loans are retired.
** Nested entries share the outer admission and cancellation scope. */
static int admitcallback (LuaScheduler *s) {
  uint64_t active = __atomic_load_n(&s->callbacks, __ATOMIC_RELAXED);
  unsigned peak;
  do {
    if (active >> 32) return LUA_CB_REVOKED;
    if (active >= s->config.callback_limit) return LUA_CB_CAPACITY;
  } while (!__atomic_compare_exchange_n(&s->callbacks, &active, active + 1,
                                        1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
  /* Invalidate the previous interval before starting the first provider.
  ** Otherwise a short callback could finish just as the old timer expires. */
  if (active == 0 && __atomic_load_n(&s->spawn_observed, __ATOMIC_SEQ_CST)) {
    lock(s);
    s->spawn_deadline.tv_sec = 0;
    unlock(s);
  }
  peak = __atomic_load_n(&s->callbacks_peak, __ATOMIC_RELAXED);
  while (peak <= active &&
         !__atomic_compare_exchange_n(&s->callbacks_peak, &peak,
           cast_uint(active + 1), 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
  return LUA_OK;
}

/* Spread a registration's stacks across consecutive probe origins.
** A second registration arriving during growth must not create persistent
** collisions between two stacks of the first one. */
void luaSC_callbackhome (LuaExecution *execution, LuaCallbackEntry *entry) {
  LuaScheduledTask *task = execution->context;
  LuaScheduler *s = execution->scheduler;
  LuaCallback *callback = entry->callback;
  unsigned home = __atomic_load_n(&callback->home, __ATOMIC_RELAXED);
  if (home == 0) {
    unsigned candidate = 1 + __atomic_fetch_add(&s->next_home, 1,
                                      __ATOMIC_RELAXED) % s->config.slots;
    if (__atomic_compare_exchange_n(&callback->home, &home, candidate, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      home = candidate;
  }
  /* Fix the owner identity before the first managed slot acquisition. */
  lua_assert(task->slot == NULL);
  task->root.thread = entry->slot->thread;
  task->home = (home - 1 + entry->slot->index) % s->config.slots;
  task->root.shard = cast_byte(task->home % LUA_TASK_SHARDS);
}

static void finishcallback (LuaScheduler *s) {
  lua_assert(luaSC_callbacks(s) != 0);
  __atomic_fetch_sub(&s->callbacks, 1, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&s->spawn_observed, __ATOMIC_SEQ_CST) &&
      luaSC_callbacks(s) == 0) {
    lock(s);
    restartspawnreserves(s);
    unlock(s);
  }
  /* The provider retains the registration through this notification.
  ** No scheduler condition predicate waits on the callback count. */
  if (s->completed != NULL) s->completed(s->completion_context);
}

int luaSC_callback (LuaScheduler *s, LuaCallback *callback,
                    void (*invoke)(lua_State *, void *), void *context,
                    char *error, size_t error_size, LuaCallbackOutcome *out) {
  LuaExecution *current = luaQ_current();
  LuaScheduledTask task = {0};
  LuaCallbackEntry entry;
  int status;
  /* The first stack's global pointer can share a cache line with its top.
  ** Validate membership without touching another provider's live stack. */
  if (!s->ready || callback == NULL || callback->global != s->global ||
      invoke == NULL || (error_size != 0 && error == NULL)) return LUA_CB_INVALID;
  if (error_size != 0) error[0] = '\0';
  if (current != NULL && current->scheduler != s) return LUA_CB_INVALID;
  if (__atomic_load_n(&s->callbacks, __ATOMIC_ACQUIRE) >> 32)
    return LUA_CB_REVOKED;
  status = luaCB_enter(callback, current, &entry);
  if (status != LUA_OK) return status;
  if (current != NULL) {
    status = luaCB_invoke(&entry, NULL, NULL, invoke, context, error, error_size);
    callbackoutcome(out, status, current,
                    __atomic_load_n(&current->task, __ATOMIC_ACQUIRE));
    luaCB_leave(&entry);
    return status;
  }
  status = admitcallback(s);
  if (status != LUA_OK) {
    luaCB_leave(&entry);
    return status;
  }
  configureexecution(s, &task);
  task.scheduler = s;
  task.external = 1;
  if (s->global->policy_factory != NULL) {
    if (!s->global->policy_factory(mainthread(s->global), callback->policy_settings,
                                  s->global->policy_context, &task.policy)) {
      finishcallback(s);
      luaCB_leave(&entry);
      callbackoutcome(out, LUA_ERRMEM, NULL, NULL);
      return LUA_ERRMEM;
    }
    task.fiber.execution.policy = task.policy;
  }
  status = luaCB_invoke(&entry, &task.fiber.execution, &task.root,
                        invoke, context, error, error_size);
  callbackoutcome(out, status, &task.fiber.execution, &task.root);
  if (task.policy != NULL) {
    lua_State *L = mainthread(s->global);
    __atomic_store_n(&task.policy->active, 0, __ATOMIC_RELEASE);
    lua_lock(L);
    luaCP_release(L, task.policy);
    lua_unlock(L);
  }
  lua_assert(task.slot == NULL && task.waiter == NULL &&
             task.fiber.execution.allocation_cache == NULL);
  finishrecall(s);
  finishcallback(s);
  luaCB_leave(&entry);
  return status;
}

int luaSC_destroy (lua_State *L, LuaScheduler *s) {
  unsigned i;
  if (!s->ready || G(L) != s->global || luaQ_current() != NULL) return EINVAL;
  lock(s);
  if (s->tasks != NULL || luaSC_spawns(s) != 0 || luaSC_callbacks(s) != 0 || s->creating) {
    unlock(s);
    return EBUSY;
  }
  __atomic_fetch_or(&s->callbacks, UINT64_C(1) << 32, __ATOMIC_SEQ_CST);
  __atomic_store_n(&s->closed, 1, __ATOMIC_RELEASE);
  s->stopping = 1;
  notify(s);
  unlock(s);
  /* Stopping freezes the live prefix. A reaper runs on one of those workers
  ** and clears s->retiring before it exits. Inspect the remaining retirement
  ** only after every possible reaper has joined. */
  for (i = 0; i < luaSC_workercount(s); i++)
    joincarrier(luaSC_carrier(s, i));
  if (s->retiring != NULL) joincarrier(s->retiring);
  freeengine(L, s);
  return 0;
}
