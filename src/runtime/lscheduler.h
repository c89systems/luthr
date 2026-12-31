/* Private production task engine. See lua.h for license. */
#ifndef lscheduler_h
#define lscheduler_h

#include "lcontext.h"
#include "ltask.h"
#include "lcallback.h"

typedef struct LuaScheduler LuaScheduler;
typedef struct LuaScheduledTask LuaScheduledTask;
typedef struct LuaExecutionSlot LuaExecutionSlot;

#ifndef LUA_SPAWN_SPARE_LIMIT
#define LUA_SPAWN_SPARE_LIMIT (64u * 1024u * 1024u)
#endif
#define LUA_SPAWN_STACK_LIMIT (4 * BASIC_STACK_SIZE)
typedef struct LuaCarrier LuaCarrier;

typedef struct LuaSchedulerConfig {
  unsigned slots;
  unsigned carriers;
  unsigned native_limit;
  unsigned quantum_polls;  /* zero selects an elapsed-time slice */
  unsigned callback_limit;
  unsigned carrier_target;  /* zero uses the configured ceiling */
  unsigned startup_limit;  /* validates an unstarted VM's configuration */
} LuaSchedulerConfig;

struct LuaExecutionSlot {
  void *owner;  /* atomic allocation-cache permission and task identity */
  LuaStackWord stack_offer;  /* encoded slot identity for combined withdrawals */
  unsigned offers;  /* advanced by the slot owner before a native offer */
  unsigned sampled_offers;  /* last value observed by the slot watcher */
  pthread_mutex_t mutex;
  LuaScheduledTask *head, *tail;
  unsigned count, retained;  /* retained counts queued tasks with large heaps */
  unsigned recent_turns;  /* local dispatches bypassing the oldest peer */
  unsigned local_dispatches, steal_cursor;  /* slot owner only */
  LuaScheduledTask *idle_spawns;  /* guarded stack and record, slot owner only */
  unsigned idle_spawn_count;  /* slot writes, idle reclaimer samples */
  LuaAllocationCache allocation;
  LuaSlotAllocPages stack_pages;
  lua_State *collector;  /* pinned until carriers have joined */
  LuaExecution collector_execution;  /* bounded, non-parking payload work */
  LuaScheduledTask *continuation;  /* at most one preferential resumption */
  LuaScheduledTask *broadcast_head, *broadcast_tail;
  /* Credit stays at the enqueue slot until dispatch, including steals. */
  unsigned runnable;
  uint64_t submitted;  /* monotonic publication generation */
  uint64_t detached;  /* atomic outstanding (low), completed (high) */
  uint64_t progress;  /* recent dispatch time sampled by the owner */
  unsigned ordinary_turns;  /* dispatches since servicing a pending broadcast */
  LuaScheduledTask *successor;  /* slot owner only, sampled by diagnostics */
  unsigned successor_polls, successor_turns;
  /* Local publishers read this hint on every enqueue. Isolate it from
  ** the owner identity, queue mutations and dispatch counters. */
  char padding[64];
  unsigned busy;
  char tail_padding[64];
};

l_sinline void luaSC_noteoffer (LuaExecutionSlot *slot) {
  unsigned offers = __atomic_load_n(&slot->offers, __ATOMIC_RELAXED);
  __atomic_store_n(&slot->offers, offers + 1, __ATOMIC_RELEASE);
}

enum { LUA_SC_BATCH_LOCAL = 1, LUA_SC_BATCH_SHARED };
enum { LUA_SC_WAKE_BATCH = 32 };  /* one group of a sustained host burst */

struct LuaScheduledTask {
  LuaFiber fiber;
  LuaTaskRoot root;
  LuaPolicy *policy;
  LuaScheduler *scheduler;
  LuaScheduledTask *next, *previous;  /* local runnable queue */
  LuaScheduledTask *registered_next;
  LuaScheduledTask **registered_link;
  LuaExecutionSlot *slot;  /* active slot or the last native offer */
  LuaStackWord stack_offer;  /* last offer published in the root's stack gate */
  LuaWaiter *waiter;
  LuaCarrier *carrier;  /* current dispatch; changes only after publication */
  LuaCarrier *affinity;  /* atomic reservation while pinned/inside opaque C */
  uint64_t slice_deadline;  /* set at the first contended poll */
  unsigned home, polls;
  unsigned dispatches, handoffs, migrations, parks, early_wakes;
  int native_used;  /* zero until return, then one plus consecutive contended returns */
  int nargs, reason, notified;
  int published;  /* atomic handoff between the carrier and the notifier */
  int complete;  /* atomic; carrier has returned from the fiber */
  int native;  /* atomic permit grant, held through both active use and reuse */
  int native_pending, native_routing, native_notified, external;
  lu_byte short_polls;  /* polls left before treating this turn as long */
  lu_byte batched;  /* waiting for dispatch from a host wake batch */
  lu_byte turn;  /* queue position at dispatch */
  lu_byte queued_return;  /* this native activation joined the reentry queue */
  uint64_t native_deadline;  /* expiry after the first contended Lua poll */
  uint64_t minor_deadline;  /* owner's initial slice for an explicit minor */
  size_t slice_live;  /* private bytes at slice start or first timed handoff */
  size_t ready_live;  /* last owned sample of the task-private heap */
  uint64_t ready_deadline;  /* set on the first preferential bypass */
  LuaCarrier *write_carrier;  /* time-limited preference after hash collisions */
  uintptr_t write_cell;  /* sampled address, never dereferenced */
  uint64_t write_deadline;
  unsigned write_collisions;
  int write_move;
};

struct LuaCarrier {
  LuaScheduler *scheduler;
  pthread_t thread;
  /* Group the cursor with its own saved context to avoid sharing a
  ** cache line with the next carrier's dispatch state. */
  int standby;
  unsigned index, cursor;
  LuaContext context;
  LuaScheduledTask *active;  /* task that will return to this context */
  LuaScheduledTask *outgoing;  /* predecessor awaiting context publication */
  NativeStackContext collector_context;  /* this carrier's OS stack bounds */
  LuaScheduledTask *reserved;  /* atomic; unrelated work must not enter C here */
  pthread_cond_t changed;
  LuaCarrier *idle_next;  /* scheduler mutex; unselected sleepers only */
  LuaCarrier **idle_link;
};

enum {
  LUA_SCHEDULER_IDLE_STACKS = 64,
  LUA_CARRIER_SMALL = 8,
  LUA_CARRIER_BLOCK = 32,
  LUA_DEFAULT_THREAD_LIMIT = 10000
};

struct LuaScheduler {
  global_State *global;
  LuaSchedulerConfig config;
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  pthread_cond_t reentry_changed;
  pthread_mutex_t native_mutex;
  LuaWaitQueue native_waiters;
  uint64_t native;  /* atomic capacity, permit count and queue bit */
  unsigned native_notices, native_peak;
  LuaExecutionSlot *slots;
  LuaCarrier **carriers;  /* stable blocks, published with the live prefix */
  LuaCarrier *retiring;  /* scheduler mutex; removed from dispatch until joined */
  unsigned carrier_limit;  /* atomic target in [slots + 1, config.carriers] */
  int joining;
  LuaCarrier *idle, *standby;  /* scheduler mutex; ordinary and reserve sleepers */
  LuaCarrier *slot_watcher;  /* scheduler mutex; at most one timed sleeper */
  LuaScheduledTask *tasks;  /* host and joined records, scheduler mutex */
  LuaFiberStack idle_stacks[LUA_SCHEDULER_IDLE_STACKS];
  unsigned idle_stack_count;  /* scheduler mutex */
  unsigned ready_slots;  /* atomic count of slots with runnable credits */
  unsigned recalling;  /* scheduler mutex owner inspecting a slot's task */
  unsigned waking;  /* a local publisher has committed to checking sleepers */
  unsigned spinning;  /* one regular carrier polling after a host batch */
  unsigned native_runnable;  /* atomic; queued work awaiting native admission */
  unsigned pending_ready;  /* atomic notifications awaiting context publication */
  unsigned searching;  /* atomic carriers in the final dispatch check or asleep */
  unsigned reentry_waiting;  /* atomic native-return/callback progress request */
  unsigned external_yields;  /* atomic fairness request from provider threads */
  unsigned handoff_epoch;  /* atomic; peer dispatch while a provider yields */
  unsigned completion_waiters;  /* atomic; host wait registration */
  pthread_mutex_t stack_mutex;  /* cold mapping and surplus records only */
  LuaStackReserve stack_reserve;  /* stack_mutex, detached mapping misses */
  LuaScheduledTask *spare;
  unsigned spare_count;
  unsigned created;  /* atomic; contiguous published carrier prefix */
  unsigned initialized_carriers;  /* creation owner; records are retained */
  unsigned next_home;
  int creating;  /* scheduler mutex; one carrier creation in flight */
  unsigned gc_active;  /* scheduler mutex; leave capacity for a phase driver */
  int closed, stopping, ready;
  int vm_owned;  /* installed lazily by the shared runtime */
  void (*completed)(void *);
  void *completion_context;
  LuaExecution *minor_driver;  /* atomic; driver still using its first slice */
  LuaScheduledTask *cli_failure;  /* atomic; first CLI task to fail */
  uint64_t callbacks;  /* atomic, low word active, high word admission closed */
  unsigned callbacks_peak;
  unsigned local_spawn_limit, shared_spawn_limit, idle_stack_limit;
  int batch_stacks;
  LuaCarrier *spawn_watcher;  /* scheduler mutex; one idle reserve timer */
  unsigned sleeping;  /* scheduler mutex; carriers linked as idle */
  int spawn_observed;  /* atomic; idle reserves need a callback completion wake */
  struct timespec spawn_deadline;  /* scheduler mutex; zero until quiescent */
};

l_sinline unsigned luaSC_callbacks (const LuaScheduler *s) {
  return cast_uint(__atomic_load_n(&s->callbacks, __ATOMIC_SEQ_CST));
}

l_sinline unsigned luaSC_runnable (const LuaScheduler *s) {
  unsigned n = 0;
  for (unsigned i = 0; i < s->config.slots; i++) {
    n += __atomic_load_n(&s->slots[i].runnable, __ATOMIC_ACQUIRE);
    n += __atomic_load_n(&s->slots[i].successor, __ATOMIC_RELAXED) != NULL;
  }
  return n;
}

l_sinline uint64_t luaSC_submitted (const LuaScheduler *s) {
  uint64_t n = 0;
  for (unsigned i = 0; i < s->config.slots; i++)
    n += __atomic_load_n(&s->slots[i].submitted, __ATOMIC_SEQ_CST);
  return n;
}

/* A parent on a later slot can publish into a slot already scanned and
** then retire. Verify the publication generation around an empty scan
** before permitting drain or destruction. Nonempty statistics are samples. */
l_sinline uint64_t luaSC_spawns (const LuaScheduler *s) {
  uint64_t before, n;
  do {
    before = luaSC_submitted(s);
    n = 0;
    for (unsigned i = 0; i < s->config.slots; i++)
      n += __atomic_load_n(&s->slots[i].detached, __ATOMIC_SEQ_CST);
  } while (n == 0 && before != luaSC_submitted(s));
  return n;
}

l_sinline int luaSC_complete (const LuaScheduledTask *task) {
  return __atomic_load_n(&task->complete, __ATOMIC_SEQ_CST);
}

l_sinline unsigned luaSC_workercount (const LuaScheduler *s) {
  return __atomic_load_n(&s->created, __ATOMIC_ACQUIRE);
}

/* Subdivide only the first block. Small engines pay for fewer records
** without multiplying the directory size at the default worker limit. */
l_sinline unsigned luaSC_blockindex (unsigned index) {
  if (index < LUA_CARRIER_BLOCK) return index / LUA_CARRIER_SMALL;
  return index / LUA_CARRIER_BLOCK + LUA_CARRIER_BLOCK / LUA_CARRIER_SMALL - 1;
}

l_sinline LuaCarrier *luaSC_carrier (const LuaScheduler *s, unsigned index) {
  unsigned offset = index < LUA_CARRIER_BLOCK ? index % LUA_CARRIER_SMALL
                                              : index % LUA_CARRIER_BLOCK;
  return &s->carriers[luaSC_blockindex(index)][offset];
}

l_sinline unsigned luaSC_carrierlimit (const LuaScheduler *s) {
  return __atomic_load_n(&s->carrier_limit, __ATOMIC_ACQUIRE);
}

/* The carrier limit covers slots + native_limit. Records are initially
** allocated and started on demand after the initial workers. The VM, engine and task
** records outlive every entered call. Init and destroy are host operations.
** Managed callers can submit detached work to their own engine. Native calls
** keep their physical stack; queued tasks never own a carrier. */
LUAI_FUNC int luaSC_init (lua_State *, LuaScheduler *, const LuaSchedulerConfig *);
LUAI_FUNC unsigned luaSC_threadlimit (void);
LUAI_FUNC int luaSC_setthreadlimit (unsigned);
LUAI_FUNC int luaSC_setcarrierlimit (LuaScheduler *, unsigned, int);
LUAI_FUNC unsigned luaSC_nativeactive (const LuaScheduler *);
LUAI_FUNC void luaSC_entermanaged (LuaExecution *);
LUAI_FUNC void luaSC_leavemanaged (LuaExecution *);
LUAI_FUNC void luaSC_releaseslot (LuaScheduledTask *);
LUAI_FUNC void luaSC_enternative (LuaScheduledTask *, lua_State *);
LUAI_FUNC void luaSC_endnative (LuaScheduledTask *, lua_State *);
LUAI_FUNC void luaSC_restorenative (LuaExecution *);
/* Reuse held capacity or reclaim the task's previous slot without waiting. */
LUAI_FUNC int luaSC_trymanaged (LuaExecution *);
/* Caller owns world.mutex and has volunteered to complete a new minor. */
LUAI_FUNC void luaSC_leadminor (lua_State *L);
LUAI_FUNC void luaSC_writeconflict (lua_State *L, const void *cell);
LUAI_FUNC int luaSC_submit (LuaScheduler *, LuaScheduledTask *, lua_State *, int);
typedef struct LuaWorker {
  LuaScheduledTask task;  /* first, for dispatch and completion */
  lua_State *thread;
  struct LuaJoin *join;
} LuaWorker;

/* Prebuilt workers take no arguments and return one completion marker.
** The caller roots their stacks and zeroed records through collection. */
LUAI_FUNC void luaSC_runworkers (lua_State *, LuaScheduler *, LuaWorker *,
                                  unsigned, void *);
LUAI_FUNC void *luaSC_workerdata (lua_State *, unsigned *);
LUAI_FUNC void luaSC_workerselfclose (lua_State *);
LUAI_FUNC int luaSC_tryspawn (lua_State *, int, int);
LUAI_FUNC void luaSC_afterspawn (lua_State *);
LUAI_FUNC int luaSC_spawn (lua_State *, LuaScheduler *, lua_State *, int, int);
LUAI_FUNC void luaSC_drainspawned (LuaScheduler *);
/* Completion is acknowledged only after the final outgoing context is saved.
** Waiting doesn't join an opaque native activation or discard its outcome. */
LUAI_FUNC void luaSC_wait (LuaScheduledTask *);
LUAI_FUNC void luaSC_waituntil (LuaScheduledTask *, const struct timespec *);
/* A NULL receiver discards the outcome directly. */
LUAI_FUNC int luaSC_collect (lua_State *, LuaScheduledTask *, int *, int *);
LUAI_FUNC int luaSC_shutdown (LuaScheduler *);
typedef struct LuaCallbackOutcome {
  int lua_status, exhausted, stopped;
} LuaCallbackOutcome;
/* Synchronous registered callbacks share the engine's managed slots. Foreign
** entries have a separate bounded admission count; their provider owns the
** physical thread. Nested attached calls retain the enclosing task identity.
** Registration and provider acknowledgment still use luaCB's lifetime rules. */
LUAI_FUNC void luaSC_callbackhome (LuaExecution *execution, LuaCallbackEntry *entry);
LUAI_FUNC int luaSC_callback (LuaScheduler *, LuaCallback *,
  void (*)(lua_State *, void *), void *, char *, size_t, LuaCallbackOutcome *);
/* Requires collected outcomes and no concurrent host calls. */
LUAI_FUNC int luaSC_destroy (lua_State *, LuaScheduler *);
/* An admitted mutator, world.mutex, or quiescence retains the engine. */
LUAI_FUNC void luaSC_notifygc (global_State *);
LUAI_FUNC void luaSC_worldresumed (global_State *);
/* Wake consecutive waiters belonging to one engine under the predicate lock.
** Return the first waiter belonging to a different owner. */
LUAI_FUNC LuaWaiter *luaSC_wakewaiters (LuaWaiter *, int);
/* Under exclusive channel admission, provide the transport mutex,
** empty list head, optional FIFO and transfer. A successful offer
** requires in-place withdrawal followed by exactly one park. */
LUAI_FUNC LuaTaskRoot *luaSC_offerchannel (lua_State *, LuaExecution *,
                                           LuaStopWait *);
LUAI_FUNC void luaSC_parkoffer (LuaExecution *);
LUAI_FUNC void luaSC_yieldbatch (lua_State *L);
LUAI_FUNC void luaSC_flushwakes (lua_State *L);
LUAI_FUNC void luaSC_wakechannel (lua_State *, LuaWaiter *);
LUAI_FUNC void luaSC_collectidle (LuaCarrier *, LuaExecutionSlot *);

#endif
