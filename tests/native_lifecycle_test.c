#define _GNU_SOURCE
#include "private/aligned.h"
#include "private/require.h"
#include <errno.h>
#include <lapi.h>
#include <lauxlib.h>
#include <lmempage.h>
#include <lpipe.h>
#include <lscheduler.h>
#include <lualib.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
  lua_State *main;
  LuaScheduler scheduler;
  LuaScheduledTask tasks[6];
  LuaCallback callback;
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  LuaWaiter *waiters;
  pthread_t pinned_carrier;
  unsigned entered, release[2], opened, closed, probes, cpu_on_reserved;
  unsigned callback_started, callback_release, callback_value, callback_parks;
  unsigned callback_limit;
  size_t borrowed_callback_bytes;
  int callback_status, nested, marshalling_error;
  int opaque_marshalling, polling_callback;
  unsigned cpu_ready, ack_ready, ack_release, generated;
  int verify_handoff, hold_poll;
  unsigned park_ready, publish_park, release_epoch, peer_started;
  size_t peak;
  char error[128];
  size_t live;
  size_t allocations, request_limit, refused_slabs;
  unsigned fail_allocations;
};
static struct fixture *active;
static __thread unsigned native_marker;
static __thread pthread_mutex_t *watched_queue;
static __thread unsigned queue_locks;

static void lock(struct fixture *f);
static void unlock(struct fixture *f);
static void notify(struct fixture *f);
static void change(struct fixture *f);
static void parked(struct fixture *f, unsigned i);

void __real_luaCT_pause(LuaFiber *fiber);
void __wrap_luaCT_pause(LuaFiber *fiber) {
  struct fixture *f = active;
  if (__atomic_load_n(&f->verify_handoff, __ATOMIC_ACQUIRE) &&
      fiber == &f->tasks[1].fiber) {
    lock(f);
    f->park_ready = 1;
    notify(f);
    while (!f->publish_park)
      change(f);
    unlock(f);
  }
  __real_luaCT_pause(fiber);
}

LuaWorldScope __real_luaW_detach(lua_State *L);
LuaWorldScope __wrap_luaW_detach(lua_State *L) {
  struct fixture *f = active;
  LuaExecution *execution = luaQ_current();
  if (execution != NULL && execution->scheduler == &f->scheduler &&
      __atomic_load_n(&f->verify_handoff, __ATOMIC_ACQUIRE)) {
    LuaScheduledTask *task = execution->context;
    if (task->external && task->slot != NULL &&
        __atomic_load_n(&f->scheduler.external_yields, __ATOMIC_SEQ_CST)) {
      f->release_epoch =
          __atomic_load_n(&f->scheduler.handoff_epoch, __ATOMIC_SEQ_CST);
      lock(f);
      f->publish_park = 1;
      notify(f);
      unlock(f);
      parked(f, 1);
      /* Publishing the earlier park cannot substitute for a dispatch. */
      require(__atomic_load_n(&f->scheduler.handoff_epoch, __ATOMIC_SEQ_CST) ==
              f->release_epoch);
    }
  }
  return __real_luaW_detach(L);
}

int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
  if (mutex == watched_queue)
    queue_locks++;
  return __real_pthread_mutex_lock(mutex);
}

int __real_pthread_mutex_unlock(pthread_mutex_t *mutex);
int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex) {
  struct fixture *f = active;
  LuaExecution *execution;
  if (f != NULL && mutex == &f->scheduler.mutex &&
      __atomic_load_n(&f->verify_handoff, __ATOMIC_ACQUIRE) &&
      (execution = luaQ_current()) != NULL &&
      execution->scheduler == &f->scheduler) {
    LuaScheduledTask *task = execution->context;
    if (task != NULL && task->external && task->slot == NULL && f->cpu_ready) {
      /* At slot publication the peer may dispatch immediately. */
      require(__atomic_load_n(&f->scheduler.external_yields,
                              __ATOMIC_SEQ_CST) != 0);
      __atomic_store_n(&f->verify_handoff, 0, __ATOMIC_RELEASE);
      require(__real_pthread_mutex_unlock(mutex) == 0);
      lock(f);
      while (!f->peer_started)
        change(f);
      /* The peer still owns the slot. Another task remains runnable. */
      require(luaSC_runnable(&f->scheduler) == 1);
      require(__atomic_load_n(&f->scheduler.handoff_epoch, __ATOMIC_SEQ_CST) !=
              f->release_epoch);
      unlock(f);
      return 0;
    }
  }
  return __real_pthread_mutex_unlock(mutex);
}

static void lock(struct fixture *f) {
  require(pthread_mutex_lock(&f->mutex) == 0);
}
static void unlock(struct fixture *f) {
  require(pthread_mutex_unlock(&f->mutex) == 0);
}
static void notify(struct fixture *f) {
  require(pthread_cond_broadcast(&f->changed) == 0);
}
static void change(struct fixture *f) {
  require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
}
static void wait_for(struct fixture *f, const unsigned *value,
                     unsigned expected) {
  lock(f);
  while (*value < expected)
    change(f);
  require(*value == expected);
  unlock(f);
}
static void *allocate(void *context, void *block, size_t old, size_t size) {
  struct fixture *f = context;
  void *replacement;
  if (block == NULL)
    old = 0;
  if (size == 0) {
    f->live -= old;
    free(block);
    return NULL;
  }
  f->allocations++;
  if (f->request_limit != 0 && size > f->request_limit) {
    f->refused_slabs++;
    return NULL;
  }
  if (size > 4096 && f->fail_allocations != 0) {
    f->fail_allocations--;
    return NULL;
  }
  replacement = realloc(block, size);
  if (replacement != NULL) {
    f->live = f->live - old + size;
    if (f->live > f->peak)
      f->peak = f->live;
  }
  return replacement;
}

static void init_with_allocator(struct fixture *f, unsigned max_workers, int builtin) {
  LuaSchedulerConfig config = {.slots = 1,
                               .carriers = max_workers,
                               .carrier_target = 3,
                               .native_limit = max_workers - 1,
                               .quantum_polls = 1,
                               .callback_limit = f->callback_limit ? f->callback_limit : 1};
  active = f;
  f->main = builtin ? luaL_newstate() : lua_newstate(allocate, f, 42);
  require(f->main != NULL);
  luaL_openlibs(f->main);
  require(pthread_mutex_init(&f->mutex, NULL) == 0);
  require(pthread_cond_init(&f->changed, NULL) == 0);
  require(luaSC_init(f->main, &f->scheduler, &config) == 0);
  luaP_newpipe(f->main, 1);
  lua_setglobal(f->main, "event");
}

static void init_with_max(struct fixture *f, unsigned max_workers) {
  init_with_allocator(f, max_workers, 0);
}

static void init(struct fixture *f) { init_with_max(f, 3); }

static void execute(lua_State *L, const char *source) {
  int status = luaL_loadstring(L, source);
  if (status == LUA_OK)
    status = lua_pcall(L, 0, 0, 0);
  if (status != LUA_OK)
    fprintf(stderr, "host: %s\n", lua_tostring(L, -1));
  require(status == LUA_OK);
}
static void managed(struct fixture *f, const char *name,
                    lua_CFunction function) {
  luaQ_pushmanaged(f->main, function, 0);
  lua_setglobal(f->main, name);
}
static void foreign(struct fixture *f, const char *name,
                    lua_CFunction function) {
  lua_pushcfunction(f->main, function);
  lua_setglobal(f->main, name);
}
static void submit(struct fixture *f, unsigned i, const char *source, int arg) {
  lua_State *L = lua_newthread(f->main);
  require(luaL_loadstring(L, source) == LUA_OK);
  lua_pushinteger(L, arg);
  require(luaSC_submit(&f->scheduler, &f->tasks[i], L, 1) == LUA_OK);
  lua_pop(f->main, 1);
}
static void collect(struct fixture *f, unsigned i, int expected) {
  int status, results;
  luaSC_wait(&f->tasks[i]);
  require(luaSC_collect(f->main, &f->tasks[i], &status, &results) == LUA_OK);
  require(status == expected && results == 1);
  require(f->tasks[i].affinity == NULL && f->tasks[i].slot == NULL);
}
static void expect_integer(struct fixture *f, unsigned i, int status,
                           lua_Integer value) {
  collect(f, i, status);
  require(lua_isinteger(f->main, -1) && lua_tointeger(f->main, -1) == value);
  lua_pop(f->main, 1);
}
static void expect_stopped(struct fixture *f, unsigned i) {
  collect(f, i, LUA_ERRRUN);
  require(lua_type(f->main, -1) == LUA_TSTRING);
  require(strcmp(lua_tostring(f->main, -1), "task stopped") == 0);
  lua_pop(f->main, 1);
}
static void parked(struct fixture *f, unsigned i) {
  LuaScheduler *s = &f->scheduler;
  require(pthread_mutex_lock(&s->mutex) == 0);
  while (!f->tasks[i].published)
    require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  require(f->tasks[i].waiter != NULL && f->tasks[i].slot == NULL);
  require(pthread_mutex_unlock(&s->mutex) == 0);
}
static void queued(struct fixture *f, unsigned i) {
  LuaScheduler *s = &f->scheduler;
  int found = 0;
  require(pthread_mutex_lock(&s->mutex) == 0);
  while (!found) {
    LuaScheduledTask *task;
    require(pthread_mutex_lock(&s->slots[0].mutex) == 0);
    for (task = s->slots[0].head; task != NULL; task = task->next)
      if (task == &f->tasks[i] && task->native_pending)
        found = 1;
    require(pthread_mutex_unlock(&s->slots[0].mutex) == 0);
    if (!found)
      require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  }
  require(pthread_mutex_unlock(&s->mutex) == 0);
}
static void start_blockers(struct fixture *f, unsigned first, unsigned count) {
  for (unsigned i = 0; i < count; i++)
    submit(f, first + i, "return block(...)", (int)i);
  wait_for(f, &f->entered, count);
}
static void release_blockers(struct fixture *f) {
  lock(f);
  f->release[0] = f->release[1] = 1;
  notify(f);
  unlock(f);
}
static void finish_blockers(struct fixture *f, int shutdown) {
  release_blockers(f);
  for (unsigned i = 0; i < 2; i++) {
    if (shutdown)
      expect_stopped(f, i);
    else
      expect_integer(f, i, LUA_OK, 100 + i);
  }
}
static void finish(struct fixture *f) {
  require(luaSC_callbacks(&f->scheduler) == 0);
  require(luaSC_destroy(f->main, &f->scheduler) == 0);
  require(f->main->l_G->tasks == NULL);
  lua_close(f->main);
  require(f->live == 0);
  require(pthread_cond_destroy(&f->changed) == 0);
  require(pthread_mutex_destroy(&f->mutex) == 0);
}

static int block(lua_State *L) {
  struct fixture *f = active;
  unsigned i = (unsigned)lua_tointeger(L, 1);
  require(i < 2 && native_marker == 0);
  lock(f);
  f->entered++;
  notify(f);
  while (!f->release[i])
    change(f);
  unlock(f);
  lua_pushinteger(L, 100 + i);
  return 1;
}

static void *wait_for_completion(void *argument) {
  LuaScheduledTask *task = argument;
  struct timespec deadline;
  require(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0);
  deadline.tv_sec += 5;
  luaSC_waituntil(task, &deadline);
  require(luaSC_complete(task));
  return NULL;
}

static void completion_waiters(struct fixture *f) {
  pthread_t waiters[2];
  struct timespec expired;
  init(f);
  foreign(f, "block", block);
  start_blockers(f, 0, 1);

  require(clock_gettime(CLOCK_MONOTONIC, &expired) == 0);
  luaSC_waituntil(&f->tasks[0], &expired);
  require(!luaSC_complete(&f->tasks[0]));
  for (unsigned i = 0; i < 2; ++i)
    require(pthread_create(&waiters[i], NULL, wait_for_completion,
                           &f->tasks[0]) == 0);
  while (__atomic_load_n(&f->scheduler.completion_waiters, __ATOMIC_SEQ_CST) !=
         2)
    sched_yield();
  submit(f, 1, "return 42", 0);
  expect_integer(f, 1, LUA_OK, 42);
  require(!luaSC_complete(&f->tasks[0]));
  release_blockers(f);
  for (unsigned i = 0; i < 2; ++i)
    require(pthread_join(waiters[i], NULL) == 0);
  expect_integer(f, 0, LUA_OK, 100);
  finish(f);
}

static int probe(lua_State *L) {
  require(native_marker == 0);
  __atomic_fetch_add(&active->probes, 1, __ATOMIC_RELAXED);
  lua_pushinteger(L, 42);
  return 1;
}
static int cpu_probe(lua_State *L) {
  require(native_marker == 0xCAFE);
  require(pthread_equal(pthread_self(), active->pinned_carrier));
  active->cpu_on_reserved++;
  lua_pushinteger(L, 42);
  return 1;
}

static int native_pinned_probe(lua_State *L) {
  (void)L;
  require(native_marker == 0xCAFE);
  require(pthread_equal(pthread_self(), active->pinned_carrier));
  return 0;
}

static int pinned_call(lua_State *L) {
  struct fixture *f = active;
  LuaCarrierPin outer = {0}, inner = {0};
  int status;
  require(luaQ_pincarrier(&outer) == LUA_OK);
  require(luaQ_pincarrier(&inner) == LUA_OK);
  require(native_marker == 0);
  native_marker = 0xCAFE;
  f->pinned_carrier = pthread_self();
  f->opened++;
  lua_pushvalue(L, 1);
  status = lua_pcall(L, 0, 1, 0);
  require(luaQ_pinowner(&outer) && luaQ_pinowner(&inner));
  require(native_marker == 0xCAFE);
  require(pthread_equal(pthread_self(), f->pinned_carrier));
  require(luaQ_unpincarrier(&outer) == LUA_OK && luaQ_pinowner(&inner));
  native_marker = 0;
  f->closed++;
  require(luaQ_unpincarrier(&inner) == LUA_OK);
  if (status != LUA_OK)
    return lua_error(L);
  return 1;
}

enum affinity_cancel { NO_CANCEL, CANCEL_OWNER, CANCEL_PROBE, GROW_CLEANUP };

static void affinity(struct fixture *f, enum affinity_cancel cancel,
                     int opaque) {
  init_with_max(f, cancel == GROW_CLEANUP ? 4 : 3);
  if (opaque)
    foreign(f, "pinned", pinned_call);
  else
    managed(f, "pinned", pinned_call);
  foreign(f, "block", block);
  foreign(f, "probe", probe);
  foreign(f, "native_pinned_probe", native_pinned_probe);
  managed(f, "cpu_probe", cpu_probe);
  /* The managed case enters the wait after caching a native permit under an
   * explicit pin. Other tasks must get that capacity while this pin survives.
   */
  submit(
      f, 0,
      "return pinned(function() native_pinned_probe(); native_pinned_probe(); "
      "local r=event:recv(); assert(r=='wake'); "
      "return 42 end)",
      0);
  parked(f, 0);
  lua_gc(f->main, LUA_GCCOLLECT);
  start_blockers(f, 1, opaque ? 1 : 2);
  if (!opaque) {
    submit(f, 3, "local t={}; for i=1,1000 do t[i]=i end; return cpu_probe()",
           0);
    expect_integer(f, 3, LUA_OK, 42);
    require(f->cpu_on_reserved == 1);
    if (cancel == GROW_CLEANUP)
      submit(f, 4,
             "local close <close> = setmetatable({}, "
             "{__close=function() probe() end}); error(42,0)",
             0);
    else
      submit(f, 4, "return probe()", 0);
    queued(f, 4);
    require(f->probes == 0); /* the only idle carrier owns the pin */
    if (cancel == CANCEL_PROBE) {
      require(luaTK_requeststop(&f->tasks[4].root) == LUA_OK);
      expect_stopped(f, 4);
      require(f->probes == 0 && luaSC_nativeactive(&f->scheduler) == 2);
    }
    if (cancel == GROW_CLEANUP) {
      require(luaSC_setcarrierlimit(&f->scheduler, 4, 0) == 0);
      expect_integer(f, 4, LUA_ERRRUN, 42);
      require(f->probes == 1 && luaSC_workercount(&f->scheduler) == 4);
    }
  }
  if (cancel == CANCEL_OWNER)
    require(luaTK_requeststop(&f->tasks[0].root) == LUA_OK);
  else
    execute(f->main, "event:send('wake')");
  if (cancel == CANCEL_OWNER)
    expect_stopped(f, 0);
  else
    expect_integer(f, 0, LUA_OK, 42);
  require(f->opened == 1 && f->closed == 1);
  release_blockers(f);
  expect_integer(f, 1, LUA_OK, 100);
  if (!opaque) {
    expect_integer(f, 2, LUA_OK, 101);
    if (cancel != CANCEL_PROBE && cancel != GROW_CLEANUP) {
      expect_integer(f, 4, LUA_OK, 42);
      require(f->probes == 1);
    }
  }
  finish(f);
}

static void cpu_poll(lua_State *L, void *context);

static void marshal(lua_State *L, void *context) {
  struct fixture *f = context;
  LuaExecution *execution = luaQ_current();
  pthread_t carrier = pthread_self();
  if (f->polling_callback) {
    lua_lock(L);
    L->state_poll = cpu_poll;
    L->state_poll_context = f;
    lua_unlock(L);
  }
  if (f->opaque_marshalling) {
    lock(f);
    f->callback_started = 1;
    notify(f);
    while (!f->callback_release)
      change(f);
    unlock(f);
  }
  if (f->marshalling_error)
    luaL_error(L, "marshalling failed");
  lua_pushinteger(L, f->nested ? 2 : 0);
  lua_call(L, 1, 1);
  f->callback_value = (unsigned)lua_tointeger(L, -1);
  f->callback_parks = ((LuaScheduledTask *)execution->context)->parks;
  require(pthread_equal(carrier, pthread_self()));
}
static int nested(lua_State *L) {
  struct fixture *f = active;
  int saved = f->nested, status;
  unsigned old = f->callback_value;
  char error[64];
  f->nested = 0;
  status = luaSC_callback(&f->scheduler, &f->callback, marshal, f, error,
                          sizeof(error), NULL);
  require(status == LUA_OK);
  lua_pushinteger(L, f->callback_value);
  f->callback_value = old;
  f->nested = saved;
  return 1;
}
static int await_release(lua_State *L, unsigned *ready,
                         const unsigned *release) {
  struct fixture *f = active;
  LuaWorldScope world = luaW_suspendapi();
  lock(f);
  *ready = 1;
  notify(f);
  while (!*release) {
    if (luaQ_waitstop(L, &f->mutex, &f->changed, &f->waiters)) {
      unlock(f);
      lua_lock(L);
      luaTK_throwstop(L);
    }
  }
  unlock(f);
  luaW_restoreapi(world);
  return 0;
}
static int await_callback(lua_State *L) {
  return await_release(L, &active->callback_started, &active->callback_release);
}
static int await_ack(lua_State *L) {
  return await_release(L, &active->ack_ready, &active->ack_release);
}
static int allocation_failure(lua_State *L) {
  active->fail_allocations = 2; /* fail the body request and emergency retry */
  (void)lua_newuserdatauv(L, 8192, 0);
  return 0;
}
static int check_slot(lua_State *L) {
  LuaExecution *execution = luaQ_current();
  LuaScheduledTask *task = execution->context;
  require(execution->native_depth != 0 && execution->trusted != NULL);
  require(task->slot != NULL &&
          execution->allocation_cache == &task->slot->allocation);
  lua_pushinteger(L, 42);
  require(lua_tointeger(L, -1) == 42);
  lua_pop(L, 1);
  require(task->slot != NULL &&
          execution->allocation_cache == &task->slot->allocation);
  return 0;
}
static void register_callback(struct fixture *f, const char *source) {
  require(luaL_loadstring(f->main, source) == LUA_OK);
  require(luaCB_init(f->main, &f->callback, 1) == LUA_OK);
  lua_pop(f->main, 1);
}
static void unregister_callback(struct fixture *f) {
  luaCB_revoke(&f->callback);
  require(luaCB_destroy(f->main, &f->callback) == LUA_OK);
}
static void *provider(void *context) {
  struct fixture *f = context;
  require(luaQ_current() == NULL);
  f->callback_status = luaSC_callback(&f->scheduler, &f->callback, marshal, f,
                                      f->error, sizeof(f->error), NULL);
  require(luaQ_current() == NULL);
  return NULL;
}

static void callback_identity(struct fixture *f) {
  lua_State *other = luaL_newstate();
  require(other != NULL);
  init(f);
  require(luaL_loadstring(other, "return 13") == LUA_OK);
  require(luaCB_init(other, &f->callback, 2) == LUA_OK);
  provider(f);
  require(f->callback_status == LUA_CB_INVALID && f->callback_value == 0);
  luaCB_revoke(&f->callback);
  require(luaCB_destroy(f->main, &f->callback) == LUA_CB_INVALID);
  require(luaCB_destroy(other, &f->callback) == LUA_OK);
  lua_close(other);

  /* Reuse the same registration storage in this scheduler's VM. */
  register_callback(f, "return 42");
  provider(f);
  require(f->callback_status == LUA_OK && f->callback_value == 42);
  unregister_callback(f);
  provider(f);
  require(f->callback_status == LUA_CB_INVALID);
  register_callback(f, "return 43");
  provider(f);
  require(f->callback_status == LUA_OK && f->callback_value == 43);
  unregister_callback(f);
  finish(f);
}

struct reserve_provider {
  struct fixture *fixture;
  unsigned index;
  int oversized;
};

static void same_callback_stack(lua_State *L, void *context) {
  require(L == context);
}

static void hold_reserve_stack(lua_State *L, void *context) {
  struct reserve_provider *call = context;
  struct fixture *f = call->fixture;
  lua_pushinteger(L, call->index);
  lua_call(L, 1, 1);
  require(lua_tointeger(L, -1) == call->index);
  if (call->oversized) {
    require(lua_checkstack(L, 4096));
    return;
  }
  lock(f);
  f->callback_started++;
  notify(f);
  while (!f->callback_release)
    change(f);
  unlock(f);
  require(luaSC_callback(&f->scheduler, &f->callback, same_callback_stack, L,
                         NULL, 0, NULL) == LUA_OK);
}

static void *reserve_provider(void *context) {
  struct reserve_provider *call = context;
  struct fixture *f = call->fixture;
  require(luaSC_callback(&f->scheduler, &f->callback, hold_reserve_stack, call,
                         NULL, 0, NULL) == LUA_OK);
  return NULL;
}

static void callback_stack_reserve(struct fixture *f, int generational) {
  enum { providers = LUA_CALLBACK_STACK_SPARES + 2 };
  struct reserve_provider calls[providers];
  pthread_t threads[providers];
  f->callback_limit = providers;
  init_with_allocator(f, 3, 1);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  execute(f->main, "entries=setmetatable({}, {__mode='v'}); "
                   "payloads=setmetatable({}, {__mode='k'})");
  require(luaL_loadstring(f->main,
      "local i=...; assert(debug.gethook()==nil); "
      "local thread=coroutine.running(); entries[i]=thread; payloads[thread]={i}; "
      "if i==1 then debug.sethook(function() end, 'c') end; return i") == LUA_OK);
  require(luaCB_init(f->main, &f->callback, providers) == LUA_OK);
  lua_pop(f->main, 1);
  for (unsigned i = 0; i < providers; i++) {
    calls[i] = (struct reserve_provider){f, i + 1, 0};
    require(pthread_create(&threads[i], NULL, reserve_provider, &calls[i]) == 0);
  }
  wait_for(f, &f->callback_started, providers);
  require(luaSC_callbacks(&f->scheduler) == providers);
  unsigned retained_slots = LUA_CALLBACK_STACK_SPARES > 0 ? LUA_CALLBACK_STACK_SPARES : 1;
  require(__atomic_load_n(&f->callback.overflow_gc_calls, __ATOMIC_RELAXED) ==
          providers - retained_slots);
  lua_gc(f->main, LUA_GCCOLLECT);
  execute(f->main, "local seen={}; for _,v in pairs(entries) do "
                   "assert(not seen[v]); seen[v]=true end");
  lua_getglobal(f->main, "entries");
  for (unsigned i = 1; i <= providers; ++i) {
    require(lua_rawgeti(f->main, -1, i) == LUA_TTHREAD);
    lua_pop(f->main, 1);
  }
  lua_pop(f->main, 1);
  lock(f);
  f->callback_release = 1;
  notify(f);
  unlock(f);
  for (unsigned i = 0; i < providers; i++)
    require(pthread_join(threads[i], NULL) == 0);
  lua_gc(f->main, LUA_GCCOLLECT);
  lua_getglobal(f->main, "entries");
  for (unsigned i = 1; i <= providers; i++) {
    require(lua_rawgeti(f->main, -1, i) == LUA_TNIL);
    lua_pop(f->main, 1);
  }
  execute(f->main, "assert(next(payloads)==nil)");
  struct reserve_provider oversized = {f, providers + 1, 1};
  reserve_provider(&oversized);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(lua_rawgeti(f->main, -1, providers + 1) == LUA_TNIL);
  lua_pop(f->main, 2);
  unregister_callback(f);
  finish(f);
}

static void grow_callback_stack(lua_State *L, void *context) {
  (void)context;
  require(lua_checkstack(L, 4096));
}

static void callback_gc_budget(struct fixture *f, int generational) {
  init(f);
  lua_gc(f->main, generational ? LUA_GCGEN : LUA_GCINC);
  register_callback(f, "return 42");
  for (unsigned call = 1; call <= LUA_NATIVE_WORK_SLICE + 1; ++call) {
    require(luaSC_callback(&f->scheduler, &f->callback, grow_callback_stack,
                           NULL, NULL, 0, NULL) == LUA_OK);
    require(f->callback.first.thread == f->callback.builder);
    require(f->callback.first.gc_calls == call % LUA_NATIVE_WORK_SLICE);
  }
  unregister_callback(f);
  finish(f);
}

static int observe_callback_pages(lua_State *L) {
  size_t borrowed = 0;
  require(L->task_owner != NULL && L->task_owner->callback);
  for (const LuaAllocPage *page = L->task_owner->heap.spare;
       page != NULL; page = page->next)
    borrowed += page->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA;
  require(__atomic_load_n(&G(L)->allocation_spare_bytes, __ATOMIC_RELAXED) >= borrowed);
  active->borrowed_callback_bytes = borrowed;
  return 0;
}

static void callback_page_reserve(struct fixture *f) {
  init_with_allocator(f, 3, 1);
  managed(f, "observe_callback_pages", observe_callback_pages);
  register_callback(f, "observe_callback_pages(); "
                        "local rows={}; for i=1,16 do rows[i]={i,i*2} end; "
                        "return rows[14][2]+14");
  provider(f);
  require(f->callback_status == LUA_OK && f->callback_value == 42);
  LuaSlotAllocPages *slot = &f->scheduler.slots[0].stack_pages;
  size_t limit = luaM_sparelimit(G(f->main));
  size_t reserved = __atomic_load_n(&G(f->main)->allocation_spare_bytes, __ATOMIC_RELAXED);
  require(reserved <= limit);
  int fits = limit >= LUA_ALLOC_PAGE_MAX / 8 + LUA_ALLOC_PAGE_BACKING_EXTRA;
  require((slot->spare_count != 0) == fits);
  provider(f);
  require(f->callback_status == LUA_OK && f->callback_value == 42);
  require((f->borrowed_callback_bytes != 0) == fits);
  size_t idle = 0;
  for (const LuaAllocPage *page = slot->spare; page != NULL; page = page->next)
    idle += page->bytes + LUA_ALLOC_PAGE_BACKING_EXTRA;
  reserved = G(f->main)->allocation_spare_bytes;
  require(idle <= reserved && reserved <= limit);
  unregister_callback(f);
  require(luaSC_destroy(f->main, &f->scheduler) == 0);
  require(G(f->main)->allocation_spare_bytes <= reserved - idle);
  lua_close(f->main);
  require(pthread_cond_destroy(&f->changed) == 0);
  require(pthread_mutex_destroy(&f->mutex) == 0);
}

static void callbacks(struct fixture *f, const char *mode) {
  pthread_t thread;
  int wait = strcmp(mode, "wait") == 0 || strcmp(mode, "shutdown") == 0 ||
             strcmp(mode, "revoke") == 0 || strcmp(mode, "late") == 0;
  int shutdown = strcmp(mode, "shutdown") == 0 || strcmp(mode, "late") == 0;
  init(f);
  managed(f, "await_callback", await_callback);
  managed(f, "allocate_body", allocation_failure);
  managed(f, "check_slot", check_slot);
  foreign(f, "nested", nested);
  foreign(f, "block", block);
  if (strcmp(mode, "nested") == 0) {
    f->nested = 1;
    register_callback(
        f, "local n=...; if n>0 then return nested()+2 end; return 40");
  } else if (strcmp(mode, "late") == 0) {
    register_callback(f, "return 42");
    f->opaque_marshalling = 1;
  } else if (wait)
    register_callback(f, "await_callback(); return 42");
  else if (strcmp(mode, "oom") == 0) {
    register_callback(f, "allocate_body(); return 42");
  } else {
    require(strcmp(mode, "retained_slot") == 0 ||
            strcmp(mode, "marshal_error") == 0);
    register_callback(f, "check_slot(); return 42");
    f->marshalling_error = strcmp(mode, "marshal_error") == 0;
  }
  start_blockers(f, 0, 2);
  require(pthread_create(&thread, NULL, provider, f) == 0);
  if (wait) {
    char error[64] = "unchanged";
    wait_for(f, &f->callback_started, 1);
    require(luaSC_callback(&f->scheduler, &f->callback, marshal, f, error,
                           sizeof(error), NULL) == LUA_CB_CAPACITY);
    require(error[0] == '\0');
    if (strcmp(mode, "wait") != 0) {
      luaCB_revoke(&f->callback);
      require(luaSC_callback(&f->scheduler, &f->callback, marshal, f, error,
                             sizeof(error), NULL) == LUA_CB_REVOKED);
      require(luaCB_destroy(f->main, &f->callback) == LUA_CB_PENDING);
    }
    require(luaSC_destroy(f->main, &f->scheduler) == EBUSY);
    lua_gc(f->main, LUA_GCCOLLECT);
    if (shutdown) {
      require(luaSC_shutdown(&f->scheduler) == LUA_TK_PENDING);
      if (f->opaque_marshalling) {
        require(luaCB_destroy(f->main, &f->callback) == LUA_CB_PENDING);
        require(luaSC_destroy(f->main, &f->scheduler) == EBUSY);
        lock(f);
        f->callback_release = 1;
        notify(f);
        unlock(f);
      }
    } else {
      lock(f);
      f->callback_release = 1;
      luaQ_wake(&f->changed, &f->waiters);
      unlock(f);
    }
  }
  require(pthread_join(thread, NULL) == 0);
  if (shutdown || f->marshalling_error) {
    require(f->callback_status == LUA_ERRRUN);
    require(strstr(f->error,
                   shutdown ? "task stopped" : "marshalling failed") != NULL);
  } else if (strcmp(mode, "oom") == 0) {
    require(f->callback_status == LUA_ERRMEM && f->fail_allocations == 0);
  } else
    require(f->callback_status == LUA_OK && f->callback_value == 42);
  if (strcmp(mode, "wait") == 0) {
    /* A completed wait frees the only lease for a new invocation. */
    f->callback_value = 0;
    provider(f);
    require(f->callback_status == LUA_OK && f->callback_value == 42);
  } else if (strcmp(mode, "revoke") == 0) {
    /* The original call finished, but the now-free lease stays closed. */
    f->callback_value = 0;
    provider(f);
    require(f->callback_status == LUA_CB_REVOKED && f->callback_value == 0);
  }
  require(luaSC_callbacks(&f->scheduler) == 0 &&
          f->scheduler.callbacks_peak == 1);
  require(f->scheduler.native_peak == 2 && f->scheduler.created == 3);
  unregister_callback(f);
  finish_blockers(f, shutdown);
  if (shutdown)
    require(luaSC_shutdown(&f->scheduler) == LUA_OK);
  finish(f);
}

static void cpu_poll(lua_State *L, void *context) {
  struct fixture *f = context;
  (void)L;
  if (!f->cpu_ready) {
    lock(f);
    f->cpu_ready = 1;
    notify(f);
    while (f->hold_poll && !f->ack_release)
      change(f);
    unlock(f);
  }
}
static void register_polling_callback(struct fixture *f, const char *source) {
  register_callback(f, source);
  f->polling_callback = 1;
}
static int call_registered(lua_State *L) {
  struct fixture *f = active;
  char error[64];
  int status = luaSC_callback(&f->scheduler, &f->callback, marshal, f, error,
                              sizeof(error), NULL);
  require(status == LUA_OK);
  lua_pushinteger(L, f->callback_value);
  return 1;
}
static void callback_fairness(struct fixture *f, int opaque) {
  pthread_t thread;
  init(f);
  execute(f->main, "ready={}");
  foreign(f, "block", block);
  foreign(f, "call_registered", call_registered);
  register_polling_callback(
      f, "local n=0; while not ready.value do n=n+1 end; return 42");
  start_blockers(f, 0, opaque ? 1 : 2);
  if (opaque)
    submit(f, 2, "return call_registered()", 0);
  else
    require(pthread_create(&thread, NULL, provider, f) == 0);
  wait_for(f, &f->cpu_ready, 1);
  submit(f, 3, "ready.value=true; return 42", 0);
  expect_integer(f, 3, LUA_OK, 42);
  if (opaque)
    expect_integer(f, 2, LUA_OK, 42);
  else {
    require(pthread_join(thread, NULL) == 0);
    require(f->callback_status == LUA_OK && f->callback_value == 42);
  }
  unregister_callback(f);
  release_blockers(f);
  expect_integer(f, 0, LUA_OK, 100);
  if (!opaque)
    expect_integer(f, 1, LUA_OK, 101);
  finish(f);
}

static int await_handoff(lua_State *L) {
  struct fixture *f = active;
  LuaScheduler *s = &f->scheduler;
  (void)L;
  require(f->tasks[0].slot != NULL);
  lock(f);
  f->peer_started = 1;
  notify(f);
  unlock(f);
  /* Hold the managed slot so the remaining peer stays eligible and queued
   * while the provider evaluates its handoff predicate. */
  require(pthread_mutex_lock(&s->mutex) == 0);
  while (__atomic_load_n(&s->external_yields, __ATOMIC_SEQ_CST) != 0)
    require(pthread_cond_wait(&s->changed, &s->mutex) == 0);
  require(pthread_mutex_unlock(&s->mutex) == 0);
  return 0;
}

static void callback_dispatch(struct fixture *f, int verify_handoff) {
  pthread_t thread;
  init(f);
  __atomic_store_n(&f->verify_handoff, verify_handoff, __ATOMIC_RELEASE);
  f->hold_poll = verify_handoff;
  execute(f->main, "ready={}");
  foreign(f, "block", block);
  register_polling_callback(f, "while not ready.value do end; return 42");
  if (verify_handoff) {
    managed(f, "await_handoff", await_handoff);
    submit(f, 1, "event:recv(); return 42", 0);
    wait_for(f, &f->park_ready, 1);
  }
  require(pthread_create(&thread, NULL, provider, f) == 0);
  wait_for(f, &f->cpu_ready, 1);
  if (verify_handoff) {
    submit(f, 0, "ready.value=true; await_handoff(); return block(...)", 0);
    submit(f, 2, "return 17", 0);
    lock(f);
    f->ack_release = 1;
    notify(f);
    unlock(f);
  } else
    submit(f, 0, "ready.value=true; return block(...)", 0);
  require(pthread_join(thread, NULL) == 0);
  require(!__atomic_load_n(&f->verify_handoff, __ATOMIC_ACQUIRE));
  require(f->callback_status == LUA_OK && f->callback_value == 42);
  release_blockers(f);
  expect_integer(f, 0, LUA_OK, 100);
  if (verify_handoff) {
    expect_integer(f, 2, LUA_OK, 17);
    execute(f->main, "event:send('wake')");
    expect_integer(f, 1, LUA_OK, 42);
  }
  unregister_callback(f);
  finish(f);
}

/* These cases target standby dispatch after a real expansion. */
static void warm_standby(struct fixture *f) {
  foreign(f, "block", block);
  start_blockers(f, 4, 2);
  release_blockers(f);
  expect_integer(f, 4, LUA_OK, 100);
  expect_integer(f, 5, LUA_OK, 101);
  require(luaSC_workercount(&f->scheduler) == 3);
}

static void standby_lua_queue(struct fixture *f) {
  LuaScheduler *s = &f->scheduler;
  pthread_t thread;
  unsigned idle;
  init(f);
  warm_standby(f);
  f->hold_poll = 1;
  execute(f->main, "ready={}");
  register_polling_callback(f, "while not ready.value do end; return 42");
  require(pthread_create(&thread, NULL, provider, f) == 0);
  wait_for(f, &f->cpu_ready, 1);
  submit(f, 0, "ready.value=true; return 42", 0);
  do {
    LuaCarrier *carrier;
    unsigned standby;
    require(pthread_mutex_lock(&s->mutex) == 0);
    idle = 0;
    standby = s->standby != NULL;
    for (carrier = s->idle; carrier != NULL; carrier = carrier->idle_next)
      idle++;
    require(pthread_mutex_unlock(&s->mutex) == 0);
    if (idle == 2 && standby)
      break;
    sched_yield();
  } while (1);
  require(luaSC_nativeactive(s) == 0);
  watched_queue = &s->slots[0].mutex;
  luaSC_worldresumed(s->global);
  watched_queue = NULL;
  require(queue_locks == idle);
  lock(f);
  f->ack_release = 1;
  notify(f);
  unlock(f);
  require(pthread_join(thread, NULL) == 0);
  require(f->callback_status == LUA_OK && f->callback_value == 42);
  expect_integer(f, 0, LUA_OK, 42);
  unregister_callback(f);
  finish(f);
}

static int pinned_wait(lua_State *L) {
  LuaCarrierPin pin = {0};
  require(luaQ_pincarrier(&pin) == LUA_OK);
  lua_pushvalue(L, 1);
  lua_call(L, 0, 1);
  require(luaQ_unpincarrier(&pin) == LUA_OK);
  return 1;
}

static void pin_ordinary_carriers(struct fixture *f) {
  managed(f, "pinned_wait", pinned_wait);
  foreign(f, "probe", probe);
  for (unsigned i = 0; i < 2; i++) {
    submit(f, i,
           "probe(); return pinned_wait(function() event:recv(); "
           "return 42 end)",
           0);
    parked(f, i);
  }
  require(luaSC_nativeactive(&f->scheduler) == 0);
  require(f->tasks[0].affinity != f->tasks[1].affinity);
}

static void unpin_ordinary_carriers(struct fixture *f) {
  execute(f->main, "event:send('first'); event:send('second')");
  for (unsigned i = 0; i < 2; i++)
    expect_integer(f, i, LUA_OK, 42);
}

static void native_standby(struct fixture *f) {
  init(f);
  pin_ordinary_carriers(f);
  submit(f, 2, "return probe()", 0);
  expect_integer(f, 2, LUA_OK, 42);
  unpin_ordinary_carriers(f);
  finish(f);
}

static int await_native_wake(lua_State *L) {
  struct fixture *f = active;
  LuaScheduledTask *task = luaQ_current()->context;
  LuaWorldScope world = luaW_suspendapi();
  lock(f);
  /* Model admission parked on a resource, with its native route retained. */
  task->native_pending = 1;
  luaQ_wait(L, &f->mutex, &f->changed, &f->waiters);
  require(task->carrier->standby);
  task->native_pending = 0;
  unlock(f);
  luaW_restoreapi(world);
  return 0;
}

static void native_wakes(struct fixture *f, unsigned count) {
  LuaScheduler *s = &f->scheduler;
  pthread_t thread;
  init(f);
  warm_standby(f);
  pin_ordinary_carriers(f);
  managed(f, "await_native_wake", await_native_wake);
  execute(f->main, "ready={}");
  for (unsigned i = 2; i < 2 + count; i++) {
    submit(f, i, "await_native_wake(); ready.value=true; return 42", 0);
    parked(f, i);
  }
  require(__atomic_load_n(&s->native_runnable, __ATOMIC_ACQUIRE) == 0);
  f->hold_poll = 1;
  register_polling_callback(f, "while not ready.value do end; return 42");
  require(pthread_create(&thread, NULL, provider, f) == 0);
  lock(f);
  while (!f->cpu_ready)
    change(f);
  /* The provider retains the sole slot through publication of the wake. */
  luaQ_wake(&f->changed, &f->waiters);
  require(__atomic_load_n(&s->native_runnable, __ATOMIC_ACQUIRE) == count);
  f->ack_release = 1;
  notify(f);
  unlock(f);
  require(pthread_join(thread, NULL) == 0);
  require(f->callback_status == LUA_OK && f->callback_value == 42);
  for (unsigned i = 2; i < 2 + count; i++)
    expect_integer(f, i, LUA_OK, 42);
  require(__atomic_load_n(&s->native_runnable, __ATOMIC_ACQUIRE) == 0);
  unregister_callback(f);
  unpin_ordinary_carriers(f);
  finish(f);
}

static int generated(lua_State *L) {
  (void)L;
  __atomic_fetch_add(&active->generated, 1, __ATOMIC_RELAXED);
  return 0;
}
static int validate_chunk(lua_State *L) {
  size_t size, i;
  unsigned work = 0;
  const unsigned char *chunk =
      (const unsigned char *)lua_tolstring(L, 1, &size);
  unsigned count = (unsigned)lua_tointeger(L, 2);
  LuaExecution *execution = luaQ_current();
  LuaScheduledTask *task = execution->context;
  require(task->slot != NULL && execution->trusted != NULL);
  require(size == 1024);
  for (i = 0; i < size; i++)
    require(chunk[i] == count % 251);
  luaQ_workn(L, &work, size); /* bounded validation participates in fairness */
  return 0;
}
static lua_Integer pipe_stat(struct fixture *f, const char *pipe,
                             const char *field) {
  lua_Integer value;
  lua_getglobal(f->main, pipe);
  lua_getfield(f->main, -1, "stats");
  lua_pushvalue(f->main, -2);
  require(lua_pcall(f->main, 1, 1, 0) == LUA_OK);
  lua_getfield(f->main, -1, field);
  value = lua_tointeger(f->main, -1);
  lua_pop(f->main, 3);
  return value;
}
static void wait_pipe(struct fixture *f, const char *pipe, const char *field) {
  /* The predicate is the real bounded transport, not a task-count surrogate. */
  while (pipe_stat(f, pipe, field) != 1)
    sched_yield();
}
static void streaming(struct fixture *f, int cancel, int shutdown) {
  const unsigned chunks = 1024, total = chunks * 1024;
  size_t baseline;
  pthread_t thread;
  init(f);
  managed(f, "await_callback", await_callback);
  managed(f, "await_ack", await_ack);
  managed(f, "generated", generated);
  managed(f, "validate_chunk", validate_chunk);
  foreign(f, "block", block);
  luaP_newpipe(f->main, 1);
  lua_setglobal(f->main, "response");
  register_callback(
      f, "await_callback(); local count=0; while true do local "
         "chunk=event:recv(); "
         "if not chunk then break end; count=count+1; assert(#chunk==1024); "
         "validate_chunk(chunk,count); "
         "response:send(tostring(count)) end; response:close(); return "
         "count*1024");
  start_blockers(f, 0, 2);
  require(pthread_create(&thread, NULL, provider, f) == 0);
  wait_for(f, &f->callback_started, 1);
  lua_gc(f->main, LUA_GCCOLLECT);
  baseline = f->peak =
      f->live; /* no allocator caller runs in these parked owners */
  submit(f, 2,
         "local count=1024; for first=1,count,2 do for i=first,first+1 do "
         "local chunk=string.rep(string.char(i%251),1024); generated(); "
         "event:send(chunk) end; if first==1 then await_ack() end; "
         "for i=first,first+1 do assert(response:recv()==tostring(i)) end end; "
         "event:close(); assert(response:recv()==nil); return count*1024",
         0);
  wait_pipe(f, "event", "waiting_senders");
  require(__atomic_load_n(&f->generated, __ATOMIC_RELAXED) == 2);
  require(pipe_stat(f, "event", "buffered_bytes") == 1024);
  lua_gc(f->main, LUA_GCCOLLECT);
  lock(f);
  f->callback_release = 1;
  luaQ_wake(&f->changed, &f->waiters);
  while (!f->ack_ready)
    change(f);
  unlock(f);
  wait_pipe(f, "response", "waiting_senders");
  require(pipe_stat(f, "response", "sent_bytes") == 1);
  require(pipe_stat(f, "response", "buffered_bytes") == 1);
  lua_gc(f->main, LUA_GCCOLLECT);
  if (shutdown) {
    require(luaSC_shutdown(&f->scheduler) == LUA_TK_PENDING);
    require(!luaSC_complete(&f->tasks[0]) && !luaSC_complete(&f->tasks[1]));
  } else if (cancel) {
    require(luaTK_requeststop(&f->tasks[2].root) == LUA_OK);
    expect_stopped(f, 2);
    execute(f->main, "event:close(); response:close()");
  } else {
    lock(f);
    f->ack_release = 1;
    luaQ_wake(&f->changed, &f->waiters);
    unlock(f);
  }
  if (shutdown)
    expect_stopped(f, 2);
  else if (!cancel)
    expect_integer(f, 2, LUA_OK, total);
  require(pthread_join(thread, NULL) == 0);
  require(f->callback_status == (cancel || shutdown ? LUA_ERRRUN : LUA_OK));
  if (shutdown)
    require(strstr(f->error, "task stopped") != NULL);
  else if (cancel)
    require(strstr(f->error, "pipe is closed") != NULL);
  if (!cancel && !shutdown) {
    require(f->callback_value == total);
    require(pipe_stat(f, "event", "sent_bytes") == total);
    require(pipe_stat(f, "event", "received_bytes") == total);
    require(__atomic_load_n(&f->generated, __ATOMIC_RELAXED) == chunks);
    require(f->callback_parks != 0 && f->tasks[2].parks != 0);
  }
  require(pipe_stat(f, "event", "peak_bytes") == 1024);
  require(pipe_stat(f, "response", "peak_bytes") <= 4);
  require(pipe_stat(f, "event", "waiting_senders") == 0);
  require(pipe_stat(f, "response", "waiting_senders") == 0);
  require(f->peak < baseline + total / 2); /* cannot retain the whole message */
  require(f->scheduler.created == 3 && f->scheduler.native_peak == 2);
  unregister_callback(f);
  finish_blockers(f, shutdown);
  finish(f);
}

static void coroutine_allocations(struct fixture *f) {
  static const char *source =
      "local count=...; local threads={}; "
      "local function nest(n) if n==0 then return 1 end "
      "return 1+nest(n-1) end; "
      "for i=1,count do local co=coroutine.create(nest); threads[i]=co; "
      "local ok,result=coroutine.resume(co,24); assert(ok and result==25) "
      "end; return #threads";
  size_t baseline, requests;
  init(f);
  lua_gc(f->main, LUA_GCCOLLECT);
  lua_gc(f->main, LUA_GCSTOP);
  baseline = f->live;
  requests = f->allocations;
  submit(f, 0, source, 1024);
  expect_integer(f, 0, LUA_OK, 1024);
  require(f->allocations - requests < 512);
  lua_gc(f->main, LUA_GCCOLLECT);
  lua_gc(f->main, LUA_GCCOLLECT);
  require(f->live < baseline + 128 * 1024);

  /* Each coroutine fits even when the allocator refuses a whole slab. */
  f->request_limit = 3072;
  submit(f, 1, source, 64);
  expect_integer(f, 1, LUA_OK, 64);
  require(f->refused_slabs != 0);
  f->request_limit = 0;
  finish(f);
}

static int protected_driver(lua_State *L) {
  struct fixture *f = active;
  int blocked = lua_toboolean(L, 2);
  if (blocked) {
    lock(f);
    f->entered++;
    notify(f);
    while (!f->release[0])
      change(f);
    unlock(f);
    require(lua_gettop(L) == 3);
  }
  lua_pushvalue(L, 1);
  if (blocked)
    lua_pushvalue(L, 3);
  else
    lua_pushnil(L);
  lua_call(L, 1, 1);
  return 1;
}

static int protected_outer(lua_State *L) {
  int status;
  lua_pushcfunction(L, protected_driver);
  lua_pushvalue(L, 1);
  lua_pushvalue(L, 2);
  status = lua_pcall(L, 2, 1, 0);
  lua_pushinteger(L, status);
  return 2;
}

static void protected_native(struct fixture *f, int generational, int cancel) {
  lua_State *blocked;
  init(f);
  if (generational)
    lua_gc(f->main, LUA_GCGEN);
  foreign(f, "protected_outer", protected_outer);
  submit(f, 0,
         "local count=0; "
         "local function warm() count=count+1; return 17 end; "
         "for i=1,8 do local value,status=protected_outer(warm,false); "
         "assert(value==17 and status==0) end; assert(count==8); "
         "local yielded,ys=protected_outer(coroutine.yield,false); "
         "assert(ys==2 and yielded:find('attempt to yield')); "
         "local resumed,rs=protected_outer(function() return 23 end,false); "
         "assert(rs==0 and resumed==23); "
         "local closed=false; local value,status=protected_outer(function() "
         "local guard <close> = setmetatable({}, {__close=function() "
         "closed=true end}); error('nested error') end,false); "
         "assert(status==2 and closed and value:find('nested error')); "
         "value,status=protected_outer(function(t) count=count+1; "
         "return t[1]+1 end,true); "
         "assert(status==0 and count==9); return value",
         0);
  wait_for(f, &f->entered, 1);
  /* The nested frame is still active. A separate task gets the sole managed
   * slot, and the host can add a new root to the nested stack before GC. */
  submit(f, 1, "return 17", 0);
  expect_integer(f, 1, LUA_OK, 17);
  blocked = f->tasks[0].root.thread;
  require(lua_gettop(blocked) == 2);
  lua_newtable(blocked);
  lua_pushinteger(blocked, 41);
  lua_rawseti(blocked, -2, 1);
  lua_gc(f->main, LUA_GCCOLLECT);
  if (cancel)
    require(luaTK_requeststop(&f->tasks[0].root) == LUA_OK);
  release_blockers(f);
  if (cancel)
    expect_stopped(f, 0);
  else
    expect_integer(f, 0, LUA_OK, 42);
  require(f->scheduler.native_peak == 1);
  finish(f);
}

int main(int argc, char **argv) {
  struct fixture *f = test_aligned_calloc(_Alignof(struct fixture), sizeof(*f));
  require(f != NULL && argc == 2);
  if (strcmp(argv[1], "affinity") == 0)
    affinity(f, NO_CANCEL, 0);
  else if (strcmp(argv[1], "completion_waiters") == 0)
    completion_waiters(f);
  else if (strncmp(argv[1], "protected_", 10) == 0)
    protected_native(f, strcmp(argv[1], "protected_incremental") != 0,
                     strcmp(argv[1], "protected_cancel") == 0);
  else if (strcmp(argv[1], "affinity_cancel") == 0)
    affinity(f, CANCEL_OWNER, 0);
  else if (strcmp(argv[1], "native_route_cancel") == 0)
    affinity(f, CANCEL_PROBE, 0);
  else if (strcmp(argv[1], "native_route_grow_cleanup") == 0)
    affinity(f, GROW_CLEANUP, 0);
  else if (strcmp(argv[1], "opaque_wait") == 0)
    affinity(f, NO_CANCEL, 1);
  else if (strcmp(argv[1], "opaque_cancel") == 0)
    affinity(f, CANCEL_OWNER, 1);
  else if (strcmp(argv[1], "foreign_fairness") == 0)
    callback_fairness(f, 0);
  else if (strcmp(argv[1], "opaque_fairness") == 0)
    callback_fairness(f, 1);
  else if (strcmp(argv[1], "callback_identity") == 0)
    callback_identity(f);
  else if (strcmp(argv[1], "callback_stack_reserve") == 0)
    callback_stack_reserve(f, 0);
  else if (strcmp(argv[1], "callback_stack_reserve_generational") == 0)
    callback_stack_reserve(f, 1);
  else if (strcmp(argv[1], "callback_gc_budget") == 0)
    callback_gc_budget(f, 0);
  else if (strcmp(argv[1], "callback_gc_budget_generational") == 0)
    callback_gc_budget(f, 1);
  else if (strcmp(argv[1], "callback_page_reserve") == 0)
    callback_page_reserve(f);
  else if (strcmp(argv[1], "callback_dispatch") == 0)
    callback_dispatch(f, 0);
  else if (strcmp(argv[1], "callback_release_window") == 0)
    callback_dispatch(f, 1);
  else if (strcmp(argv[1], "native_standby") == 0)
    native_standby(f);
  else if (strcmp(argv[1], "native_wake_single") == 0)
    native_wakes(f, 1);
  else if (strcmp(argv[1], "native_wake_batch") == 0)
    native_wakes(f, 2);
  else if (strcmp(argv[1], "standby_lua_queue") == 0)
    standby_lua_queue(f);
  else if (strcmp(argv[1], "stream") == 0)
    streaming(f, 0, 0);
  else if (strcmp(argv[1], "stream_cancel") == 0)
    streaming(f, 1, 0);
  else if (strcmp(argv[1], "stream_shutdown") == 0)
    streaming(f, 0, 1);
  else if (strcmp(argv[1], "coroutine_allocations") == 0)
    coroutine_allocations(f);
  else
    callbacks(f, argv[1]);
  free(f);
  return 0;
}
