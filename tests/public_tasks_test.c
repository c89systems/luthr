#define _GNU_SOURCE
#include <luthr/tasks.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef LUTHR_TEST_DRAIN_READ
#include <errno.h>
#include <unistd.h>
#endif

#define require(c)                                                             \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                  \
      abort();                                                                 \
    }                                                                          \
  } while (0)

struct fixture;
struct context {
  struct fixture *fixture;
  unsigned id, calls, traces;
  int replace, block;
};
struct fixture {
  luthr_lua_runtime *runtime;
  luthr_lua_scheduler *scheduler;
  luthr_lua_state *state;
  luthr_lua_task *tasks[4];
  luthr_lua_callback *callback;
  struct context contexts[2];
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  unsigned entered, release;
  luthr_lua_runtime_status warning_trace_status;
  size_t live, allocations;
  unsigned failing, failed;
  size_t fail_size;
  int allocating;
};
struct invocation {
  struct fixture *fixture;
  int argument, value, lua_status;
  luthr_lua_runtime_status status;
  char error[128];
};
static struct fixture *active;

static void *allocate(void *context, size_t size) {
  struct fixture *f = context;
  void *block;
  require(!f->allocating);
  f->allocating = 1;
  f->allocations++;
  if (f->failing != 0 && size >= f->fail_size) {
    f->failing--;
    f->failed++;
    f->allocating = 0;
    return NULL;
  }
  block = malloc(size);
  if (block != NULL)
    f->live += size;
  f->allocating = 0;
  return block;
}
static void deallocate(void *context, void *block, size_t size) {
  struct fixture *f = context;
  require(!f->allocating && f->live >= size);
  f->allocating = 1;
  f->live -= size;
  free(block);
  f->allocating = 0;
}
static void lock(struct fixture *f) {
  require(pthread_mutex_lock(&f->mutex) == 0);
}
static void unlock(struct fixture *f) {
  require(pthread_mutex_unlock(&f->mutex) == 0);
}
static void change(struct fixture *f) {
  require(pthread_cond_wait(&f->changed, &f->mutex) == 0);
}
static void signal_change(struct fixture *f) {
  require(pthread_cond_broadcast(&f->changed) == 0);
}
static unsigned integer(luthr_lua_state *L, int index) {
  luthr_lua_integer value = luthr_lua_tointeger(L, index);
  require(value.high == 0);
  return value.low;
}
static void push_integer(luthr_lua_state *L, unsigned value) {
  luthr_lua_pushinteger(L, luthr_lua_integer_make(0, value));
}
static int block_in(luthr_lua_state *L, struct fixture *f) {
  lock(f);
  f->entered++;
  signal_change(f);
  while (!f->release)
    change(f);
  unlock(f);
  push_integer(L, 42);
  return 1;
}
static int block(luthr_lua_state *L) { return block_in(L, active); }

static int block_in_task(luthr_lua_state *L) {
  struct fixture *f = luthr_lua_task_context(L);
  require(f != NULL);
  return block_in(L, f);
}
static int context_id(luthr_lua_state *L) {
  struct context *context = luthr_lua_runtime_context_from_state(L);
  require(context == luthr_lua_task_context(L));
  require(context != NULL && context->id == integer(L, 1));
  lock(context->fixture);
  context->calls++;
  unlock(context->fixture);
  push_integer(L, 42);
  return 1;
}
static int nested_facade(luthr_lua_state *L) {
  struct fixture *f = active;
  const unsigned char source[] = "context_id(1); while true do end";
  require(luthr_lua_task_context(L) == &f->contexts[0]);
  (void)block(L);
  require(luthr_lua_runtime_run_buffer(f->runtime, source, sizeof(source) - 1,
                                       "=nested-facade", 0, NULL,
                                       0) == LUTHR_LUA_RUNTIME_ERR_LIMIT);
  require(luthr_lua_task_context(L) == &f->contexts[0]);
  push_integer(L, 42);
  return 1;
}
static int big_allocation(luthr_lua_state *L) {
  (void)luthr_lua_newuserdatauv(L, 16384, 0);
  return 0;
}
static int resume_raw(luthr_lua_state *L) {
  luthr_lua_state *child = luthr_lua_tothread(L, 1);
  int results, status;
  require(child != NULL);
  status = luthr_lua_resume(child, L, 0, &results);
  push_integer(L, (unsigned)status);
  return 1;
}
static int pinned(luthr_lua_state *L) {
  luthr_lua_carrier_pin *pin;
  pthread_t carrier = pthread_self();
  int status;
  require(luthr_lua_carrier_pin_new(L, &pin) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_carrier_pin_owner(pin));
  luthr_lua_pushvalue(L, 1);
  status = luthr_lua_pcall(L, 0, 1, 0);
  require(pthread_equal(carrier, pthread_self()) &&
          luthr_lua_carrier_pin_owner(pin));
  require(luthr_lua_carrier_unpin(L, pin) == LUTHR_LUA_RUNTIME_OK);
  if (status != LUTHR_LUA_OK)
    return luthr_lua_error(L);
  return 1;
}
static void trace(void *data, const luthr_lua_runtime_trace_event *event) {
  struct context *context = data;
  struct fixture *f = context->fixture;
  require(event != NULL && event->line > 0 && event->source_size != 0);
  require(luthr_lua_runtime_state(f->runtime) == NULL);
  require(luthr_lua_runtime_set_global_integer(f->runtime, "forbidden", 1) ==
          LUTHR_LUA_RUNTIME_ERR_ARG);
  lock(f);
  context->traces++;
  if (context->block) {
    f->entered++;
    signal_change(f);
    while (!f->release)
      change(f);
  }
  unlock(f);
  if (context->replace) {
    context->replace = 0;
    require(luthr_lua_runtime_set_trace_callback(f->runtime, NULL, NULL) ==
            LUTHR_LUA_RUNTIME_OK);
  }
}
static void execute(struct fixture *f, const char *source) {
  require(luthr_lua_l_dostring(f->state, source) == LUTHR_LUA_OK);
  luthr_lua_settop(f->state, 0);
}
static void init_config(struct fixture *f,
                        const luthr_lua_scheduler_config *config) {
  luthr_lua_runtime_allocator_config allocator;
  memset(&allocator, 0, sizeof(allocator));
  allocator.user = f;
  allocator.alloc_fn = allocate;
  allocator.free_fn = deallocate;
  require(luthr_lua_runtime_new_with_allocator(&f->runtime, &allocator) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_runtime_openlibs(f->runtime) == LUTHR_LUA_RUNTIME_OK);
  f->state = luthr_lua_runtime_state(f->runtime);
  require(f->state != NULL);
  require(pthread_mutex_init(&f->mutex, NULL) == 0);
  require(pthread_cond_init(&f->changed, NULL) == 0);
  active = f;
  f->contexts[0].fixture = f->contexts[1].fixture = f;
  f->contexts[0].id = 0;
  f->contexts[1].id = 1;
  luthr_lua_runtime_set_context(f->runtime, &f->contexts[0]);
  luthr_lua_register(f->state, "block", block);
  luthr_lua_register(f->state, "context_id", context_id);
  luthr_lua_register(f->state, "allocate_big", big_allocation);
  luthr_lua_register(f->state, "resume_raw", resume_raw);
  require(luthr_lua_scheduler_new(f->state, config, &f->scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
}
static void init(struct fixture *f, int automatic) {
  luthr_lua_scheduler_config config;
  memset(&config, 0, sizeof(config));
  config.parallelism = 2;
  config.carrier_limit = 4;
  config.native_limit = 2;
  config.callback_limit = 2;
  config.quantum_instructions = 1024;
  init_config(f, automatic ? NULL : &config);
}
static void finish(struct fixture *f) {
  require(luthr_lua_scheduler_free(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_runtime_free(f->runtime);
  require(f->live == 0);
  require(pthread_cond_destroy(&f->changed) == 0);
  require(pthread_mutex_destroy(&f->mutex) == 0);
}
static void submit(struct fixture *f, unsigned i, const char *source,
                   const luthr_lua_task_options *options) {
  require(luthr_lua_task_submit_buffer(
              f->scheduler, (const unsigned char *)source, strlen(source),
              "=public-task", options, &f->tasks[i]) == LUTHR_LUA_RUNTIME_OK);
}
static luthr_lua_task_result await(struct fixture *f, unsigned i,
                                   luthr_lua_runtime_status expected) {
  luthr_lua_task_result result;
  require(luthr_lua_task_wait(f->tasks[i], 5000, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  if (result.status != expected)
    fprintf(stderr, "task outcome %d, expected %d: %s\n", (int)result.status,
            (int)expected, luthr_lua_task_error(f->tasks[i]));
  require(result.status == expected);
  return result;
}
static void discard(struct fixture *f, unsigned i) {
  luthr_lua_task_result result;
  require(luthr_lua_task_collect(f->tasks[i], NULL, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_free(f->tasks[i]) == LUTHR_LUA_RUNTIME_OK);
  f->tasks[i] = NULL;
}
static void release_block(struct fixture *f) {
  lock(f);
  f->release = 1;
  signal_change(f);
  unlock(f);
}
static void entered(struct fixture *f) {
  lock(f);
  while (f->entered == 0)
    change(f);
  unlock(f);
}

#ifdef LUTHR_TEST_DRAIN_READ
/* Complete a second task after the kernel consumes the notification, but
 * before drain can rearm it. Only the host reads the scheduler descriptor. */
static int drain_fd = -1;
ssize_t __real_read(int fd, void *buffer, size_t size);
ssize_t __wrap_read(int fd, void *buffer, size_t size) {
  ssize_t count = __real_read(fd, buffer, size);
  if (count > 0 && fd == __atomic_load_n(&drain_fd, __ATOMIC_ACQUIRE)) {
    int saved = errno;
    __atomic_store_n(&drain_fd, -1, __ATOMIC_RELEASE);
    release_block(active);
    await(active, 1, LUTHR_LUA_RUNTIME_OK);
    errno = saved;
  }
  return count;
}

static void drain_window(struct fixture *f, struct pollfd *descriptor) {
  luthr_lua_task_result result;
  luthr_lua_runtime_status status;
  unsigned i;
  submit(f, 1, "return block()", NULL);
  entered(f);
  submit(f, 0, "return 42", NULL);
  require(poll(descriptor, 1, 5000) == 1 && (descriptor->revents & POLLIN));
  __atomic_store_n(&drain_fd, descriptor->fd, __ATOMIC_RELEASE);
  require(luthr_lua_scheduler_drain(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(__atomic_load_n(&drain_fd, __ATOMIC_ACQUIRE) == -1);
  for (i = 0; i < 2; i++) {
    require(luthr_lua_task_poll(f->tasks[i], &result) == LUTHR_LUA_RUNTIME_OK);
    require(result.status == LUTHR_LUA_RUNTIME_OK && result.result_count == 1);
    discard(f, i);
  }
  /* The following completion must wake a host that has finished polling. */
  submit(f, 0, "return 43", NULL);
  do {
    require(poll(descriptor, 1, 5000) == 1 && (descriptor->revents & POLLIN));
    require(luthr_lua_scheduler_drain(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
    status = luthr_lua_task_poll(f->tasks[0], &result);
  } while (status == LUTHR_LUA_RUNTIME_PENDING);
  require(status == LUTHR_LUA_RUNTIME_OK);
  require(result.status == LUTHR_LUA_RUNTIME_OK);
  discard(f, 0);
}
#endif

/* A host drains once and polls every handle. If it misses a completion
 * racing the drain, the descriptor must become readable again. */
static void notifications(struct fixture *f) {
  struct pollfd descriptor;
  unsigned pass, i;
  init(f, 0);
  descriptor.fd = luthr_lua_scheduler_fd(f->scheduler);
  descriptor.events = POLLIN;
#ifdef LUTHR_TEST_DRAIN_READ
  drain_window(f, &descriptor);
#endif
  for (pass = 0; pass < 32; pass++) {
    unsigned pending = 4;
    execute(f, "gate = coroutine.channel()");
    for (i = 0; i < 4; i++)
      submit(f, i, "gate:recv(); coroutine.yield(); return 42", NULL);
    execute(f, "gate:close()");
    while (pending != 0) {
      require(poll(&descriptor, 1, 5000) == 1 && (descriptor.revents & POLLIN));
      require(luthr_lua_scheduler_drain(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
      for (i = 0; i < 4; i++) {
        luthr_lua_task_result result;
        luthr_lua_runtime_status status;
        if (f->tasks[i] == NULL)
          continue;
        status = luthr_lua_task_poll(f->tasks[i], &result);
        if (status == LUTHR_LUA_RUNTIME_PENDING)
          continue;
        require(status == LUTHR_LUA_RUNTIME_OK);
        require(result.status == LUTHR_LUA_RUNTIME_OK &&
                result.result_count == 1);
        discard(f, i);
        pending--;
      }
    }
  }
  finish(f);
}

static void results(struct fixture *f) {
  luthr_lua_task_result result;
  struct pollfd descriptor;
  const void *identity;
  init(f, 0);
  execute(f, "shared={value=42}; arg='host argument'");
  luthr_lua_getglobal(f->state, "shared");
  identity = luthr_lua_topointer(f->state, -1);
  luthr_lua_pop(f->state, 1);
  submit(f, 0,
         "assert(arg=='host argument'); return shared, function() return "
         "shared end, 42",
         NULL);
  result = await(f, 0, LUTHR_LUA_RUNTIME_OK);
  require(result.result_count == 3);
  descriptor.fd = luthr_lua_scheduler_fd(f->scheduler);
  descriptor.events = POLLIN;
  descriptor.revents = 0;
  require(poll(&descriptor, 1, 1000) == 1 && (descriptor.revents & POLLIN));
  require(luthr_lua_scheduler_drain(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(poll(&descriptor, 1, 0) == 0);
  require(luthr_lua_scheduler_drain(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_free(f->tasks[0]) == LUTHR_LUA_RUNTIME_BUSY);
  require(luthr_lua_scheduler_free(f->scheduler) == LUTHR_LUA_RUNTIME_BUSY);
  require(luthr_lua_task_collect(f->tasks[0], f->state, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_topointer(f->state, -3) == identity &&
          integer(f->state, -1) == 42);
  luthr_lua_pop(f->state, 1);
  require(luthr_lua_pcall(f->state, 0, 1, 0) == LUTHR_LUA_OK);
  require(luthr_lua_topointer(f->state, -1) == identity);
  luthr_lua_settop(f->state, 0);
  require(luthr_lua_task_collect(f->tasks[0], NULL, &result) ==
          LUTHR_LUA_RUNTIME_ERR_STATE);
  require(luthr_lua_task_free(f->tasks[0]) == LUTHR_LUA_RUNTIME_OK);
  finish(f);
}

static void parallel_load(struct fixture *f) {
  unsigned i;
  const char *source =
      "block(); for i=1,80 do "
      "local f=assert(load('local global = ...; return global+1')); "
      "assert(f(i)==i+1) end; return 42";
  init(f, 0);
  submit(f, 0, source, NULL);
  submit(f, 1, source, NULL);
  lock(f);
  while (f->entered != 2)
    change(f);
  unlock(f);
  release_block(f);
  for (i = 0; i < 2; ++i) {
    luthr_lua_task_result result = await(f, i, LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_task_collect(f->tasks[i], f->state, &result) ==
            LUTHR_LUA_RUNTIME_OK);
    require(result.result_count == 1 && integer(f->state, -1) == 42);
    luthr_lua_pop(f->state, 1);
    require(luthr_lua_task_free(f->tasks[i]) == LUTHR_LUA_RUNTIME_OK);
  }
  finish(f);
}

static void prepared(struct fixture *f) {
  luthr_lua_state *child;
  luthr_lua_task_result result;
  luthr_lua_scheduler_stats stats;
  int results;
  init(f, 0);
  execute(f, "shared={}");
  child = luthr_lua_newthread(f->state);
  require(luthr_lua_l_loadstring(child, "local n,t=...; t.value=n; return t") ==
          LUTHR_LUA_OK);
  push_integer(child, 42);
  luthr_lua_getglobal(f->state, "shared");
  luthr_lua_xmove(f->state, child, 1);
  require(luthr_lua_task_submit(f->scheduler, child, 1, NULL, &f->tasks[0]) ==
          LUTHR_LUA_RUNTIME_ERR_ARG);
  require(luthr_lua_task_submit(f->scheduler, child, 3, NULL, &f->tasks[0]) ==
          LUTHR_LUA_RUNTIME_ERR_ARG);
  require(f->tasks[0] == NULL && luthr_lua_gettop(child) == 3);
  require(luthr_lua_task_submit(f->scheduler, child, 2, NULL, &f->tasks[0]) ==
          LUTHR_LUA_RUNTIME_OK);
  luthr_lua_pop(f->state, 1);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
          LUTHR_LUA_RUNTIME_OK);
  require(stats.finished == 1 && stats.tasks == 1);
  require(luthr_lua_task_collect(f->tasks[0], f->state, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  luthr_lua_getfield(f->state, -1, "value");
  require(integer(f->state, -1) == 42);
  luthr_lua_settop(f->state, 0);
  require(luthr_lua_task_free(f->tasks[0]) == LUTHR_LUA_RUNTIME_OK);

  child = luthr_lua_newthread(f->state);
  require(luthr_lua_l_loadstring(child, "return coroutine.yield() + 1") ==
          LUTHR_LUA_OK);
  require(luthr_lua_resume(child, NULL, 0, &results) == LUTHR_LUA_YIELD);
  require(results == 0);
  require(luthr_lua_task_submit(f->scheduler, child, 1, NULL, &f->tasks[0]) ==
          LUTHR_LUA_RUNTIME_ERR_ARG);
  require(f->tasks[0] == NULL && luthr_lua_gettop(child) == 0);
  push_integer(child, 41);
  require(luthr_lua_task_submit(f->scheduler, child, 1, NULL, &f->tasks[0]) ==
          LUTHR_LUA_RUNTIME_OK);
  luthr_lua_pop(f->state, 1);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_collect(f->tasks[0], f->state, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  require(result.result_count == 1 && integer(f->state, -1) == 42);
  require(luthr_lua_task_free(f->tasks[0]) == LUTHR_LUA_RUNTIME_OK);
  finish(f);
}

static void budget(struct fixture *f, int raw) {
  luthr_lua_task_options options[2];
  luthr_lua_task_result result;
  init(f, 0);
  memset(options, 0, sizeof(options));
  options[0].instruction_limit = 800;
  options[0].context = &f->contexts[0];
  options[1].context = &f->contexts[1];
  options[0].trace = options[1].trace = trace;
  options[0].trace_context = &f->contexts[0];
  options[1].trace_context = &f->contexts[1];
  if (raw) {
    execute(f, "old_child=coroutine.create(function() while true do end end)");
    submit(f, 0, "context_id(0); return resume_raw(old_child)", &options[0]);
  } else
    submit(f, 0,
           "context_id(0); local c=coroutine.create(function() return "
           "pcall(function() while true do end end) end); return "
           "coroutine.resume(c)",
           &options[0]);
  submit(f, 1, "context_id(1); local n=0; for i=1,2000 do n=n+i end; return n",
         &options[1]);
  result = await(f, 0, LUTHR_LUA_RUNTIME_ERR_LIMIT);
  require(result.lua_status == LUTHR_LUA_ERRRUN &&
          strstr(luthr_lua_task_error(f->tasks[0]), "instruction limit") !=
              NULL);
  (void)await(f, 1, LUTHR_LUA_RUNTIME_OK);
  require(f->contexts[0].calls == 1 && f->contexts[1].calls == 1);
  require(f->contexts[0].traces != 0 && f->contexts[1].traces > 10);
  discard(f, 0);
  discard(f, 1);
  finish(f);
}

static void traces(struct fixture *f, int blocked) {
  luthr_lua_task_options options[2];
  luthr_lua_task_result result;
  init(f, 0);
  memset(options, 0, sizeof(options));
  options[0].trace = options[1].trace = trace;
  options[0].trace_context = &f->contexts[0];
  options[1].trace_context = &f->contexts[1];
  f->contexts[0].replace = !blocked;
  f->contexts[0].block = blocked;
  submit(f, 0, "local n=0; for i=1,100 do n=n+i end; return n", &options[0]);
  if (blocked)
    entered(f);
  submit(f, 1, "local n=0; for i=1,100 do n=n+i end; return n", &options[1]);
  (void)await(f, 1, LUTHR_LUA_RUNTIME_OK);
  if (blocked) {
    require(luthr_lua_task_poll(f->tasks[0], &result) ==
            LUTHR_LUA_RUNTIME_PENDING);
    release_block(f);
  }
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  require(f->contexts[1].traces > 10);
  if (!blocked)
    require(f->contexts[0].traces == 1);
  discard(f, 0);
  discard(f, 1);
  finish(f);
}

static void revoked_default_trace(struct fixture *f) {
  unsigned prior;
  init(f, 0);
  require(luthr_lua_runtime_set_trace_callback(
              f->runtime, trace, &f->contexts[0]) == LUTHR_LUA_RUNTIME_OK);
  execute(f, "trace_done=coroutine.channel(1); coroutine.spawn(function()\n"
             "block()\n"
             "local n=0\n"
             "for i=1,100 do n=n+i end\n"
             "trace_done:send(n)\n"
             "end)");
  submit(f, 0, "block()\nlocal n=0\nfor i=1,100 do n=n+i end\nreturn n", NULL);
  lock(f);
  while (f->entered < 2)
    change(f);
  prior = f->contexts[0].traces;
  require(prior >= 2);
  unlock(f);
  require(luthr_lua_runtime_set_trace_callback(
              f->runtime, trace, &f->contexts[1]) == LUTHR_LUA_RUNTIME_OK);
  release_block(f);
  execute(f, "assert(trace_done:recv()==5050)");
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  discard(f, 0);
  lock(f);
  require(f->contexts[1].traces == 0);
  unlock(f);
  submit(f, 0, "return 42", NULL);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  discard(f, 0);
  require(f->contexts[1].traces > 0);
  require(luthr_lua_scheduler_release_to_vm(f->scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  f->scheduler = NULL;
  finish(f);
  require(f->contexts[0].traces == prior);
}

static void *release_delayed(void *data) {
  const struct timespec interval = {0, 100000000};
  nanosleep(&interval, NULL);
  release_block(data);
  return NULL;
}

static void active_default_trace(struct fixture *f) {
  pthread_t thread;
  init(f, 0);
  f->contexts[0].block = 1;
  require(luthr_lua_runtime_set_trace_callback(
              f->runtime, trace, &f->contexts[0]) == LUTHR_LUA_RUNTIME_OK);
  submit(f, 0, "local n=0\nfor i=1,100 do n=n+i end\nreturn n", NULL);
  entered(f);
  require(pthread_create(&thread, NULL, release_delayed, f) == 0);
  require(luthr_lua_runtime_set_trace_callback(f->runtime, NULL, NULL) ==
          LUTHR_LUA_RUNTIME_OK);
  lock(f);
  require(f->release);
  unlock(f);
  require(pthread_join(thread, NULL) == 0);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  require(f->contexts[0].traces == 1);
  discard(f, 0);
  finish(f);
}

static void warning_set_trace(void *data, const char *message, int more) {
  struct fixture *f = data;
  require(strcmp(message, "from a detached task") == 0 && !more);
  f->warning_trace_status =
      luthr_lua_runtime_set_trace_callback(f->runtime, NULL, NULL);
}

static void detached_warning_trace(struct fixture *f) {
  const unsigned char code[] =
      "warning_ready=coroutine.channel(1); warning_done=coroutine.channel(1);"
      "coroutine.spawn(function()"
      "  warning_ready:recv(); warn('from a detached task');"
      "  warning_done:send(true)"
      "end)";
  init(f, 0);
  luthr_lua_runtime_set_warning_callback(f->runtime, warning_set_trace, f);
  require(luthr_lua_runtime_run_buffer(f->runtime, code, sizeof(code) - 1,
                                       "=detached-warning", 0, NULL,
                                       0) == LUTHR_LUA_RUNTIME_OK);
  execute(f, "warning_ready:send(true); assert(warning_done:recv())");
  require(f->warning_trace_status == LUTHR_LUA_RUNTIME_ERR_ARG);
  require(luthr_lua_scheduler_release_to_vm(f->scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  f->scheduler = NULL;
  finish(f);
}

static void defaults(struct fixture *f) {
  init(f, 0);
  require(luthr_lua_runtime_set_instruction_limit(f->runtime, 800) ==
          LUTHR_LUA_RUNTIME_OK);
  submit(f, 0, "block(); context_id(0); while true do end", NULL);
  entered(f);
  require(luthr_lua_runtime_clear_instruction_limit(f->runtime) ==
          LUTHR_LUA_RUNTIME_OK);
  luthr_lua_runtime_set_context(f->runtime, &f->contexts[1]);
  submit(f, 1, "return context_id(1)", NULL);
  (void)await(f, 1, LUTHR_LUA_RUNTIME_OK);
  release_block(f);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_ERR_LIMIT);
  require(strcmp(luthr_lua_runtime_error(f->runtime), "") == 0);
  discard(f, 0);
  discard(f, 1);
  finish(f);
}

static void shutdown_test(struct fixture *f) {
  luthr_lua_task_result result;
  init(f, 0);
  submit(f, 0, "return block()", NULL);
  entered(f);
  result.lua_status = -123;
  result.result_count = -123;
  require(luthr_lua_task_wait(f->tasks[0], 1, &result) ==
          LUTHR_LUA_RUNTIME_PENDING);
  require(result.lua_status == -123 && result.result_count == -123);
  require(luthr_lua_scheduler_shutdown(f->scheduler) ==
          LUTHR_LUA_RUNTIME_PENDING);
  luthr_lua_runtime_free(f->runtime); /* live scheduler keeps the VM owned */
  require(luthr_lua_runtime_state(f->runtime) == f->state);
  release_block(f);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_CANCELLED);
  discard(f, 0);
  require(luthr_lua_scheduler_shutdown(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  finish(f);
}

static void scheduler_replacement(struct fixture *f) {
  init(f, 0);
  require(luthr_lua_scheduler_free(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_new(f->state, NULL, &f->scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_shutdown(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_free(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  f->failing = 1;
  require(luthr_lua_scheduler_new(f->state, NULL, &f->scheduler) ==
          LUTHR_LUA_RUNTIME_ERR_STATE);
  require(f->scheduler == NULL && f->failing == 1);
  finish(f);
}

static void detached_counts(struct fixture *f) {
  const struct timespec interval = {0, 1000000};
  luthr_lua_scheduler_stats stats;
  struct pollfd descriptor;
  unsigned pass, attempt;
  init(f, 0);
  descriptor.fd = luthr_lua_scheduler_fd(f->scheduler);
  descriptor.events = POLLIN;
  for (pass = 0; pass < 2; pass++) {
    execute(f, "local ready, gate = coroutine.channel(), coroutine.channel() "
               "release_gate = gate "
               "coroutine.spawn(function() "
               "  for i=1,128 do coroutine.spawn(function() "
               "    ready:send(i); gate:recv(); if i%2==0 then return i end "
               "  end) end "
               "  gate:recv() "
               "end) "
               "for i=1,128 do assert(ready:recv()) end");
    require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
            LUTHR_LUA_RUNTIME_OK);
    require(stats.tasks == 129 && stats.finished == 0);
    require(luthr_lua_scheduler_free(f->scheduler) == LUTHR_LUA_RUNTIME_BUSY);
    if (pass == 0)
      execute(f, "release_gate:close()");
    else {
      luthr_lua_runtime_status status =
          luthr_lua_scheduler_shutdown(f->scheduler);
      require(status == LUTHR_LUA_RUNTIME_PENDING ||
              status == LUTHR_LUA_RUNTIME_OK);
    }
    for (attempt = 0; stats.tasks != 0; attempt++) {
      unsigned previous = stats.tasks;
      require(attempt < 5000);
      require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
              LUTHR_LUA_RUNTIME_OK);
      require(stats.finished <= stats.tasks && stats.tasks <= previous);
      if (stats.tasks == previous)
        nanosleep(&interval, NULL);
    }
    /* Each burst wakes the host, including the first one after a drain. */
    require(poll(&descriptor, 1, 0) == 1 && (descriptor.revents & POLLIN));
    require(luthr_lua_scheduler_drain(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
    require(poll(&descriptor, 1, 0) == 0);
  }
  finish(f);
}

static void detached_channel_shutdown(struct fixture *f, int serial) {
  const struct timespec delay = {0, 1000000};
  luthr_lua_scheduler_stats stats;
  unsigned attempt;
  if (serial) {
    luthr_lua_scheduler_config config;
    memset(&config, 0, sizeof(config));
    config.parallelism = 1;
    init_config(f, &config);
  } else
    init(f, 0);
  /* Stop both kinds of lone waiter with their channels still open. */
  execute(f, "empty=coroutine.channel(1); local ready=coroutine.channel() "
             "offer=coroutine.channel(0); "
             "coroutine.spawn(function() "
             "  local token <close> = setmetatable({}, { "
             "    __close=function() sender_cleaned=true end }) "
             "  ready:send(true); offer:send(17); accepted=true "
             "end); "
             "coroutine.spawn(function() "
             "  local token <close> = setmetatable({}, { "
             "    __close=function() receiver_cleaned=true end }) "
             "  ready:send(true); empty:recv() "
             "end); assert(ready:recv()); assert(ready:recv())");
  for (attempt = 0;; attempt++) {
    require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
            LUTHR_LUA_RUNTIME_OK);
    if (stats.running == 0 && stats.runnable == 0)
      break;
    require(attempt < 5000);
    nanosleep(&delay, NULL);
  }
  execute(f, "assert(debug.getuservalue(offer,1)==17 and not accepted)");
  /* Shutdown must drain both queued senders and a pair transferring
   * directly. Keep the queue full until every sender has retired. */
  execute(f, "full=coroutine.channel(1); full:send(0) "
             "cleaned=coroutine.channel(); local ready=coroutine.channel() "
             "for i=1,32 do coroutine.spawn(function() "
             "  local token <close> = setmetatable({}, { "
             "    __close=function() cleaned:send(i) end }) "
             "  ready:send(i); full:send(i) "
             "end) end "
             "for i=1,32 do assert(ready:recv()) end");
  execute(f, "local a,b,ready=coroutine.channel(),coroutine.channel(),"
             "coroutine.channel() "
             "coroutine.spawn(function() "
             "  while true do a:send(1); assert(b:recv()==2) end "
             "end) "
             "coroutine.spawn(function() "
             "  for i=1,64 do assert(a:recv()==1); b:send(2) end "
             "  ready:send(true) "
             "  while true do assert(a:recv()==1); b:send(2) end "
             "end) "
             "assert(ready:recv())");
  require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
          LUTHR_LUA_RUNTIME_OK);
  require(stats.tasks == 36);
  /* A stopped sender registers a new wait during cleanup. Repeated stop
   * must leave this wait alive and each final message must arrive once. */
  require(luthr_lua_scheduler_shutdown(f->scheduler) ==
          LUTHR_LUA_RUNTIME_PENDING);
  require(luthr_lua_scheduler_shutdown(f->scheduler) ==
          LUTHR_LUA_RUNTIME_PENDING);
  execute(f, "local seen={} "
             "for i=1,32 do local n=cleaned:recv() "
             "  assert(n>=1 and n<=32 and not seen[n]); seen[n]=true end "
             "full:close(); assert(full:recv()==0); assert(full:recv()==nil)");
  for (attempt = 0;; attempt++) {
    require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
            LUTHR_LUA_RUNTIME_OK);
    if (stats.tasks == 0)
      break;
    require(attempt < 5000);
    nanosleep(&delay, NULL);
  }
  execute(f, "assert(receiver_cleaned and sender_cleaned and not accepted); "
             "assert(debug.getuservalue(offer,1)==nil); "
             "empty:close(); offer:close()");
  finish(f);
}

static void detached_vms(struct fixture *f) {
  struct fixture peer;
  const struct timespec delay = {0, 1000000};
  luthr_lua_scheduler_stats stats;
  luthr_lua_runtime_status status;
  unsigned attempt;
  memset(&peer, 0, sizeof(peer));
  init(f, 0);
  init(&peer, 0);
  execute(&peer, "local ready=coroutine.channel(16); gate=coroutine.channel(); "
                 "results=coroutine.channel(16); "
                 "for i=1,16 do coroutine.spawn(function() "
                 "  coroutine.spawn(function() "
                 "    local payload={i}; ready:send(true); gate:recv(); "
                 "    results:send(payload[1]) "
                 "  end) "
                 "end) end "
                 "for i=1,16 do assert(ready:recv()) end");
  execute(f, "local ready=coroutine.channel(); coroutine.spawn(function() "
             "  ready:send(true); os.sleep(60000) "
             "end); assert(ready:recv()); collectgarbage('collect')");
  for (attempt = 0;; attempt++) {
    status = luthr_lua_scheduler_shutdown(f->scheduler);
    if (status == LUTHR_LUA_RUNTIME_OK)
      break;
    require(status == LUTHR_LUA_RUNTIME_PENDING && attempt < 5000);
    nanosleep(&delay, NULL);
  }
  finish(f);
  execute(&peer, "collectgarbage('collect'); gate:close(); local seen={} "
                 "for i=1,16 do local n=results:recv(); "
                 "assert(n>=1 and n<=16 and not seen[n]); seen[n]=true end");
  for (attempt = 0;; attempt++) {
    require(luthr_lua_scheduler_snapshot(peer.scheduler, &stats) ==
            LUTHR_LUA_RUNTIME_OK);
    if (stats.tasks == 0)
      break;
    require(attempt < 5000);
    nanosleep(&delay, NULL);
  }
  finish(&peer);
}

static void detached_shutdown(struct fixture *f) {
  luthr_lua_runtime_status status;
  const struct timespec interval = {0, 1000000};
  unsigned attempts = 0;
  init(f, 0);
  execute(f, "coroutine.spawn(block)");
  entered(f);
  require(luthr_lua_scheduler_shutdown(f->scheduler) ==
          LUTHR_LUA_RUNTIME_PENDING);
  require(luthr_lua_scheduler_free(f->scheduler) == LUTHR_LUA_RUNTIME_BUSY);
  release_block(f);
  do {
    status = luthr_lua_scheduler_free(f->scheduler);
    if (status == LUTHR_LUA_RUNTIME_BUSY)
      nanosleep(&interval, NULL);
  } while (status == LUTHR_LUA_RUNTIME_BUSY && ++attempts < 5000);
  require(status == LUTHR_LUA_RUNTIME_OK);
  f->scheduler = NULL;
  finish(f);
}
static void nested_test(struct fixture *f) {
  luthr_lua_task_options options;
  init(f, 0);
  luthr_lua_register(f->state, "nested_facade", nested_facade);
  luthr_lua_runtime_set_context(f->runtime, &f->contexts[1]);
  require(luthr_lua_runtime_set_instruction_limit(f->runtime, 200) ==
          LUTHR_LUA_RUNTIME_OK);
  memset(&options, 0, sizeof(options));
  options.context = &f->contexts[0];
  options.instruction_limit = 800;
  submit(f, 0, "local value=nested_facade(); context_id(0); return value",
         &options);
  entered(f); /* submission has retired its preparation stack before reentry */
  release_block(f);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  require(f->contexts[0].calls == 1 && f->contexts[1].calls == 1);
  discard(f, 0);
  finish(f);
}

static void marshal(luthr_lua_state *L, void *data) {
  struct invocation *call = data;
  push_integer(L, (unsigned)call->argument);
  luthr_lua_call(L, 1, 1);
  call->value = (int)integer(L, -1);
}
static void *provider(void *data) {
  struct invocation *call = data;
  call->status = luthr_lua_callback_call(call->fixture->callback, marshal, call,
                                         &call->lua_status, call->error,
                                         sizeof(call->error));
  return NULL;
}

#ifdef LUTHR_TEST_CALLBACK_ENTRY
/* Hold a provider after the scheduler has validated the registration but
 * before the provider has a stack lease or a growth reservation. */
struct LuaCallback;
struct LuaExecution;
struct LuaCallbackEntry;
static int pause_entry;
int __real_luaCB_enter(struct LuaCallback *, struct LuaExecution *,
                       struct LuaCallbackEntry *);
int __wrap_luaCB_enter(struct LuaCallback *callback,
                       struct LuaExecution *current,
                       struct LuaCallbackEntry *entry) {
  if (pause_entry) {
    lock(active);
    active->entered++;
    signal_change(active);
    while (!active->release)
      change(active);
    unlock(active);
  }
  return __real_luaCB_enter(callback, current, entry);
}

static void callback_retirement(struct fixture *f) {
  struct invocation call;
  pthread_t thread;
  init(f, 0);
  require(luthr_lua_l_loadstring(f->state, "return 42") == LUTHR_LUA_OK);
  require(luthr_lua_callback_new(f->scheduler, f->state, 2, NULL,
                                 &f->callback) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_pop(f->state, 1);
  memset(&call, 0, sizeof(call));
  call.fixture = f;
  /* Retire one provider before a different thread starts admission. */
  provider(&call);
  require(call.status == LUTHR_LUA_RUNTIME_OK && call.value == 42);
  call.value = 0;
  pause_entry = 1;
  require(pthread_create(&thread, NULL, provider, &call) == 0);
  entered(f);
  require(luthr_lua_callback_revoke(f->callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_free(f->callback) == LUTHR_LUA_RUNTIME_BUSY);
  release_block(f);
  require(pthread_join(thread, NULL) == 0);
  require(call.status == LUTHR_LUA_RUNTIME_ERR_CLOSED && call.value == 0);
  require(luthr_lua_callback_free(f->callback) == LUTHR_LUA_RUNTIME_OK);
  finish(f);
}
#endif

static int recurse(luthr_lua_state *L) {
  struct invocation call;
  memset(&call, 0, sizeof(call));
  call.fixture = active;
  call.argument = (int)integer(L, 1);
  require(luthr_lua_callback_call(active->callback, marshal, &call,
                                  &call.lua_status, call.error,
                                  sizeof(call.error)) == LUTHR_LUA_RUNTIME_OK);
  push_integer(L, (unsigned)call.value);
  return 1;
}
static int pipe_new(luthr_lua_state *L) {
  luthr_lua_pipe_new(L, 1);
  return 1;
}
static void callbacks(struct fixture *f, int mode) {
  struct invocation call;
  luthr_lua_task_options options;
  pthread_t thread;
  init(f, 0);
  luthr_lua_register(f->state, "recurse", recurse);
  luthr_lua_register(f->state, "newpipe", pipe_new);
  execute(f, "event=newpipe()");
  memset(&options, 0, sizeof(options));
  options.context = &f->contexts[1];
  options.instruction_limit = mode == 1 ? 800 : 0;
  require(luthr_lua_l_loadstring(
              f->state, mode == 4   ? "allocate_big(); return 42"
                        : mode == 1 ? "context_id(1); while true do end"
                        : mode == 2
                            ? "return event:recv()"
                            : "local n=...; context_id(1); if n>0 then return "
                              "recurse(n-1)+1 end; return 40") == LUTHR_LUA_OK);
  require(luthr_lua_callback_new(f->scheduler, f->state, 1, &options,
                                 &f->callback) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_pop(f->state, 1);
  memset(&call, 0, sizeof(call));
  call.fixture = f;
  call.argument = 2;
  if (mode == 4) {
    f->fail_size = 16000;
    f->failing = 2;
  }
  require(pthread_create(&thread, NULL, provider, &call) == 0);
  if (mode == 2) {
    luthr_lua_runtime_status shutdown;
    do {
      execute(f, "receiving=event:stats().waiting_receivers");
      luthr_lua_getglobal(f->state, "receiving");
      mode = integer(f->state, -1) == 0 ? 2 : 3;
      luthr_lua_pop(f->state, 1);
      if (mode == 2)
        sched_yield();
    } while (mode == 2);
    require(luthr_lua_callback_free(f->callback) == LUTHR_LUA_RUNTIME_BUSY);
    shutdown = luthr_lua_scheduler_shutdown(f->scheduler);
    /* Cancellation can retire the callback before shutdown takes its final
     * snapshot. Both results are valid; the provider must still acknowledge. */
    require(shutdown == LUTHR_LUA_RUNTIME_PENDING ||
            shutdown == LUTHR_LUA_RUNTIME_OK);
  }
  require(pthread_join(thread, NULL) == 0);
  require(call.status == (mode == 4   ? LUTHR_LUA_RUNTIME_ERR_ALLOC
                          : mode == 1 ? LUTHR_LUA_RUNTIME_ERR_LIMIT
                          : mode == 3 ? LUTHR_LUA_RUNTIME_CANCELLED
                                      : LUTHR_LUA_RUNTIME_OK));
  if (mode == 0)
    require(call.value == 42 && f->contexts[1].calls == 3);
  if (mode == 3)
    require(luthr_lua_scheduler_shutdown(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_revoke(f->callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_free(f->callback) == LUTHR_LUA_RUNTIME_OK);
  finish(f);
}

struct registered_call {
  luthr_lua_callback *callback;
  struct invocation request;
};

static void *registered_provider(void *data) {
  struct registered_call *call = data;
  struct invocation *req = &call->request;
  req->status =
      luthr_lua_callback_call(call->callback, marshal, req, &req->lua_status,
                              req->error, sizeof(req->error));
  return NULL;
}

static void callback_admission(struct fixture *f, int shared, int one_slot) {
  struct registered_call calls[3];
  pthread_t threads[2];
  struct pollfd descriptor;
  luthr_lua_scheduler_stats stats;
  unsigned i;
  if (one_slot) {
    luthr_lua_scheduler_config config;
    memset(&config, 0, sizeof(config));
    config.parallelism = 1;
    config.native_limit = 2;
    init_config(f, &config);
  } else
    init(f, 0);
  memset(calls, 0, sizeof(calls));
  for (i = 0; i < (shared ? 1U : 3U); i++) {
    require(luthr_lua_l_loadstring(f->state, "return block()") == LUTHR_LUA_OK);
    require(luthr_lua_callback_new(f->scheduler, f->state, shared ? 2 : 1, NULL,
                                   &calls[i].callback) == LUTHR_LUA_RUNTIME_OK);
    luthr_lua_pop(f->state, 1);
  }
  if (shared)
    calls[1].callback = calls[2].callback = calls[0].callback;
  for (i = 0; i < 2; i++) {
    if (one_slot && i == 1) {
      struct registered_call retry;
      memset(&retry, 0, sizeof(retry));
      retry.callback = calls[0].callback;
      lock(f);
      while (f->entered != 1)
        change(f);
      unlock(f);
      /* Scheduler capacity cannot override the registration's limit. */
      registered_provider(&retry);
      require(retry.request.status == LUTHR_LUA_RUNTIME_BUSY);
    }
    require(pthread_create(&threads[i], NULL, registered_provider, &calls[i]) ==
            0);
  }
  lock(f);
  while (f->entered != 2)
    change(f);
  unlock(f);
  require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
          LUTHR_LUA_RUNTIME_OK);
  require(stats.callbacks_active == 2 && stats.callback_limit == 2);
  require(stats.parallelism == (one_slot ? 1U : 2U));
  registered_provider(&calls[2]);
  require(calls[2].request.status == LUTHR_LUA_RUNTIME_BUSY);
  execute(f, "collectgarbage('collect')");
  require(luthr_lua_scheduler_shutdown(f->scheduler) ==
          LUTHR_LUA_RUNTIME_PENDING);
  registered_provider(&calls[2]);
  require(calls[2].request.status == LUTHR_LUA_RUNTIME_ERR_CLOSED);
  require(luthr_lua_scheduler_drain(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  release_block(f);
  for (i = 0; i < 2; i++) {
    require(pthread_join(threads[i], NULL) == 0);
    require(calls[i].request.status == LUTHR_LUA_RUNTIME_CANCELLED);
  }
  descriptor.fd = luthr_lua_scheduler_fd(f->scheduler);
  descriptor.events = POLLIN;
  descriptor.revents = 0;
  require(poll(&descriptor, 1, 1000) == 1 && (descriptor.revents & POLLIN));
  require(luthr_lua_scheduler_drain(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
          LUTHR_LUA_RUNTIME_OK);
  require(stats.callbacks_active == 0);
  require(luthr_lua_scheduler_shutdown(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  for (i = 0; i < (shared ? 1U : 3U); i++) {
    require(luthr_lua_callback_revoke(calls[i].callback) ==
            LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_callback_free(calls[i].callback) == LUTHR_LUA_RUNTIME_OK);
  }
  finish(f);
}

/* Both providers must be able to enter opaque C with one managed slot.
 * Collect while each child is suspended, then test the protected boundary
 * and reuse both callback stacks after errors. */
static void callback_yield(struct fixture *f) {
  luthr_lua_scheduler_config config;
  struct invocation calls[2];
  pthread_t threads[2];
  int round, i;
  memset(&config, 0, sizeof(config));
  config.parallelism = 1;
  init_config(f, &config);
  require(luthr_lua_l_loadstring(
              f->state,
              "local id=...; local co=coroutine.create(function() "
              "local n=coroutine.yield(id); return n+id end); "
              "local ok,v=coroutine.resume(co); assert(ok and v==id); "
              "local n=block(); ok,v=coroutine.resume(co,n); "
              "assert(ok and v==42+id); "
              "if id<2 then coroutine.yield() end; return v") == LUTHR_LUA_OK);
  require(luthr_lua_callback_new(f->scheduler, f->state, 2, NULL,
                                 &f->callback) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_pop(f->state, 1);
  for (round = 0; round < 2; round++) {
    f->entered = f->release = 0;
    memset(calls, 0, sizeof(calls));
    for (i = 0; i < 2; i++) {
      calls[i].fixture = f;
      calls[i].argument = round * 2 + i;
      require(pthread_create(&threads[i], NULL, provider, &calls[i]) == 0);
    }
    lock(f);
    while (f->entered != 2)
      change(f);
    unlock(f);
    execute(f, "collectgarbage('collect')");
    release_block(f);
    for (i = 0; i < 2; i++) {
      require(pthread_join(threads[i], NULL) == 0);
      if (round == 0)
        require(calls[i].status == LUTHR_LUA_RUNTIME_ERR_RUNTIME &&
                calls[i].lua_status == LUTHR_LUA_ERRRUN &&
                strstr(calls[i].error, "yield") != NULL);
      else
        require(calls[i].status == LUTHR_LUA_RUNTIME_OK &&
                calls[i].value == 42 + calls[i].argument);
    }
  }
  require(luthr_lua_callback_revoke(f->callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_free(f->callback) == LUTHR_LUA_RUNTIME_OK);
  finish(f);
}

static void blocked_marshal(luthr_lua_state *L, void *data) {
  struct invocation *call = data;
  require(!luthr_lua_isyieldable(L) && luthr_lua_isfunction(L, -1));
  if (!call->argument)
    luthr_lua_pop(L, block_in(L, call->fixture));
  luthr_lua_call(L, 0, 2);
  if (call->argument)
    luthr_lua_pop(L, block_in(L, call->fixture));
  call->value = (int)integer(L, -2);
  luthr_lua_toclose(L, -1);
}

static void *blocked_provider(void *data) {
  struct invocation *call = data;
  call->status = luthr_lua_callback_call(
      call->fixture->callback, blocked_marshal, call, &call->lua_status,
      call->error, sizeof(call->error));
  return NULL;
}

/* Queue work only after the provider has stopped in opaque C. No other
 * managed slot or native return can rescue the worker. Exercise both
 * directions of the call and retain its results across collection. */
static void callback_handoff(struct fixture *f) {
  luthr_lua_scheduler_config config;
  struct invocation call;
  pthread_t thread;
  int round;
  memset(&config, 0, sizeof(config));
  config.parallelism = config.callback_limit = 1;
  init_config(f, &config);
  execute(f, "closed=0");
  require(luthr_lua_l_loadstring(
              f->state, "return 42, setmetatable({}, {__close=function() "
                        "closed=closed+1 end})") == LUTHR_LUA_OK);
  require(luthr_lua_callback_new(f->scheduler, f->state, 1, NULL,
                                 &f->callback) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_pop(f->state, 1);
  for (round = 0; round < 2; round++) {
    f->entered = f->release = 0;
    memset(&call, 0, sizeof(call));
    call.fixture = f;
    call.argument = round;
    require(pthread_create(&thread, NULL, blocked_provider, &call) == 0);
    entered(f);
    submit(f, 0, "collectgarbage('collect'); return 1", NULL);
    require(await(f, 0, LUTHR_LUA_RUNTIME_OK).result_count == 1);
    discard(f, 0);
    release_block(f);
    require(pthread_join(thread, NULL) == 0);
    require(call.status == LUTHR_LUA_RUNTIME_OK && call.value == 42);
  }
  require(luthr_lua_callback_revoke(f->callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_free(f->callback) == LUTHR_LUA_RUNTIME_OK);
  execute(f, "collectgarbage('collect'); assert(closed==2)");
  finish(f);
}

static void *default_callback_invocations(void *data) {
  struct fixture *f = data;
  struct invocation call;
  unsigned i;
  memset(&call, 0, sizeof(call));
  call.fixture = f;
  lock(f);
  while (!f->release)
    change(f);
  unlock(f);
  for (i = 0; i < 64; ++i) {
    provider(&call);
    require(call.status == LUTHR_LUA_RUNTIME_ERR_LIMIT ||
            (call.status == LUTHR_LUA_RUNTIME_OK && call.value == 42));
  }
  lock(f);
  f->entered = 1;
  unlock(f);
  return NULL;
}

static void callback_default_budget(struct fixture *f) {
  struct invocation call, held;
  pthread_t thread;
  int done;
  init(f, 0);
  require(luthr_lua_l_loadstring(
              f->state, "if (...)==1 then block() end; "
                        "local n=0; for i=1,500 do n=n+i end; "
                        "assert(n==125250); return 42") == LUTHR_LUA_OK);
  require(luthr_lua_callback_new(f->scheduler, f->state, 2, NULL,
                                 &f->callback) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_pop(f->state, 1);
  memset(&call, 0, sizeof(call));
  call.fixture = f;
  /* Hold an unrestricted invocation while a second stack samples both
   * policies. The first call must finish under its original snapshot. */
  held = call;
  held.argument = 1;
  require(pthread_create(&thread, NULL, provider, &held) == 0);
  lock(f);
  while (!f->entered)
    change(f);
  unlock(f);
  require(luthr_lua_runtime_set_instruction_limit(f->runtime, 30) ==
          LUTHR_LUA_RUNTIME_OK);
  provider(&call);
  require(call.status == LUTHR_LUA_RUNTIME_ERR_LIMIT);
  release_block(f);
  require(pthread_join(thread, NULL) == 0);
  require(held.status == LUTHR_LUA_RUNTIME_OK && held.value == 42);
  f->entered = f->release = 0;
  require(luthr_lua_runtime_clear_instruction_limit(f->runtime) ==
          LUTHR_LUA_RUNTIME_OK);
  provider(&call);
  require(call.status == LUTHR_LUA_RUNTIME_OK && call.value == 42);
  require(pthread_create(&thread, NULL, default_callback_invocations, f) == 0);
  lock(f);
  f->release = 1;
  signal_change(f);
  unlock(f);
  do {
    require(luthr_lua_runtime_set_instruction_limit(f->runtime, 30) ==
            LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_runtime_clear_instruction_limit(f->runtime) ==
            LUTHR_LUA_RUNTIME_OK);
    sched_yield();
    lock(f);
    done = f->entered;
    unlock(f);
  } while (!done);
  require(pthread_join(thread, NULL) == 0);
  require(luthr_lua_callback_revoke(f->callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_free(f->callback) == LUTHR_LUA_RUNTIME_OK);
  finish(f);
}

static void pin_test(struct fixture *f, int cancel) {
  luthr_lua_task_result result;
  unsigned receiving;
  init(f, 0);
  luthr_lua_register(f->state, "pinned", pinned);
  luthr_lua_register(f->state, "newpipe", pipe_new);
  execute(f, "event=newpipe()");
  submit(f, 0, "return pinned(function() return tonumber(event:recv()) end)",
         NULL);
  do {
    execute(f, "receiving=event:stats().waiting_receivers");
    luthr_lua_getglobal(f->state, "receiving");
    receiving = integer(f->state, -1);
    luthr_lua_pop(f->state, 1);
    if (!receiving)
      sched_yield();
  } while (!receiving);
  execute(f, "collectgarbage()");
  submit(f, 1, "return 42", NULL);
  (void)await(f, 1, LUTHR_LUA_RUNTIME_OK);
  discard(f, 1);
  if (cancel)
    require(luthr_lua_task_cancel(f->tasks[0]) == LUTHR_LUA_RUNTIME_OK);
  else
    execute(f, "event:send('42')");
  (void)await(f, 0,
              cancel ? LUTHR_LUA_RUNTIME_CANCELLED : LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_collect(f->tasks[0], f->state, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  if (!cancel)
    require(integer(f->state, -1) == 42);
  luthr_lua_settop(f->state, 0);
  require(luthr_lua_task_free(f->tasks[0]) == LUTHR_LUA_RUNTIME_OK);
  finish(f);
}

static void allocation_failure(struct fixture *f, int collecting) {
  luthr_lua_task_result result;
  init(f, 0);
  if (collecting) {
    submit(f, 0,
           "local t={}; for i=1,5000 do t[i]=i end; return table.unpack(t)",
           NULL);
    (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  }
  f->fail_size = 16000;
  f->failing = collecting ? 1 : 2;
  if (collecting) {
    result.lua_status = -123;
    require(luthr_lua_task_collect(f->tasks[0], f->state, &result) ==
            LUTHR_LUA_RUNTIME_ERR_ALLOC);
    require(result.lua_status == -123 && f->failed == 1);
    f->failing = 0;
    require(luthr_lua_task_collect(f->tasks[0], f->state, &result) ==
            LUTHR_LUA_RUNTIME_OK);
    require(result.result_count == 5000 && integer(f->state, 1) == 1 &&
            integer(f->state, -1) == 5000);
    luthr_lua_settop(f->state, 0);
    require(luthr_lua_task_free(f->tasks[0]) == LUTHR_LUA_RUNTIME_OK);
  } else {
    submit(f, 0, "allocate_big(); return 42", NULL);
    result = await(f, 0, LUTHR_LUA_RUNTIME_ERR_ALLOC);
    require(result.lua_status == LUTHR_LUA_ERRMEM && f->failed == 2);
    discard(f, 0);
  }
  finish(f);
}
static void automatic(struct fixture *f) {
  luthr_lua_scheduler_stats stats;
  init(f, 1);
  require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
          LUTHR_LUA_RUNTIME_OK);
  require(stats.parallelism != 0 && stats.parallelism <= stats.affinity_cpus);
  require(stats.callback_limit == 2 * stats.parallelism);
  require(stats.carrier_limit >= stats.parallelism + stats.native_limit);
  if (stats.quota_milli_cpus != 0)
    require(stats.parallelism <= (stats.quota_milli_cpus + 999) / 1000);
  finish(f);
}

static void discard_without_host_stack(struct fixture *f) {
  const char *sources[] = {
      "local t={}; for i=1,128 do t[i]={i}; weak_outcomes[i]=t[i] end; "
      "return table.unpack(t)",
      "local value={reason='discard me'}; weak_outcomes.error=value; "
      "error(value)"};
  const luthr_lua_runtime_status statuses[] = {LUTHR_LUA_RUNTIME_OK,
                                               LUTHR_LUA_RUNTIME_ERR_RUNTIME};
  const int lua_statuses[] = {LUTHR_LUA_OK, LUTHR_LUA_ERRRUN};
  const int counts[] = {128, 1};
  luthr_lua_state *children[2];
  luthr_lua_task_result result;
  unsigned i, top;

  init(f, 0);
  execute(
      f,
      "collectgarbage('stop'); weak_outcomes=setmetatable({}, {__mode='v'})");
  /* Keep the coroutines rooted on the host without accessing their stacks
   * after adoption. Weak references expose whether the results stay alive. */
  for (i = 0; i < 2; ++i) {
    children[i] = luthr_lua_newthread(f->state);
    require(children[i] != NULL);
    require(luthr_lua_l_loadstring(children[i], sources[i]) == LUTHR_LUA_OK);
    require(luthr_lua_task_submit(f->scheduler, children[i], 0, NULL,
                                  &f->tasks[i]) == LUTHR_LUA_RUNTIME_OK);
    (void)await(f, i, statuses[i]);
  }
  require(luthr_lua_l_dostring(
              f->state,
              "collectgarbage(); for i=1,128 do assert(weak_outcomes[i]) "
              "end; assert(weak_outcomes.error)") == LUTHR_LUA_OK);

  f->failing = 1;
  for (top = 2; top < 1024 && luthr_lua_checkstack(f->state, 1); ++top)
    push_integer(f->state, top);
  require(top > 2 && top < 1024 && f->failed == 1);
  f->failing = 1;

  for (i = 0; i < 2; ++i) {
    require(luthr_lua_task_collect(f->tasks[i], NULL, &result) ==
            LUTHR_LUA_RUNTIME_OK);
    require(result.status == statuses[i] &&
            result.lua_status == lua_statuses[i] &&
            result.result_count == counts[i]);
    require(luthr_lua_task_poll(f->tasks[i], &result) ==
            LUTHR_LUA_RUNTIME_ERR_STATE);
  }
  require(f->failing == 1 && f->failed == 1);
  f->failing = 0;

  require(luthr_lua_gettop(f->state) == (int)top);
  require(luthr_lua_tothread(f->state, 1) == children[0]);
  require(luthr_lua_tothread(f->state, 2) == children[1]);
  for (i = 2; i < top; ++i) {
    require(luthr_lua_isinteger(f->state, (int)i + 1));
    require(integer(f->state, (int)i + 1) == i);
  }
  luthr_lua_settop(f->state, 2);
  /* Verify that discard releases the values while both handles still exist. */
  require(luthr_lua_l_dostring(
              f->state, "collectgarbage(); assert(next(weak_outcomes)==nil)") ==
          LUTHR_LUA_OK);
  for (i = 0; i < 2; ++i)
    require(luthr_lua_task_free(f->tasks[i]) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_settop(f->state, 0);
  finish(f);
}

static void independent_native_limits(struct fixture *f) {
  struct fixture other = {0};
  struct fixture *peers[2];
  luthr_lua_task_options options = {0};
  luthr_lua_scheduler_stats stats;
  unsigned i, job;

  peers[0] = f;
  peers[1] = &other;
  for (i = 0; i < 2; i++) {
    struct fixture *peer = peers[i];
    init(peer, 0);
    luthr_lua_register(peer->state, "block_in_task", block_in_task);
    options.context = peer;
    for (job = 0; job < 2; job++)
      submit(peer, job, "return block_in_task()", &options);
    lock(peer);
    while (peer->entered < 2)
      change(peer);
    unlock(peer);
  }
  for (i = 0; i < 2; i++) {
    struct fixture *peer = peers[i];
    require(luthr_lua_scheduler_snapshot(peer->scheduler, &stats) ==
            LUTHR_LUA_RUNTIME_OK);
    require(stats.native_active == 2 && stats.native_limit == 2);
    release_block(peer);
    for (job = 0; job < 2; job++) {
      require(await(peer, job, LUTHR_LUA_RUNTIME_OK).result_count == 1);
      discard(peer, job);
    }
    require(luthr_lua_scheduler_snapshot(peer->scheduler, &stats) ==
            LUTHR_LUA_RUNTIME_OK);
    require(stats.native_active == 0);
    finish(peer);
  }
}

static void thread_limit(struct fixture *f) {
  luthr_lua_scheduler_stats stats;
  luthr_lua_task_result result;
  const struct timespec delay = {0, 1000000};
  unsigned i;
  init(f, 0);
  execute(f, "tasks = require('luthr.tasks')");
  require(luthr_lua_scheduler_set_thread_limit(f->scheduler, 2) ==
          LUTHR_LUA_RUNTIME_ERR_ARG);
  require(luthr_lua_scheduler_set_thread_limit(f->scheduler, 5) ==
          LUTHR_LUA_RUNTIME_ERR_ARG);
  require(luthr_lua_scheduler_set_thread_limit(f->scheduler, 3) ==
          LUTHR_LUA_RUNTIME_OK);
  submit(f, 0, "return block()", NULL);
  submit(f, 1, "return block()", NULL);
  lock(f);
  while (f->entered == 0)
    change(f);
  unlock(f);
  require(luthr_lua_task_wait(f->tasks[1], 20, &result) ==
          LUTHR_LUA_RUNTIME_PENDING);
  lock(f);
  require(f->entered == 1);
  unlock(f);
  submit(f, 2,
         "assert(tasks.thread_limit() == 3); "
         "assert(tasks.thread_limit(4) == 4)",
         NULL);
  (void)await(f, 2, LUTHR_LUA_RUNTIME_OK);
  discard(f, 2);
  lock(f);
  while (f->entered < 2)
    change(f);
  unlock(f);
  require(luthr_lua_scheduler_set_thread_limit(f->scheduler, 3) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_snapshot(f->scheduler, &stats) ==
          LUTHR_LUA_RUNTIME_OK);
  require(stats.carrier_limit == 3 && stats.native_limit == 1 &&
          stats.native_active == 2);
  require(luthr_lua_process_set_thread_limit(3) == LUTHR_LUA_RUNTIME_BUSY);
  release_block(f);
  for (i = 0; i < 2; i++) {
    (void)await(f, i, LUTHR_LUA_RUNTIME_OK);
    discard(f, i);
  }
  /* The process budget is released only after the surplus pthread joins. */
  for (i = 0; i < 2000; i++) {
    luthr_lua_runtime_status status = luthr_lua_process_set_thread_limit(3);
    if (status == LUTHR_LUA_RUNTIME_OK)
      break;
    require(status == LUTHR_LUA_RUNTIME_BUSY);
    nanosleep(&delay, NULL);
  }
  require(i < 2000);
  require(luthr_lua_process_set_thread_limit(4) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_set_thread_limit(f->scheduler, 4) ==
          LUTHR_LUA_RUNTIME_OK);
  lock(f);
  f->entered = f->release = 0;
  unlock(f);
  submit(f, 0, "return block()", NULL);
  submit(f, 1, "return block()", NULL);
  lock(f);
  while (f->entered < 2)
    change(f);
  unlock(f);
  release_block(f);
  for (i = 0; i < 2; i++) {
    (void)await(f, i, LUTHR_LUA_RUNTIME_OK);
    discard(f, i);
  }
  finish(f);
}

static void process_thread_limit(struct fixture *f) {
  luthr_lua_runtime *runtime;
  luthr_lua_scheduler *scheduler;
  luthr_lua_scheduler_config config = {0};
  require(luthr_lua_process_thread_limit() == 10000);
  require(luthr_lua_process_set_thread_limit(1) == LUTHR_LUA_RUNTIME_ERR_ARG);
  require(luthr_lua_process_set_thread_limit(4) == LUTHR_LUA_RUNTIME_OK);
  init(f, 0);
  require(luthr_lua_runtime_new(&runtime) == LUTHR_LUA_RUNTIME_OK);
  config.parallelism = 1;
  config.carrier_limit = 2;
  require(luthr_lua_scheduler_new(luthr_lua_runtime_state(runtime), &config,
                                  &scheduler) == LUTHR_LUA_RUNTIME_ERR_ALLOC);
  require(scheduler == NULL);
  finish(f);
  require(luthr_lua_scheduler_new(luthr_lua_runtime_state(runtime), &config,
                                  &scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_runtime_free(runtime);
}

static void load_error(struct fixture *f) {
  int i;
  init(f, 0);
  require(luthr_lua_checkstack(f->state, 64));
  for (i = 0; i < 64; ++i)
    luthr_lua_pushboolean(f->state, i & 1);
  require(luthr_lua_task_submit_buffer(
              f->scheduler, (const unsigned char *)"local =", 7, "=bad-task",
              NULL, &f->tasks[0]) == LUTHR_LUA_RUNTIME_ERR_LOAD);
  require(f->tasks[0] == NULL && luthr_lua_gettop(f->state) == 65 &&
          luthr_lua_type(f->state, -1) == LUTHR_LUA_TSTRING);
  luthr_lua_pop(f->state, 1);
  submit(f, 0, "return 42", NULL);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  discard(f, 0);
  require(luthr_lua_gettop(f->state) == 64);
  for (i = 0; i < 64; ++i)
    require(luthr_lua_toboolean(f->state, i + 1) == (i & 1));
  luthr_lua_settop(f->state, 0);
  finish(f);
}

static int preload_opener(void *state) {
  push_integer((luthr_lua_state *)state, 42);
  return 1;
}

static void preload_registration(struct fixture *f) {
  static const unsigned char source[] = "return 91";
  unsigned i;
  char name[32];

  init(f, 0);
  submit(f, 0,
         "block(); for i=1,32 do "
         "local c,l='preload_c'..i,'preload_lua'..i; "
         "while package.preload[c]==nil do end; assert(require(c)==42); "
         "while package.preload[l]==nil do end; assert(require(l)==91) end",
         NULL);
  entered(f);
  release_block(f);
  for (i = 1; i <= 32; ++i) {
    snprintf(name, sizeof(name), "preload_c%u", i);
    require(luthr_lua_runtime_register_c_module(
                f->runtime, name, preload_opener) == LUTHR_LUA_RUNTIME_OK);
    snprintf(name, sizeof(name), "preload_lua%u", i);
    require(luthr_lua_runtime_register_lua_module(f->runtime, name, source,
                                                  sizeof(source) - 1, name) ==
            LUTHR_LUA_RUNTIME_OK);
  }
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  discard(f, 0);
  finish(f);
}

static void *raw_allocate(void *context, void *old, size_t old_size,
                          size_t size) {
  void *block;
  if (size == 0) {
    if (old != NULL)
      deallocate(context, old, old_size);
    return NULL;
  }
  block = allocate(context, size);
  if (block != NULL && old != NULL) {
    memcpy(block, old, old_size < size ? old_size : size);
    deallocate(context, old, old_size);
  }
  return block;
}
static int raw_context(luthr_lua_state *L) {
  require(luthr_lua_task_context(L) == active);
  push_integer(L, 42);
  return 1;
}
static void raw_vm(struct fixture *f) {
  luthr_lua_scheduler_config config;
  luthr_lua_task_options options;
  struct invocation call;
  pthread_t thread;
  memset(&config, 0, sizeof(config));
  config.parallelism = 1;
  config.native_limit = 2;
  config.carrier_limit = 3;
  memset(&options, 0, sizeof(options));
  options.context = f;
  options.instruction_limit = 1000;
  active = f;
  require(pthread_mutex_init(&f->mutex, NULL) == 0);
  require(pthread_cond_init(&f->changed, NULL) == 0);
  f->state = luthr_lua_newstate(raw_allocate, f, 42);
  require(f->state != NULL);
  luthr_lua_l_openlibs(f->state);
  luthr_lua_register(f->state, "raw_context", raw_context);
  luthr_lua_register(f->state, "block", block);
  require(luthr_lua_scheduler_new(f->state, &config, &f->scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  submit(f, 0,
         "debug.sethook(nil); assert(raw_context()==42); return "
         "pcall(function() while true do end end)",
         &options);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_ERR_LIMIT);
  discard(f, 0);
  submit(f, 0,
         "child=coroutine.create(function() assert(debug.gethook()~=nil); "
         "coroutine.yield(); assert(debug.gethook()==nil); local n=0; "
         "for i=1,2000 do n=n+i end; return n end); "
         "assert(coroutine.resume(child)); return block()",
         &options);
  entered(f);
  submit(f, 1,
         "local ok,n=coroutine.resume(child); assert(ok,n); "
         "assert(n==2001000); return n",
         NULL);
  (void)await(f, 1, LUTHR_LUA_RUNTIME_OK);
  discard(f, 1);
  release_block(f);
  (void)await(f, 0, LUTHR_LUA_RUNTIME_OK);
  discard(f, 0);
  require(luthr_lua_l_loadstring(f->state, "local n=...; return n+40") ==
          LUTHR_LUA_OK);
  require(luthr_lua_callback_new(f->scheduler, f->state, 1, NULL,
                                 &f->callback) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_pop(f->state, 1);
  memset(&call, 0, sizeof(call));
  call.fixture = f;
  call.argument = 2;
  require(pthread_create(&thread, NULL, provider, &call) == 0);
  require(pthread_join(thread, NULL) == 0);
  require(call.status == LUTHR_LUA_RUNTIME_OK && call.value == 42);
  require(luthr_lua_callback_revoke(f->callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_callback_free(f->callback) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_free(f->scheduler) == LUTHR_LUA_RUNTIME_OK);
  luthr_lua_close(f->state);
  require(f->live == 0);
  require(pthread_cond_destroy(&f->changed) == 0);
  require(pthread_mutex_destroy(&f->mutex) == 0);
}
int main(int argc, char **argv) {
  struct fixture *f = calloc(1, sizeof(*f));
  require(argc == 2 && f != NULL);
  if (strcmp(argv[1], "results") == 0)
    results(f);
  else if (strcmp(argv[1], "notifications") == 0)
    notifications(f);
  else if (strcmp(argv[1], "prepared") == 0)
    prepared(f);
  else if (strcmp(argv[1], "parallel_load") == 0)
    parallel_load(f);
  else if (strcmp(argv[1], "budget") == 0)
    budget(f, 0);
  else if (strcmp(argv[1], "raw_policy") == 0)
    budget(f, 1);
  else if (strcmp(argv[1], "traces") == 0)
    traces(f, 0);
  else if (strcmp(argv[1], "blocked_trace") == 0)
    traces(f, 1);
  else if (strcmp(argv[1], "revoked_default_trace") == 0)
    revoked_default_trace(f);
  else if (strcmp(argv[1], "active_default_trace") == 0)
    active_default_trace(f);
  else if (strcmp(argv[1], "detached_warning_trace") == 0)
    detached_warning_trace(f);
  else if (strcmp(argv[1], "defaults") == 0)
    defaults(f);
  else if (strcmp(argv[1], "nested") == 0)
    nested_test(f);
  else if (strcmp(argv[1], "shutdown") == 0)
    shutdown_test(f);
  else if (strcmp(argv[1], "detached_counts") == 0)
    detached_counts(f);
  else if (strcmp(argv[1], "detached_channel_shutdown") == 0)
    detached_channel_shutdown(f, 0);
  else if (strcmp(argv[1], "detached_channel_shutdown_serial") == 0)
    detached_channel_shutdown(f, 1);
  else if (strcmp(argv[1], "detached_shutdown") == 0)
    detached_shutdown(f);
  else if (strcmp(argv[1], "detached_vms") == 0)
    detached_vms(f);
  else if (strcmp(argv[1], "replacement") == 0)
    scheduler_replacement(f);
  else if (strcmp(argv[1], "callback") == 0)
    callbacks(f, 0);
#ifdef LUTHR_TEST_CALLBACK_ENTRY
  else if (strcmp(argv[1], "callback_retirement") == 0)
    callback_retirement(f);
#endif
  else if (strcmp(argv[1], "callback_budget") == 0)
    callbacks(f, 1);
  else if (strcmp(argv[1], "callback_default_budget") == 0)
    callback_default_budget(f);
  else if (strcmp(argv[1], "callback_shutdown") == 0)
    callbacks(f, 2);
  else if (strcmp(argv[1], "callback_admission") == 0)
    callback_admission(f, 0, 0);
  else if (strcmp(argv[1], "callback_yield") == 0)
    callback_yield(f);
  else if (strcmp(argv[1], "callback_handoff") == 0)
    callback_handoff(f);
  else if (strcmp(argv[1], "callback_automatic") == 0)
    callback_admission(f, 0, 1);
  else if (strcmp(argv[1], "callback_shared") == 0)
    callback_admission(f, 1, 0);
  else if (strcmp(argv[1], "callback_oom") == 0)
    callbacks(f, 4);
  else if (strcmp(argv[1], "pin") == 0)
    pin_test(f, 0);
  else if (strcmp(argv[1], "pin_cancel") == 0)
    pin_test(f, 1);
  else if (strcmp(argv[1], "oom") == 0)
    allocation_failure(f, 0);
  else if (strcmp(argv[1], "collect_oom") == 0)
    allocation_failure(f, 1);
  else if (strcmp(argv[1], "discard_oom") == 0)
    discard_without_host_stack(f);
  else if (strcmp(argv[1], "automatic") == 0)
    automatic(f);
  else if (strcmp(argv[1], "independent_native_limits") == 0)
    independent_native_limits(f);
  else if (strcmp(argv[1], "thread_limit") == 0)
    thread_limit(f);
  else if (strcmp(argv[1], "process_thread_limit") == 0)
    process_thread_limit(f);
  else if (strcmp(argv[1], "load_error") == 0)
    load_error(f);
  else if (strcmp(argv[1], "preload_registration") == 0)
    preload_registration(f);
  else if (strcmp(argv[1], "raw_vm") == 0)
    raw_vm(f);
  else
    abort();
  free(f);
  return 0;
}
