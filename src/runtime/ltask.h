/* Private scheduled-coroutine ownership. See Copyright Notice in lua.h */
#ifndef ltask_h
#define ltask_h

#include "lstate.h"

struct global_State;
enum { LUA_TK_PENDING = -1, LUA_TK_INVALID = -2,
       LUA_TK_COLLECTED = -3, LUA_TK_STACK = -4, LUA_TK_STOPPED = -5 };
enum { LUA_TASK_UNUSED, LUA_TASK_ADMITTED, LUA_TASK_RUNNING, LUA_TASK_RETURNED,
       LUA_TASK_FINISHING,
       LUA_TASK_FINISHED, LUA_TASK_COLLECTING, LUA_TASK_COLLECTED };

typedef struct LuaNurseryTrace {
  GCObject *gray;
  Table *table;  /* partially scanned table, under the task's gate */
  size_t offset;
} LuaNurseryTrace;

#ifndef LUA_TASK_FINALIZER_HINT
#define LUA_TASK_FINALIZER_HINT 1
#endif
_Static_assert(LUA_TASK_FINALIZER_HINT == 0 || LUA_TASK_FINALIZER_HINT == 1,
               "task finalizer hint must be 0 or 1");

/* This state belongs to one admission, including all of its yields.
** The stack gate protects the nursery and its outgoing roots. */
typedef struct LuaTaskHeap {
  GCObject *objects;
  GCObject *finalizers;
  struct LuaAllocPage *page_list;
  TString *last_string;  /* weak, cleared by local collection */
  uintptr_t *roots;  /* dense outgoing roots for shared snapshots */
  unsigned root_count;
  unsigned root_capacity;
  size_t nursery_bytes;
  size_t live_bytes;
  unsigned nursery_limit;
  unsigned finalizing_bytes;  /* young survivors retained for finalization */
  uint16_t *root_index;  /* hash slots contain dense indices plus one */
  GCObject *old_objects;  /* first survivor in objects */
  GCObject *remembered;  /* young targets, terminated by the owning thread */
  size_t old_bytes;
  unsigned minor_budget;
  unsigned unpaged_bytes;  /* headers and inline payload on objects */
  struct LuaAllocPage *young_pages;
  size_t page_bytes;
  struct LuaAllocPage *spare;  /* raw backing borrowed during a callback */
  LuaNurseryTrace trace;
#if LUA_TASK_FINALIZER_HINT
  Table *finalizing_meta;  /* borrowed from the root directory */
  uint64_t finalizing_layout;
#endif
} LuaTaskHeap;

typedef struct LuaTaskRoot {
  struct LuaTaskRoot *next;
  struct LuaTaskRoot **link;
  struct LuaTaskRoot *seal_next;  /* pending full-GC requests, world.mutex */
  struct LuaTaskRoot **seal_link;
  struct global_State *global;
  lua_State *thread;
  LuaExecution *execution;
  LuaWaiter *waiters;
  LuaStopWait *stop_wait;  /* control lock, retained through every borrow */
  LuaStopWait *offered;  /* atomic detached wait until a stop takes control */
  int phase;
  int status;
  int results;
  lu_byte reusable;  /* success with no externally observable coroutine */
  lu_byte detached;  /* runtime-owned Lua invocation */
  lu_byte managed_pipe;  /* io.popen ownership inherited by joined workers */
  lu_byte joined;  /* scoped worker, owned by a waiting caller */
  lu_byte cli_group;  /* belongs to the active CLI tasks.run call */
  lu_byte managed_shell;  /* os.execute ownership inherited by joined workers */
  lu_byte shard;  /* fixed at admission even when a detached task migrates */
  lu_byte callback;  /* synchronous provider invocation */
  unsigned cleanup_cancelled;  /* world mutex; scoped cancellation flags */
  int stop_requested;  /* atomic, sticky until the record is retired */
  int stop_delivered;  /* atomic diagnostic, not completion acknowledgment */
  int shutdown_notified;  /* one notice for the current stop_wait */
  unsigned nursery_start;  /* allocation interval for small live sets */
  /* Scheduled tasks keep these across yields. A host nursery belongs to
  ** one resume and has no execution, waiters or stop requests. */
  LuaTaskHeap heap;
  uintptr_t roots[LUA_TASK_INLINE_ROOTS];
  uint16_t root_index[2 * LUA_TASK_INLINE_ROOTS];
  struct LuaAllocPage *pages[LUA_ALLOC_BINS + LUA_ALLOC_USERDATA_BINS];
} LuaTaskRoot;

/* Host waiters share world.changed. Callbacks and detached tasks have
** no host waiters. Their home shard owns admission, state and retirement. */
l_sinline pthread_mutex_t *luaTK_control (global_State *g, const LuaTaskRoot *task) {
  return task->detached || task->callback
    ? &g->task_shards[task->shard].mutex : &g->world.mutex;
}

/* A global scan holds world.mutex first, then all shards in index order.
** This also covers transfers between task roots and participant pins. */
LUAI_FUNC void luaTK_lockroots (global_State *g);
LUAI_FUNC void luaTK_unlockroots (global_State *g);

#define luaTK_eachroot(g,t) luaTK_walkroots(g,t,0)
#define luaTK_eachheap(g,t) luaTK_walkroots(g,t,1)
#define luaTK_walkroots(g,t,hosts) \
  for (unsigned shard_ = 0; shard_ <= LUA_TASK_SHARDS + (hosts); shard_++) \
    for ((t) = shard_ < LUA_TASK_SHARDS ? (g)->task_shards[shard_].head : \
               shard_ == LUA_TASK_SHARDS ? (g)->tasks : (g)->host_nurseries; \
         (t) != NULL; (t) = (t)->next)

#define LUA_TASK_NURSERY_START (128u * 1024)
LUAI_FUNC void luaTK_openhostheap (lua_State *L, unsigned interval);
LUAI_FUNC void luaTK_endhostheap (lua_State *L, int status);

enum {
  LUA_TASK_CLEANUP_REQUESTED = 1,
  LUA_TASK_CLEANUP_WAIT_CANCELLED = 2
};

/* The caller waits for these tasks even after a failure. Only direct CLI
** jobs publish failures to the group controller. */
l_sinline int luaTK_scoped (const LuaTaskRoot *task) {
  return task->cli_group || task->joined;
}

l_sinline int luaTK_hasstops (lua_State *L) {
  return __atomic_load_n(&G(L)->task_stops, __ATOMIC_ACQUIRE) != 0;
}

/* Probe without delivering. The caller owns the current admission. */
l_sinline LuaTaskRoot *luaTK_pendingon (lua_State *L, LuaExecution *execution) {
  LuaTaskRoot *task;
  if (execution == NULL || L->errorJmp == NULL ||
      L->errorJmp != execution->protected) return NULL;
  task = __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE);
  if (task == NULL || task->global != G(L) ||
      !__atomic_load_n(&task->stop_requested, __ATOMIC_ACQUIRE)) return NULL;
  return task;
}

l_sinline LuaTaskRoot *luaTK_pendingstop (lua_State *L) {
  return luaTK_hasstops(L) ? luaTK_pendingon(L, luaX_execution(L)) : NULL;
}

/* The record and execution are initially zeroed and outlive all entered calls,
** including collection. Immutable global/thread/execution pointers remain as
** identities after collection. The task control lock protects the phase,
** outcome, list links and waiters.
** Admission uses a fresh/yielded child owned by the embedding caller. The VM
** outlives every operation, and the caller retains a Lua root until admission.
** No allocation or function/result copying is needed. */
LUAI_FUNC int luaTK_readmit (lua_State *parent, lua_State *, int nargs,
                             LuaTaskRoot *, LuaExecution *);
LUAI_FUNC int luaTK_admit (lua_State *L, int nargs, LuaTaskRoot *task,
                           LuaExecution *execution);
/* Retract an admission whose driver has never been published. */
LUAI_FUNC void luaTK_unadmit (LuaTaskRoot *task);
/* A registered foreign callback participates in the same cancellation/root
** registry, without owning the callback coroutine's resume/close interface.
** Begin under state ownership inside its protected invocation. End after the
** protected boundary has returned and every wait/notice borrow has retired. */
LUAI_FUNC void luaTK_begincallback (lua_State *, LuaTaskRoot *, LuaExecution *);
LUAI_FUNC void luaTK_endcallback (lua_State *, LuaTaskRoot *, int status);
/* Only the task's quiescent driver may resume/finish. Negative results describe
** admission, never a Lua error on the protected target. Raw embedding API
** sequences still require owner serialization. */
LUAI_FUNC int luaTK_resume (LuaTaskRoot *task, int nargs, int *results);
/* Finishing a yield is invalid. Uncaught errors close the coroutine first,
** preserving the resulting error object/status. Outputs become its outcome. */
LUAI_FUNC int luaTK_finish (LuaTaskRoot *task, int *status, int *results);
/* One collector transfers the outcome or discards it when L is NULL.
** Receiver stack-growth failure preserves the outcome. PENDING does not wait
** for completion or another collector. After success no Lua state pointer
** retained by this record may be dereferenced. */
LUAI_FUNC int luaTK_collect (lua_State *L, LuaTaskRoot *task,
                             int *status, int *results);
/* Wait outside state gates, releasing managed capacity until completion or a
** collector changes the outcome. A task cannot await its own execution.
** The receiver remains rooted by its caller throughout the entered call.
** Owned Lua waits deliver after retirement. A quiescent admitted driver instead
** receives LUA_TK_STOPPED, with outputs and the target outcome unchanged. */
LUAI_FUNC int luaTK_await (lua_State *L, LuaTaskRoot *task,
                           int *status, int *results);
/* Private feasibility boundary. Publish a record to requesters only after
** successful admission. Scoped tasks can also cancel waits during cleanup.
** Repeated requests are idempotent. No state gate, allocation or native join.
** Owned registered waits are notified; this never acknowledges native completion. */
LUAI_FUNC int luaTK_requeststop (LuaTaskRoot *task);
LUAI_FUNC void luaTK_cancelledwait (lua_State *L);
/* Private, irreversible VM task-admission gate. Requests stop for every
** admitted/running task, then notifies owned waits without retaining the world
** mutex across resource locks. No state gate, allocation, task join, or result
** discard. PENDING means task roots still exist, including finished outcomes;
** OK means all admitted outcomes have been collected. Repeated/concurrent
** callers may cooperate on notices. Neither result joins other entered calls:
** the VM and task records must still outlive every operation using them. */
LUAI_FUNC int luaTK_shutdown (struct global_State *global);
LUAI_FUNC int luaTK_admissionclosed (struct global_State *global);
/* State ownership and the current protected execution boundary are required.
** Delivery uses a fixed error, bypassing message handlers. Finishing/close
** cleanup is exempt. Other VMs entered by a native caller remain opaque work.
** Unprotected sibling calls defer delivery until a protected boundary is owned.
** Never call this while resource bookkeeping still needs retirement. */
LUAI_FUNC void luaTK_checkstop (lua_State *L);
LUAI_FUNC void luaTK_deliverstop (lua_State *L);
/* The wait has already established eligibility; all its leases are retired. */
LUAI_FUNC l_noret luaTK_throwstop (lua_State *L);

#endif
