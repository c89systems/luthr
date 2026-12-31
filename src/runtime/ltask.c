/* Persistent scheduled-coroutine roots and admission. See lua.h for license. */
#define ltask_c
#define LUA_CORE
#include "lprefix.h"

#include <stdlib.h>
#include "lapi.h"
#include "ldebug.h"
#include "ldo.h"
#include "lgc.h"
#include "lroots.h"
#include "lscheduler.h"
#include "ltask.h"
#include "lprocess.h"

void luaTK_lockroots (global_State *g) {
  for (unsigned i = 0; i < LUA_TASK_SHARDS; i++)
    luaX_checksync(pthread_mutex_lock(&g->task_shards[i].mutex));
}

void luaTK_unlockroots (global_State *g) {
  for (unsigned i = LUA_TASK_SHARDS; i > 0; i--)
    luaX_checksync(pthread_mutex_unlock(&g->task_shards[i - 1].mutex));
}

static void notifywait (LuaWorld *world, LuaStopWait *wait) {
  if (wait == NULL) return;
  luaQ_interrupt(wait);
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  lua_assert(__atomic_load_n(&wait->observers, __ATOMIC_RELAXED) != 0);
  if (__atomic_sub_fetch(&wait->observers, 1, __ATOMIC_RELEASE) == 0)
    luaQ_wake(&world->changed, &world->waiters);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  /* No access to wait after its final borrow is published. */
}

static void linkroot (lua_State *L, LuaTaskRoot *task, LuaTaskRoot **head) {
  task->global = G(L);
  task->thread = L;
  task->link = head;
  task->next = *task->link;
  if (task->next != NULL) task->next->link = &task->next;
  *task->link = task;
}

static void registertask (lua_State *L, LuaTaskRoot *task,
                          LuaExecution *execution, int phase) {
  task->execution = execution;
  task->phase = phase;
  task->offered = NULL;
  linkroot(L, task, task->detached || task->callback
    ? &G(L)->task_shards[task->shard].head : &G(L)->tasks);
}

/* The control lock serializes requests with retirement. Publish the task's
** flag before making the request visible to the no-request check. */
static void requeststop (LuaTaskRoot *task) {
  if (!__atomic_load_n(&task->stop_requested, __ATOMIC_RELAXED)) {
    __atomic_store_n(&task->stop_requested, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&task->global->task_stops, 1, __ATOMIC_RELEASE);
  }
}

static void retirestop (LuaTaskRoot *task) {
  if (__atomic_load_n(&task->stop_requested, __ATOMIC_RELAXED))
    __atomic_fetch_sub(&task->global->task_stops, 1, __ATOMIC_RELEASE);
}

static void unlinkroot (LuaTaskRoot *task) {
  *task->link = task->next;
  if (task->next != NULL) task->next->link = task->link;
  task->next = NULL;
  task->link = NULL;
}

static void unregistertask (LuaTaskRoot *task) {
  unlinkroot(task);
  task->phase = LUA_TASK_COLLECTED;
  __atomic_store_n(&task->execution->task, NULL, __ATOMIC_RELEASE);
}

static void beginheap (lua_State *L, LuaTaskRoot *task, unsigned interval) {
  lua_assert(L->task_nursery == LUA_NURSERY_INACTIVE);
  task->nursery_start = interval;
  task->heap = (LuaTaskHeap){.roots = task->roots,
                             .root_capacity = LUA_TASK_INLINE_ROOTS,
                             .remembered = obj2gco(L),
                             .root_index = task->root_index};
  __atomic_store_n(&L->task_owner, task, __ATOMIC_RELAXED);
  L->task_nursery = LUA_NURSERY_OPEN;
}

void luaTK_begincallback (lua_State *L, LuaTaskRoot *task,
                          LuaExecution *execution) {
  pthread_mutex_t *control;
  task->callback = 1;
  control = luaTK_control(G(L), task);
  lua_assert(task->phase == LUA_TASK_UNUSED && execution == luaQ_current() &&
    L->errorJmp != NULL && L->errorJmp == execution->protected);
  luaX_checksync(pthread_mutex_lock(control));
  lua_assert(__atomic_load_n(&execution->task, __ATOMIC_RELAXED) == NULL);
  __atomic_store_n(&execution->task, task, __ATOMIC_RELEASE);
  registertask(L, task, execution, LUA_TASK_RUNNING);
  beginheap(L, task, LUA_TASK_NURSERY_START);
  luaM_borrowprivate(L);
  /* An entry admitted by the scheduler before shutdown can reach this
  ** protected boundary after the admission gate closes. It must still unwind
  ** through its own carrier, with a live cancellation/root record. */
  if (G(L)->task_admission_closed) requeststop(task);
  luaX_checksync(pthread_mutex_unlock(control));
}

int luaTK_requeststop (LuaTaskRoot *task) {
  LuaWorld *world;
  LuaStopWait *wait = NULL;
  int running, cleanup;
  int status = LUA_TK_INVALID;
  if (task->global == NULL) return status;
  world = &task->global->world;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  if (task->detached || task->callback)
    luaX_checksync(pthread_mutex_lock(luaTK_control(task->global, task)));
  running = task->phase == LUA_TASK_ADMITTED || task->phase == LUA_TASK_RUNNING;
  cleanup = luaTK_scoped(task) && (running || task->phase == LUA_TASK_RETURNED ||
                                   task->phase == LUA_TASK_FINISHING);
  if (running || cleanup) {
    luaQ_closeoffer(task);
    if (running) requeststop(task);
    if (cleanup) task->cleanup_cancelled |= LUA_TASK_CLEANUP_REQUESTED;
#if defined(LUA_USE_POSIX)
    if (cleanup && task->managed_shell) luaPR_stopowner(task);
#endif
    if (task->stop_wait != NULL && (!task->stop_wait->close_only || cleanup))
      wait = task->stop_wait;
    if (wait != NULL) __atomic_fetch_add(&wait->observers, 1, __ATOMIC_RELAXED);
    status = LUA_OK;
  }
  if (task->detached || task->callback)
    luaX_checksync(pthread_mutex_unlock(luaTK_control(task->global, task)));
  if (status == LUA_OK && wait == NULL) luaSC_worldresumed(task->global);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  notifywait(world, wait);
  return status;
}

/* The channel rechecked its state and is about to report cancellation. */
void luaTK_cancelledwait (lua_State *L) {
  LuaExecution *execution = luaQ_current();
  LuaTaskRoot *task = execution == NULL ? NULL :
    __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE);
  LuaWorld *world = &G(L)->world;
  if (task == NULL || task->global != G(L) || !luaTK_scoped(task)) return;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  if (task->phase == LUA_TASK_FINISHING &&
      (task->cleanup_cancelled & LUA_TASK_CLEANUP_REQUESTED))
    task->cleanup_cancelled |= LUA_TASK_CLEANUP_WAIT_CANCELLED;
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
}

int luaTK_admissionclosed (global_State *global) {
  LuaWorld *world = &global->world;
  int closed;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  closed = global->task_admission_closed;
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  return closed;
}

int luaTK_shutdown (global_State *global) {
  LuaWorld *world = &global->world;
  LuaTaskRoot *task;
  LuaStopWait *waits = NULL;
  LuaStopWait **tail = &waits;
  int status;
  int closing;
  luaX_checksync(pthread_mutex_lock(&world->mutex));
  closing = __atomic_load_n(&global->task_vm_closing, __ATOMIC_ACQUIRE);
  luaTK_lockroots(global);
  global->task_admission_closed = 1;
  luaX_checksync(pthread_cond_broadcast(&world->changed));
#if defined(LUA_USE_POSIX)
  luaPR_stop(global);
#endif
  luaTK_eachroot(global, task) {
    LuaStopWait *wait;
    luaQ_closeoffer(task);
    wait = task->stop_wait;
    if (task->phase == LUA_TASK_ADMITTED || task->phase == LUA_TASK_RUNNING)
      requeststop(task);
    if (!task->shutdown_notified && wait != NULL &&
        (!wait->close_only || closing)) {
      task->shutdown_notified = 1;
      __atomic_fetch_add(&wait->observers, 1, __ATOMIC_RELAXED);
      *tail = wait;
      tail = &wait->shutdown_next;
    }
  }
  luaTK_unlockroots(global);
  *tail = NULL;
  luaSC_worldresumed(global);
  if (waits != NULL) {
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
    /* Observer borrows retain these stack records across task collection. */
    do {
      LuaStopWait *wait = waits;
      waits = wait->shutdown_next;
      notifywait(world, wait);
    } while (waits != NULL);
    luaX_checksync(pthread_mutex_lock(&world->mutex));
  }
  status = global->tasks == NULL ? LUA_OK : LUA_TK_PENDING;
  luaTK_lockroots(global);
  for (unsigned i = 0; i < LUA_TASK_SHARDS; i++)
    if (global->task_shards[i].head != NULL) status = LUA_TK_PENDING;
  luaTK_unlockroots(global);
  luaX_checksync(pthread_mutex_unlock(&world->mutex));
  return status;
}

void luaTK_throwstop (lua_State *L) {
  LuaExecution *execution = luaX_execution(L);
  LuaTaskRoot *task = __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE);
  lua_assert(L->errorJmp != NULL && L->errorJmp == execution->protected);
  lua_assert(task != NULL && task->global == G(L));
  lua_assert(L->top.p < L->stack_last.p + EXTRA_STACK);
  __atomic_store_n(&task->stop_delivered, 1, __ATOMIC_RELEASE);
  setsvalue2s(L, L->top.p, G(L)->stoperrmsg);
  L->top.p++;
  luaD_throw(L, LUA_ERRRUN);
}

void __attribute__((noinline)) luaTK_deliverstop (lua_State *L) {
  LuaTaskRoot *task = luaTK_pendingon(L, luaX_execution(L));
  int deliver;
  if (task == NULL) return;
  luaX_checksync(pthread_mutex_lock(luaTK_control(task->global, task)));
  deliver = __atomic_load_n(&task->stop_requested, __ATOMIC_ACQUIRE) &&
            task->phase == LUA_TASK_RUNNING && L->close_active == 0;
  luaX_checksync(pthread_mutex_unlock(luaTK_control(task->global, task)));
  if (deliver) luaTK_throwstop(L);
}

void luaTK_checkstop (lua_State *L) {
  if (l_unlikely(luaTK_hasstops(L))) luaTK_deliverstop(L);
}

static int driver (LuaTaskRoot *task) {
  LuaExecution *execution = luaQ_current();
  return execution == task->execution && execution != NULL &&
         __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE) == task &&
         execution->managed_depth == 0 && execution->native_depth == 0 &&
         execution->protected == NULL && execution->trusted == NULL &&
         luaE_getnativestackcontext()->coroutine_scopes == NULL;
}

static int driverstopped (lua_State *L) {
  LuaExecution *execution = luaQ_current();
  LuaTaskRoot *task;
  int stopped;
  if (execution == NULL) return 0;
  task = __atomic_load_n(&execution->task, __ATOMIC_ACQUIRE);
  if (task == NULL || task->global != G(L) || task->thread != L || !driver(task))
    return 0;
  luaX_checksync(pthread_mutex_lock(luaTK_control(task->global, task)));
  stopped = task->phase == LUA_TASK_ADMITTED &&
            __atomic_load_n(&task->stop_requested, __ATOMIC_ACQUIRE);
  luaX_checksync(pthread_mutex_unlock(luaTK_control(task->global, task)));
  return stopped;
}

/* Check the resume frame while we own the stack, before a worker can run.
** A yielded frame retains its locals and any pending close handlers. */
static int resumable (lua_State *L, int nargs) {
  StkId first = L->ci->func.p + 1;
  if (nargs < 0) return 0;
  if (L->status == LUA_YIELD)
    return L->top.p - first >= nargs && L->tbclist.p < L->top.p - nargs;
  return L->status == LUA_OK && L->ci == &L->base_ci &&
         L->top.p - first - 1 == nargs && L->tbclist.p < first &&
         ttisfunction(s2v(first));
}

/* A private cached child already has its gate reserved. The spawning
** parent supplies participation and barriers until the new root is live. */
static int admit (lua_State *L, int nargs, LuaTaskRoot *task,
                  LuaExecution *execution, lua_State *parent) {
  pthread_mutex_t *control = luaTK_control(G(L), task);
  int status = LUA_TK_INVALID;
  if (task->phase != LUA_TASK_UNUSED || execution == NULL ||
      execution->managed_depth != 0 || execution->native_depth != 0 ||
      execution->pin_depth != 0 ||
      execution->protected != NULL || execution->trusted != NULL)
    return status;
  if (parent == NULL) lua_lock(L);
  luaX_checksync(pthread_mutex_lock(control));
  if (!G(L)->task_admission_closed &&
      L != mainthread(G(L)) && L->task_owner == NULL &&
      L->callback_owner == NULL &&
      __atomic_load_n(&L->operation, __ATOMIC_ACQUIRE) == NULL &&
      __atomic_load_n(&L->owned_operations, __ATOMIC_ACQUIRE) == 0 &&
      L->resume_active == 0 && L->close_active == 0 &&
      resumable(L, nargs)) {
    LuaTaskRoot *expected = NULL;
    if (!__atomic_compare_exchange_n(&execution->task, &expected, task, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      luaX_checksync(pthread_mutex_unlock(control));
      if (parent == NULL) lua_unlock(L);
      return LUA_TK_INVALID;
    }
    /* Initial root discovery can precede this admission while the mark
    ** handshake still prevents stack snapshots. The caller can drop its
    ** stack reference as soon as this root is published. */
    luaC_traceobject(parent != NULL ? parent : L, obj2gco(L));
    task->cli_group = !task->detached && !task->joined && G(L)->cli_group_active;
    if (!task->joined)
      task->managed_shell = task->cli_group || task->managed_pipe;
    /* Detached work is permanently bound to its scheduler driver,
    ** including the intervals between voluntary Lua yields. */
    registertask(L, task, execution,
                 task->detached ? LUA_TASK_RUNNING : LUA_TASK_ADMITTED);
    if (L->host_cache) luaE_returnhostpages(L);
    beginheap(L, task, LUA_TASK_NURSERY_START);
    status = LUA_OK;
  }
  luaX_checksync(pthread_mutex_unlock(control));
  if (parent == NULL) lua_unlock(L);
  return status;
}

int luaTK_admit (lua_State *L, int nargs, LuaTaskRoot *task,
                 LuaExecution *execution) {
  return admit(L, nargs, task, execution, NULL);
}

int luaTK_readmit (lua_State *parent, lua_State *L, int nargs,
                   LuaTaskRoot *task, LuaExecution *execution) {
  lua_assert(task->detached && L->private_spawn && G(parent) == G(L));
  return admit(L, nargs, task, execution, parent);
}

static void releaseowner (lua_State *thread) {
  lua_assert(thread->task_nursery == LUA_NURSERY_INACTIVE &&
             thread->task_owner->heap.objects == NULL &&
             thread->task_owner->heap.page_list == NULL &&
             thread->task_owner->heap.root_count == 0 &&
             thread->task_owner->heap.root_capacity == LUA_TASK_INLINE_ROOTS &&
             thread->task_mark_scan == 0 && !thread->task_nursery_pending);
  __atomic_store_n(&thread->task_owner, NULL, __ATOMIC_RELEASE);
}

/* Register a private heap only on a managed userdata refill or after
** table allocation has warranted a host's explicit minor step. */
void luaTK_openhostheap (lua_State *L, unsigned interval) {
  global_State *g = G(L);
  LuaTaskRoot *task;
  if (L->host_cache || L->callback_owner || L->resume_with_parent ||
      __atomic_load_n(&L->operation, __ATOMIC_ACQUIRE) ||
      L->close_active || L->reclaiming || L->stack_peer || luaC_ingc(L) ||
      L->policy || gethookmask(L) || !gcrunning(g) || luaW_iscollector(L) ||
      luaQ_current() != NULL || L->errorJmp == NULL) return;
  task = luaM_tryalloc(L, sizeof(*task));
  if (task == NULL) return;
  if (L->task_owner != NULL) {
    luaM_free(L, task);
    return;
  }
  *task = (LuaTaskRoot){0};
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  linkroot(L, task, &g->host_nurseries);
  beginheap(L, task, interval);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  luaC_traceobject(L, obj2gco(L));
}

static void endheap (lua_State *L, int status) {
  if (luaC_hastaskheap(L)) {
    if (status == LUA_OK) luaC_endtask(L);
    else luaC_sealtask(L);
  }
}

void luaTK_endhostheap (lua_State *L, int status) {
  global_State *g = G(L);
  LuaTaskRoot *task = L->task_owner;
  endheap(L, status);
  luaC_freetaskroots(L);
  luaX_checksync(pthread_mutex_lock(&g->world.mutex));
  luaC_retireseal(L);
  releaseowner(L);
  unlinkroot(task);
  luaX_checksync(pthread_mutex_unlock(&g->world.mutex));
  luaM_free(L, task);
}

/* The provider owns the stack until the protected call has restored
** its original top. Retire the nursery before the stack gate is released.
** Seal requests are linked under the root shard, retired under world. */
void luaTK_endcallback (lua_State *L, LuaTaskRoot *task, int status) {
  pthread_mutex_t *control = luaTK_control(G(L), task);
  lua_assert(task->callback && task->thread == L && L->task_owner == task);
  endheap(L, status);
  luaM_returnprivate(L);
  luaC_freetaskroots(L);
  for (;;) {
    luaX_checksync(pthread_mutex_lock(control));
    if (!__atomic_load_n(&L->task_seal_requested, __ATOMIC_ACQUIRE)) break;
    luaX_checksync(pthread_mutex_unlock(control));
    luaC_pollseal(L);
  }
  lua_assert(task->phase == LUA_TASK_RUNNING && task->stop_wait == NULL &&
    task->execution->protected == NULL && task->execution->pin_depth == 0);
  releaseowner(L);
  retirestop(task);
  unregistertask(task);
  luaX_checksync(pthread_mutex_unlock(control));
}

void luaTK_unadmit (LuaTaskRoot *task) {
  lua_State *L = task->thread;
  pthread_mutex_t *control = &task->global->world.mutex;
  /* Full GC can already be borrowing the idle stack. Take its gate first,
  ** then exclude new seal requests until the root is unlinked. */
  lua_assert(luaTK_control(task->global, task) == control);
  lua_lock(L);
  luaX_checksync(pthread_mutex_lock(control));
  lua_assert(task->phase == LUA_TASK_ADMITTED && task->stop_wait == NULL);
  retirestop(task);
  luaC_retireseal(L);
  L->task_nursery = LUA_NURSERY_INACTIVE;
  releaseowner(L);
  unregistertask(task);
  luaX_checksync(pthread_mutex_unlock(control));
  lua_unlock(L);
}

static int returned (lua_State *L, int status, int results) {
  return L->status == status && L->resume_active == 0 && L->close_active == 0 &&
         L->errorJmp == NULL && L->native_depth == 0 &&
         L->top.p - (L->ci->func.p + 1) >= results &&
         __atomic_load_n(&L->owned_operations, __ATOMIC_ACQUIRE) == 0;
}

/* A detached task has a single driver and no observer of intermediate
** results. Finish successful calls while still owning the resume gate.
** Errors follow the normal close path, including self-close and warnings. */
static int resumedetached (LuaTaskRoot *task, int nargs, int *results) {
  lua_State *L = task->thread;
  int status;
  lua_lock(L);
  status = luaD_resume(L, 0, nargs, results);
  if (status == LUA_OK) {
    if (!returned(L, status, *results)) abort();
    endheap(L, status);
    luaC_freetaskroots(L);
    task->reusable = L->private_spawn && *results == 0 && !gethookmask(L) &&
      L->policy == NULL && L->ci == &L->base_ci && L->top.p == L->stack.p + 1 &&
      L->openupval == NULL && L->tbclist.p == L->stack.p &&
      L->native_roots == NULL && L->call_bytes <= LUA_ALLOC_MAX &&
      L->stack_last.p - L->stack.p <= LUA_SPAWN_STACK_LIMIT &&
      L->allocation == NULL && L->storage_bytes == 0;
  }
  lua_unlock(L);
  return status;
}

int luaTK_resume (LuaTaskRoot *task, int nargs, int *results) {
  pthread_mutex_t *control;
  int status;
  if (task->global == NULL || results == NULL || nargs < 0 || !driver(task))
    return LUA_TK_INVALID;
  control = luaTK_control(task->global, task);
  if (task->detached) {
    lua_assert(task->phase == LUA_TASK_RUNNING);
    status = resumedetached(task, nargs, results);
    if (status == LUA_YIELD) return status;
  }
  else {
    luaX_checksync(pthread_mutex_lock(control));
    status = task->phase == LUA_TASK_ADMITTED ? LUA_OK : LUA_TK_INVALID;
    if (status == LUA_OK) task->phase = LUA_TASK_RUNNING;
    luaX_checksync(pthread_mutex_unlock(control));
    if (status != LUA_OK) return status;
    status = lua_resume(task->thread, NULL, nargs, results);
  }
  luaX_checksync(pthread_mutex_lock(control));
  task->status = status;
  task->results = *results;
  task->phase = status == LUA_YIELD ? LUA_TASK_ADMITTED :
                task->detached && status == LUA_OK ? LUA_TASK_FINISHED :
                LUA_TASK_RETURNED;
  if (status != LUA_YIELD) retirestop(task);
  luaX_checksync(pthread_mutex_unlock(control));
  return status;
}

int luaTK_finish (LuaTaskRoot *task, int *status, int *results) {
  lua_State *L;
  pthread_mutex_t *control;
  LuaNativeRoot original;
  int valid, keep_error, original_status;
  if (task->global == NULL || status == NULL || results == NULL ||
      *status < LUA_OK || *status > LUA_ERRERR || *status == LUA_YIELD ||
      *results < 0 || !driver(task))
    return LUA_TK_INVALID;
  control = luaTK_control(task->global, task);
  luaX_checksync(pthread_mutex_lock(control));
  valid = task->phase == LUA_TASK_RETURNED && task->status == *status &&
          task->results == *results;
  luaX_checksync(pthread_mutex_unlock(control));
  if (!valid) return LUA_TK_INVALID;
  L = task->thread;
  lua_lock(L);
  luaX_checksync(pthread_mutex_lock(control));
  valid = returned(L, *status, *results);
  if (valid) {
    task->phase = LUA_TASK_FINISHING;
    /* Cleanup can start before the caller handles the failure notice. */
    if (task->joined && *status != LUA_OK)
      task->cleanup_cancelled |= LUA_TASK_CLEANUP_REQUESTED;
  }
  luaX_checksync(pthread_mutex_unlock(control));
  if (valid) {
    endheap(L, *status);
    luaC_freetaskroots(L);
  }
  original_status = *status;
  keep_error = valid && original_status != LUA_OK && luaTK_scoped(task);
  if (keep_error) {
    luaR_pushroot(L, &original);
    luaR_setroot(L, &original, s2v(L->top.p - 1));
  }
  lua_unlock(L);
  if (!valid) return LUA_TK_INVALID;
  if (*status != LUA_OK) {
    *status = lua_closethread(L, NULL);
    if (keep_error) {
      int cancelled;
      lua_lock(L);
      luaX_checksync(pthread_mutex_lock(control));
      cancelled = task->cleanup_cancelled & LUA_TASK_CLEANUP_WAIT_CANCELLED;
      luaX_checksync(pthread_mutex_unlock(control));
      if (cancelled && *status != LUA_OK) {
        setobj2s(L, L->top.p - 1, &original.value);
        *status = original_status;
      }
      luaR_poproot(L, &original);
      lua_unlock(L);
    }
    *results = *status == LUA_OK ? 0 : 1;
  }
  luaX_checksync(pthread_mutex_lock(control));
  task->status = *status;
  task->results = *results;
  task->phase = LUA_TASK_FINISHED;
  luaQ_wake(&task->global->world.changed, &task->waiters);
  luaX_checksync(pthread_mutex_unlock(control));
  return LUA_OK;
}

static int collect (lua_State *L, LuaTaskRoot *task, int *status, int *results) {
  LuaWorld *world;
  pthread_mutex_t *control;
  int sealing = 0;
  int outcome, count, result;
  if (task->global == NULL || status == NULL || results == NULL ||
      (L != NULL && (task->global != G(L) || task->thread == L)))
    return LUA_TK_INVALID;
  world = &task->global->world;
  control = luaTK_control(task->global, task);
  luaX_checksync(pthread_mutex_lock(control));
  if (task->phase == LUA_TASK_COLLECTED) result = LUA_TK_COLLECTED;
  else if (task->phase != LUA_TASK_FINISHED) result = LUA_TK_PENDING;
  else {
    task->phase = LUA_TASK_COLLECTING;
    outcome = task->status;
    count = task->results;
    result = LUA_OK;
  }
  if (result != LUA_OK) {
    luaX_checksync(pthread_mutex_unlock(control));
    return result;
  }
  /* Empty detached returns need no stack admission. The scheduler can
  ** retain managed capacity across this nonblocking retirement. */
  if (count != 0 || L != NULL) {
    luaX_checksync(pthread_mutex_unlock(control));
    if (L != NULL && !lua_checkstack(L, count)) {
      luaX_checksync(pthread_mutex_lock(control));
      task->phase = LUA_TASK_FINISHED;
      luaQ_wake(&world->changed, &task->waiters);
      luaX_checksync(pthread_mutex_unlock(control));
      return LUA_TK_STACK;
    }
    if (L == NULL) lua_pop(task->thread, count);
    else lua_xmove(task->thread, L, count);
    luaX_checksync(pthread_mutex_lock(control));
  }
  /* Only a pending seal needs the global list. A new request must take
  ** this shard before linking the task. Reacquire in scan order if needed. */
  if (task->detached &&
      __atomic_load_n(&task->thread->task_seal_requested, __ATOMIC_ACQUIRE)) {
    luaX_checksync(pthread_mutex_unlock(control));
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    luaX_checksync(pthread_mutex_lock(control));
    sealing = 1;
  }
  luaC_retireseal(task->thread);
  releaseowner(task->thread);
  unregistertask(task);
  luaQ_wake(&world->changed, &task->waiters);
  luaX_checksync(pthread_mutex_unlock(control));
  if (sealing) luaX_checksync(pthread_mutex_unlock(&world->mutex));
  *status = outcome;
  *results = count;
  return LUA_OK;
}

int luaTK_collect (lua_State *L, LuaTaskRoot *task, int *status, int *results) {
  LuaWorldScope world = luaW_suspendapi();
  int result = collect(L, task, status, results);
  luaW_restoreapi(world);
  return result;
}

static int await (lua_State *L, LuaTaskRoot *task, int *status, int *results) {
  LuaWorld *world = &G(L)->world;
  int result;
  if (task->detached || task->global != G(L) || task->thread == L ||
      task->execution == luaQ_current() || status == NULL || results == NULL)
    return LUA_TK_INVALID;
  /* Retire capacity granted to an initial driver dispatch, too. Ordinary Lua
  ** C activations publish their roots and detach at the operation boundary. */
  for (;;) {
    int stopped = 0;
    lua_lock(L);
    luaTK_checkstop(L);
    lua_unlock(L);
    if (driverstopped(L)) return LUA_TK_STOPPED;
    result = luaTK_collect(L, task, status, results);
    if (result != LUA_TK_PENDING) return result;
    luaX_checksync(pthread_mutex_lock(&world->mutex));
    while (task->phase != LUA_TASK_FINISHED &&
           task->phase != LUA_TASK_COLLECTED)
      if (luaQ_waitstop(L, &world->mutex, &world->changed, &task->waiters)) {
        stopped = 1;
        break;
      }
    luaX_checksync(pthread_mutex_unlock(&world->mutex));
    if (stopped) {
      if (driverstopped(L)) return LUA_TK_STOPPED;
      lua_lock(L);
      luaTK_throwstop(L);
    }
  }
}

int luaTK_await (lua_State *L, LuaTaskRoot *task, int *status, int *results) {
  LuaWorldScope world = luaW_suspendapi();
  int result = await(L, task, status, results);
  luaW_restoreapi(world);
  return result;
}
