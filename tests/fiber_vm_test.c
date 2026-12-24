#define _GNU_SOURCE
#include "private/aligned.h"
#include "private/context.h"
#include <fenv.h>
#include <lauxlib.h>
#include <ldo.h>
#include <lroots.h>
#include <lscheduler.h>
#include <lstring.h>
#include <lua.h>
#include <lualib.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

enum { TASKS = 8, CARRIERS = 2 };
enum task_state { RUNNABLE, RUNNING, FINISHED };
struct pool;
struct task {
  struct pool *pool;
  struct test_fiber fiber;
  lua_State *state;
  enum task_state status;
  LuaWorldScope world;
  uintptr_t parked_stack;
  int id;
  int worker;
  int target;
  int last_worker;
  int first_park;
  int terminal;
  int lua_status;
  int results;
  int rounding;
  unsigned polls;
  unsigned migrations;
  unsigned native_skips;
  unsigned native_checks;
};
struct worker {
  struct pool *pool;
  struct test_context context;
  int id;
  int cpu;
  unsigned dispatches;
};
struct pool {
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  struct task tasks[TASKS];
  struct worker workers[CARRIERS];
  lua_State *main;
  int parked;
  unsigned first_dispatches;
  int run;
  int done;
  int stop;
  size_t live_bytes;
  size_t allocations;
  pthread_t failing_carrier;
  unsigned failures_left;
  unsigned failures;
};
static __thread int native_marker;

static void verify_rounding(int expected) {
#if defined(__x86_64__)
  unsigned mxcsr;
  unsigned short control;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  __asm__ volatile("fnstcw %0" : "=m"(control));
  if ((control & 0xc00U) != (unsigned)expected ||
      ((mxcsr >> 3) & 0xc00U) != (unsigned)expected)
    abort();
#else
  if (fegetround() != expected)
    abort();
#endif
}

static void check(int status) {
  if (status != 0)
    abort();
}

static void *allocate(void *user, void *pointer, size_t old_size, size_t size) {
  struct pool *pool = user;
  void *replacement;
  int reject;
  if (pointer == NULL)
    old_size = 0;
  if (size == 0) {
    pool->live_bytes -= old_size;
    free(pointer);
    return NULL;
  }
  check(pthread_mutex_lock(&pool->mutex));
  reject = pool->failures_left != 0 && size > old_size &&
           pthread_equal(pool->failing_carrier, pthread_self());
  if (reject) {
    pool->failures_left--;
    pool->failures++;
  }
  check(pthread_mutex_unlock(&pool->mutex));
  if (reject)
    return NULL;
  replacement = malloc(size);
  if (replacement != NULL) {
    if (pointer != NULL) {
      memcpy(replacement, pointer, old_size < size ? old_size : size);
      free(pointer);
    }
    pool->live_bytes = pool->live_bytes - old_size + size;
    pool->allocations++;
  }
  return replacement;
}

static int migratable(lua_State *state) {
  CallInfo *frame;
  if (luaQ_current()->native_depth != 0 || state->native_depth != 0 ||
      state->world_depth != 0)
    return 0;
  for (frame = state->ci; frame != &state->base_ci; frame = frame->previous)
    if (!isLua(frame))
      return 0;
  return 1;
}

static void poll(lua_State *state, void *user) {
  struct task *task = user;
  LuaThreadContext *outgoing;
  if (luaX_context(state) != &task->fiber.native ||
      luaX_execution(state) != &task->fiber.execution ||
      luaX_token(state) != &task->fiber.native)
    abort();
  verify_rounding(task->rounding);
  if (!migratable(state)) {
    task->native_skips++;
    return;
  }
  if (task->last_worker >= 0 && task->last_worker != task->worker)
    task->migrations++;
  task->last_worker = task->worker;
  task->polls++;
  if (task->polls == 1) {
    task->parked_stack = (uintptr_t)state->stack.p;
    if (task->id < CARRIERS) {
      /* These two dispatchers retain their respective state
       * gates/participation. */
      struct pool *pool = task->pool;
      check(pthread_mutex_lock(&pool->mutex));
      if (++pool->first_dispatches == CARRIERS)
        check(pthread_cond_broadcast(&pool->changed));
      while (pool->first_dispatches < CARRIERS)
        check(pthread_cond_wait(&pool->changed, &pool->mutex));
      check(pthread_mutex_unlock(&pool->mutex));
    }
  }
  outgoing = luaE_threadcontext();
  task->world = luaW_detach(state);
  check(test_register_pause(&task->fiber));
  luaD_rebindexecution(&task->fiber.execution);
  luaW_attach(state, task->world);
  if (luaE_threadcontext() == outgoing ||
      luaE_getnativestackcontext() != &task->fiber.native ||
      luaX_context(state) != &task->fiber.native ||
      luaX_token(state) != &task->fiber.native)
    abort();
  verify_rounding(task->rounding);
}

static int pinned(lua_State *state) {
  struct task *task = state->state_poll_context;
  pthread_t carrier = pthread_self();
  native_marker = task->id + 1;
  lua_pushvalue(state, 1);
  if (lua_pcall(state, 0, 1, 0) != LUA_OK ||
      lua_tointeger(state, -1) != 8002000 ||
      !pthread_equal(pthread_self(), carrier) || native_marker != task->id + 1)
    abort();
  task->native_checks++;
  return 1;
}

static int fail_allocation(lua_State *state) {
  struct task *task = state->state_poll_context;
  check(pthread_mutex_lock(&task->pool->mutex));
  task->pool->failing_carrier = pthread_self();
  task->pool->failures_left = 2;
  check(pthread_mutex_unlock(&task->pool->mutex));
  (void)lua_newuserdatauv(state, 4096, 0);
  abort();
}

static void task_entry(void *user) {
  struct task *task = user;
  LuaNativeRoot root;
  TValue value;
  Udata *sentinel;
  unsigned *payload;
  check(fesetround(task->rounding));
  /* This object has no Lua stack/registry reference; its only root is on the
   * retained native stack through collection, migration and error recovery. */
  luaX_lockstate(task->state);
  luaR_pushroot(task->state, &root);
  sentinel = luaS_newudata(task->state, 2 * sizeof(unsigned), 0);
  payload = (unsigned *)getudatamem(sentinel);
  payload[0] = 0x1234abcdU;
  payload[1] = (unsigned)task->id;
  setuvalue(task->state, &value, sentinel);
  luaR_setroot(task->state, &root, &value);
  luaX_unlockstate(task->state);
  task->lua_status = lua_resume(task->state, NULL, 1, &task->results);
  luaX_lockstate(task->state);
  payload = (unsigned *)getudatamem(uvalue(&root.value));
  if (task->state->native_roots != &root || payload[0] != 0x1234abcdU ||
      payload[1] != (unsigned)task->id)
    abort();
  luaR_poproot(task->state, &root);
  luaX_unlockstate(task->state);
  verify_rounding(task->rounding);
  if (task->state->native_depth != 0 || task->state->native_roots != NULL ||
      task->state->object_scopes != NULL || task->fiber.native.overflow != 0)
    abort();
  task->terminal = 1;
  test_fiber_pause(&task->fiber);
  abort();
}

static void *worker_entry(void *user) {
  struct worker *worker = user;
  struct pool *pool = worker->pool;
  unsigned cursor = 0;
  int original_rounding = fegetround();
#if defined(__linux__)
  if (worker->cpu >= 0) {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    CPU_SET(worker->cpu, &allowed);
    check(pthread_setaffinity_np(pthread_self(), sizeof(allowed), &allowed));
  }
#endif
  for (;;) {
    struct task *task = NULL;
    unsigned searched;
    check(pthread_mutex_lock(&pool->mutex));
    while (!pool->stop && task == NULL) {
      for (searched = 0; searched < TASKS; ++searched) {
        struct task *candidate = &pool->tasks[(cursor + searched) % TASKS];
        if (candidate->status == RUNNABLE && candidate->target == worker->id &&
            (pool->run || !candidate->first_park)) {
          task = candidate;
          cursor = (cursor + searched + 1) % TASKS;
          task->status = RUNNING;
          task->worker = worker->id;
          break;
        }
      }
      if (task == NULL)
        check(pthread_cond_wait(&pool->changed, &pool->mutex));
    }
    if (pool->stop) {
      check(pthread_mutex_unlock(&pool->mutex));
      break;
    }
    check(pthread_mutex_unlock(&pool->mutex));
    worker->dispatches++;
    test_fiber_resume(&task->fiber, &worker->context);
    verify_rounding(original_rounding);
    if (luaE_getnativestackcontext() != &luaE_threadcontext()->native)
      abort();
    /* Publish only after the complete context has returned to this carrier. */
    check(pthread_mutex_lock(&pool->mutex));
    if (task->terminal) {
      task->status = FINISHED;
      if (++pool->done == TASKS)
        pool->stop = 1;
    } else {
      if (!task->first_park) {
        task->first_park = 1;
        pool->parked++;
      }
      task->target = 1 - worker->id;
      task->status = RUNNABLE;
    }
    check(pthread_cond_broadcast(&pool->changed));
    check(pthread_mutex_unlock(&pool->mutex));
  }
  return NULL;
}

static int exercise_vm(int generational) {
  static const char source[] =
      "local token=7; return function(id) "
      "if id<2 then while shared.ready~=true do end end; "
      "local sum=0; for i=1,1500 do "
      "local t={i,id}; sum=sum+t[1]; shared[id]=sum; "
      "if id%2==0 then token=i%2==0 and 7 or 'word' end; "
      "local v=token; assert(v==7 or v=='word') end; "
      "assert(pinned(function() local n=0; for i=1,4000 do n=n+i end; "
      "return n end)==8002000); "
      "if id==6 then shared.ready=true end; "
      "if id==2 then error('expected migrated task error') end; "
      "if id==3 then fail_allocation() end; "
      "if id==7 then local t; t=setmetatable({}, {__index=function(self,k) "
      "return self[k]+1 end}); return t.missing end; return sum,id end";
  struct pool *pool = test_aligned_calloc(_Alignof(struct pool), sizeof(*pool));
  pthread_t carriers[CARRIERS];
#if defined(__linux__)
  cpu_set_t allowed;
  int cpus[CARRIERS] = {-1, -1};
  int found = 0;
#endif
  int i, failed = 0;
  if (pool == NULL)
    abort();
  check(pthread_mutex_init(&pool->mutex, NULL));
  check(pthread_cond_init(&pool->changed, NULL));
  pool->main = lua_newstate(allocate, pool, 0);
  if (pool->main == NULL)
    abort();
  luaL_openlibs(pool->main);
  lua_pushcfunction(pool->main, pinned);
  lua_setglobal(pool->main, "pinned");
  lua_pushcfunction(pool->main, fail_allocation);
  lua_setglobal(pool->main, "fail_allocation");
  lua_newtable(pool->main);
  lua_setglobal(pool->main, "shared");
  if (generational)
    (void)lua_gc(pool->main, LUA_GCGEN);
  (void)lua_gc(pool->main, LUA_GCSTOP);
  if (luaL_loadstring(pool->main, source) != LUA_OK ||
      lua_pcall(pool->main, 0, 1, 0) != LUA_OK)
    abort();
  for (i = 0; i < TASKS; ++i) {
    struct task *task = &pool->tasks[i];
    task->pool = pool;
    task->id = i;
    task->target = i % CARRIERS;
    task->last_worker = -1;
    task->rounding = i % 2 ? FE_DOWNWARD : FE_UPWARD;
    task->state = lua_newthread(pool->main);
    lua_pushvalue(pool->main, 1);
    lua_xmove(pool->main, task->state, 1);
    lua_pushinteger(task->state, i);
    luaX_lockstate(task->state);
    if (!luaD_growstack(task->state, 4096, 0))
      abort();
    luaX_unlockstate(task->state);
    task->state->state_poll = poll;
    task->state->state_poll_context = task;
    task->state->poll_remaining = 1;
    check(test_fiber_create(&task->fiber, task_entry, task));
  }
#if defined(__linux__)
  if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0)
    for (i = 0; i < CPU_SETSIZE && found < CARRIERS; ++i)
      if (CPU_ISSET(i, &allowed))
        cpus[found++] = i;
#endif
  for (i = 0; i < CARRIERS; ++i) {
    pool->workers[i].pool = pool;
    pool->workers[i].id = i;
#if defined(__linux__)
    pool->workers[i].cpu = cpus[i];
#endif
    check(pthread_create(&carriers[i], NULL, worker_entry, &pool->workers[i]));
  }
  check(pthread_mutex_lock(&pool->mutex));
  while (pool->parked != TASKS)
    check(pthread_cond_wait(&pool->changed, &pool->mutex));
  check(pthread_mutex_unlock(&pool->mutex));
  (void)lua_gc(pool->main, LUA_GCCOLLECT);
  for (i = 0; i < TASKS; ++i)
    if (pool->tasks[i].state->native_depth != 1 ||
        (uintptr_t)pool->tasks[i].state->stack.p == pool->tasks[i].parked_stack)
      abort();
  (void)lua_gc(pool->main, LUA_GCRESTART);
  check(pthread_mutex_lock(&pool->mutex));
  pool->run = 1;
  check(pthread_cond_broadcast(&pool->changed));
  check(pthread_mutex_unlock(&pool->mutex));
  for (i = 0; i < CARRIERS; ++i)
    check(pthread_join(carriers[i], NULL));
  for (i = 0; i < TASKS; ++i) {
    struct task *task = &pool->tasks[i];
    int expected =
        i == 3 ? LUA_ERRMEM : (i == 2 || i == 7 ? LUA_ERRRUN : LUA_OK);
    failed |= task->lua_status != expected || task->migrations == 0 ||
              task->migrations + 1 != task->polls || task->polls < 2 ||
              task->native_skips == 0 || task->native_checks != 1;
    if (task->lua_status == LUA_OK)
      failed |= task->results != 2 ||
                lua_tointeger(task->state, -2) != 1125750 ||
                lua_tointeger(task->state, -1) != i;
    else if (i == 2)
      failed |= strstr(lua_tostring(task->state, -1),
                       "expected migrated task error") == NULL;
    else if (i == 7)
      failed |=
          strstr(lua_tostring(task->state, -1), "C stack overflow") == NULL;
    if (failed)
      fprintf(stderr,
              "task %d: status=%d polls=%u migrations=%u native skips=%u "
              "checks=%u\n",
              i, task->lua_status, task->polls, task->migrations,
              task->native_skips, task->native_checks);
    task->state->state_poll = NULL;
    task->state->state_poll_context = NULL;
    (void)lua_closethread(task->state, NULL);
    lua_settop(task->state, 0);
    if (luaL_loadstring(task->state, "return 42") != LUA_OK ||
        lua_resume(task->state, NULL, 0, &task->results) != LUA_OK ||
        lua_tointeger(task->state, -1) != 42 ||
        luaX_boundcontext(task->state) != NULL)
      abort();
    test_fiber_destroy(&task->fiber);
  }
  failed |= pool->failures != 2 || pool->failures_left != 0;
  for (i = 0; i < CARRIERS; ++i)
    failed |= pool->workers[i].dispatches <= TASKS / CARRIERS;
  lua_getglobal(pool->main, "shared");
  for (i = 0; i < TASKS; ++i) {
    lua_rawgeti(pool->main, -1, i);
    failed |= lua_tointeger(pool->main, -1) != 1125750;
    lua_pop(pool->main, 1);
  }
  lua_close(pool->main);
  failed |= pool->live_bytes != 0;
  check(pthread_cond_destroy(&pool->changed));
  check(pthread_mutex_destroy(&pool->mutex));
  free(pool);
  if (!failed)
    printf("fiber VM: eight tasks, two reused carriers, forced migration and "
           "recovery\n");
  return failed;
}

static char *expected_guard;

static void guard_fault(int number, siginfo_t *info, void *context) {
  (void)context;
  if (info->si_addr != __atomic_load_n(&expected_guard, __ATOMIC_RELAXED))
    _exit(78);
#if defined(__APPLE__)
  if (number == SIGBUS)
    _exit(77);
#endif
  _exit(number == SIGSEGV ? 77 : 78);
}

static void check_guards(const LuaFiber *fiber) {
  if (fiber->stack.size != 128U * 1024U) {
    fprintf(stderr, "task stack %zu bytes, expected 128 KiB\n",
            fiber->stack.size);
    abort();
  }
  for (int side = 0; side < 2; ++side) {
    pid_t child = fork();
    int status;
    if (child == 0) {
      struct sigaction action = {0};
      char *guard =
          side ? fiber->stack.base + fiber->stack.size : fiber->stack.base - 1;
      __atomic_store_n(&expected_guard, guard, __ATOMIC_RELAXED);
      action.sa_sigaction = guard_fault;
      action.sa_flags = SA_SIGINFO;
      if (sigemptyset(&action.sa_mask) || sigaction(SIGSEGV, &action, NULL))
        _exit(79);
#if defined(__APPLE__)
      if (sigaction(SIGBUS, &action, NULL))
        _exit(79);
#endif
      *(volatile char *)guard = 1;
      _exit(0);
    }
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 77)
      abort();
  }
}

static int exercise_guards(void) {
  struct test_fiber fiber;
  struct rlimit cores = {0, 0};
  check(setrlimit(RLIMIT_CORE, &cores));
  check(test_fiber_create(&fiber, NULL, NULL));
  check_guards(&fiber);
  LuaFiberStack stack = luaCT_release(&fiber);
  check(luaCT_create(&fiber, stack, NULL, NULL));
  check_guards(&fiber);
  test_fiber_destroy(&fiber);
  /* The first, middle and last issued stacks must retain independent guard
   * pages even after the unused suffix and a neighbour have been unmapped. */
  LuaStackReserve reserve = {0};
  LuaFiber issued[3];
  for (unsigned i = 0; i < 3; ++i) {
    stack = luaCT_takestack(&reserve);
    check(stack.mapping == NULL);
    check(luaCT_create(&issued[i], stack, NULL, NULL));
    check_guards(&issued[i]);
  }
  luaCT_freereserve(&reserve);
  test_fiber_destroy(&issued[1]);
  check_guards(&issued[0]);
  check_guards(&issued[2]);
  test_fiber_destroy(&issued[0]);
  test_fiber_destroy(&issued[2]);
  return 0;
}

static int exercise_stack_cache(void) {
  enum { BATCH = LUA_SCHEDULER_IDLE_STACKS + 1 };
  LuaScheduler scheduler = {0};
  LuaSchedulerConfig config = {.slots = 2, .carriers = 3, .native_limit = 1};
  void *mappings[BATCH];
  lua_State *L = luaL_newstate();
  if (L == NULL)
    abort();
  check(!lua_checkstack(L, BATCH + 1));
  check(luaSC_init(L, &scheduler, &config));
  for (unsigned round = 0; round < 2; ++round) {
    LuaScheduledTask *tasks =
        test_aligned_calloc(_Alignof(LuaScheduledTask), BATCH * sizeof(*tasks));
    check(tasks == NULL);
    unsigned count = round == 0 ? BATCH : LUA_SCHEDULER_IDLE_STACKS;
    for (unsigned i = 0; i < count; ++i) {
      lua_State *thread = lua_newthread(L);
      check(luaL_loadstring(thread, "return ..."));
      lua_pushinteger(thread, round * BATCH + i);
      check(luaSC_submit(&scheduler, &tasks[i], thread, 1));
      void *mapping = tasks[i].fiber.stack.mapping;
      if (round == 0) {
        for (unsigned j = 0; j < i; ++j)
          check(mapping == mappings[j]);
        mappings[i] = mapping;
      } else {
        check(mapping != mappings[count - i - 1]);
      }
    }
    for (unsigned i = 0; i < count; ++i) {
      int status, results;
      luaSC_wait(&tasks[i]);
      check(luaSC_collect(L, &tasks[i], &status, &results));
      check(status != LUA_OK || results != 1 || !lua_isinteger(L, -1));
      check(lua_tointeger(L, -1) != round * BATCH + i);
      lua_pop(L, 1);
    }
    free(tasks);
    check(scheduler.idle_stack_count != LUA_SCHEDULER_IDLE_STACKS);
    lua_settop(L, 0);
    lua_gc(L, LUA_GCCOLLECT);
  }
  check(luaSC_shutdown(&scheduler));
  check(luaSC_destroy(L, &scheduler));
  check(scheduler.idle_stack_count != 0);
  lua_close(L);
  return 0;
}

struct boundary_fixture {
  struct test_fiber owner, intruder;
  struct test_context carrier;
  lua_State *state;
  int parked;
};
static void park_boundary(lua_State *state, void *argument) {
  struct boundary_fixture *fixture = argument;
  (void)luaW_detach(state);
  fixture->parked = 1;
  test_fiber_pause(&fixture->owner);
  _exit(92);
}
static void boundary_owner(void *argument) {
  struct boundary_fixture *fixture = argument;
  luaX_lockstate(fixture->state);
  (void)luaD_rawrunprotected(fixture->state, park_boundary, fixture);
  /* Reaching here means a different execution stole this jump buffer. */
  _exit(91);
}
static void boundary_intruder(void *argument) {
  struct boundary_fixture *fixture = argument;
  lua_pushliteral(fixture->state, "foreign task error");
  (void)lua_error(fixture->state);
  _exit(93);
}
static int exercise_execution_boundary(void) {
  struct rlimit cores = {0, 0};
  pid_t child;
  int status;
  check(setrlimit(RLIMIT_CORE, &cores));
  child = fork();
  if (child == 0) {
    struct boundary_fixture fixture;
    memset(&fixture, 0, sizeof(fixture));
    fixture.state = luaL_newstate();
    if (fixture.state == NULL)
      _exit(94);
    check(test_fiber_create(&fixture.owner, boundary_owner, &fixture));
    check(test_fiber_create(&fixture.intruder, boundary_intruder, &fixture));
    test_fiber_resume(&fixture.owner, &fixture.carrier);
    if (!fixture.parked)
      _exit(95);
    /* Same physical carrier, distinct logical executions and native stacks. */
    test_fiber_resume(&fixture.intruder, &fixture.carrier);
    _exit(96);
  }
  if (child < 0 || waitpid(child, &status, 0) != child)
    abort();
  return !WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT;
}

int main(int argc, char **argv) {
  if (argc != 2)
    return 2;
  if (strcmp(argv[1], "guards") == 0)
    return exercise_guards();
  if (strcmp(argv[1], "cache") == 0)
    return exercise_stack_cache();
  if (strcmp(argv[1], "execution_boundary") == 0)
    return exercise_execution_boundary();
  if (strcmp(argv[1], "incremental") == 0)
    return exercise_vm(0);
  if (strcmp(argv[1], "generational") == 0)
    return exercise_vm(1);
  return 2;
}
