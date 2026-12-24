/* Standalone host-entry replay. All timed cases use the public Lua ABI. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <inttypes.h>
#include <lauxlib.h>
#include <lualib.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef EMBED_SDK
#include <luthr/tasks.h>
#endif

#define check(c)                                                               \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "embed:%d: %s\n", __LINE__, #c);                         \
      abort();                                                                 \
    }                                                                          \
  } while (0)

enum { CONSTANT, LOOKUP, EAGER, LAZY };
enum { FRESH, REUSE, SEPARATE, IDLE, REGISTERED, PER_THREAD };
enum { MAX_READERS = 32 };
struct options {
  const char *script;
  unsigned operation, mode, readers, calls, size, varied, updates, counted, gc;
};
struct meter {
  uint64_t allocations, bytes, live;
};
struct vm {
  lua_State *parent, *reuse;
  int read, publish;
  pthread_mutex_t lock;
  struct meter meter;
#ifdef EMBED_SDK
  luthr_lua_scheduler *scheduler;
  luthr_lua_callback *callback[MAX_READERS + 1];
#endif
};
struct run {
  struct options config;
  pthread_mutex_t lock;
  pthread_cond_t changed;
  unsigned ready, started, offered;
  uint64_t published, max_publish;
};
struct worker {
  struct run *run;
  struct vm *vm;
  unsigned index, busy, last;
  uint64_t *latencies, wait;
#ifdef EMBED_WAITS
  uint64_t *waits;
#endif
  pthread_t thread;
};
struct request {
  unsigned operation, update;
  char path[32], result[64];
  lua_Integer generation;
};

#ifdef EMBED_SWEEP
#include <lgc.h>
static uint64_t scanned;
void __real_luaC_scansweep(lua_State *, LuaSweepWork *);
void __wrap_luaC_scansweep(lua_State *L, LuaSweepWork *work) {
  scanned += work->count;
  __real_luaC_scansweep(L, work);
}
#endif

static uint64_t now(clockid_t clock) {
  struct timespec time;
  check(clock_gettime(clock, &time) == 0);
  return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

/* Both runtimes serialize calls to the allocator within one VM. */
static void *metered(void *ud, void *ptr, size_t old, size_t size) {
  struct meter *m = ud;
  void *p;
  if (!ptr)
    old = 0;
  if (!size) {
    free(ptr);
    m->live -= old;
    return NULL;
  }
  p = realloc(ptr, size);
  if (p) {
    m->allocations++;
    m->bytes += size;
    m->live += size;
    m->live -= old;
  }
  return p;
}

static void success(lua_State *L, int status) {
  if (status != LUA_OK) {
    const char *message = lua_tostring(L, -1);
    fprintf(stderr, "embed: %s\n", message ? message : "non-string error");
    abort();
  }
}

static void hook(lua_State *L, lua_Debug *ar) {
  (void)L;
  (void)ar;
}

static const char *const fields[] = {"txn", "sf",  "f",   "sc",
                                     "c",   "req", "res", "http"};
static void object(lua_State *L, const char *name, const char *path,
                   int capacity) {
  lua_createtable(L, 1, capacity);
  char *data = lua_newuserdatauv(L, 32, 0);
  strcpy(data, path);
  lua_rawseti(L, -2, 1);
  luaL_setmetatable(L, name);
}
static int path(lua_State *L) {
  lua_rawgeti(L, 1, 1);
  lua_pushstring(L, lua_touserdata(L, -1));
  return 1;
}
static int lazy_field(lua_State *L) {
  const char *key = luaL_checkstring(L, 2);
  if (strcmp(key, "sf") != 0)
    return 0;
  lua_rawgeti(L, 1, 1);
  object(L, "sf", lua_touserdata(L, -1), 0);
  lua_pushvalue(L, -1);
  lua_setfield(L, 1, key);
  return 1;
}

static void setup(struct vm *vm, const struct options *o) {
  lua_State *L = vm->parent =
      lua_newstate(o->counted ? metered : luaL_alloc, &vm->meter, 0);
  check(L);
  check(!pthread_mutex_init(&vm->lock, NULL));
  luaL_openlibs(L);
  lua_gc(L, o->gc);
  for (unsigned i = 0; i < 8; i++) {
    check(luaL_newmetatable(L, fields[i]));
    if (i == 1) {
      lua_pushcfunction(L, path);
      lua_setfield(L, -2, "path");
      lua_pushvalue(L, -1);
      lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);
  }
  check(luaL_newmetatable(L, "lazy_txn"));
  lua_pushcfunction(L, lazy_field);
  lua_setfield(L, -2, "__index");
  lua_pop(L, 1);
  success(L, luaL_loadfile(L, o->script));
  lua_pushinteger(L, o->size);
  lua_pushstring(L, o->operation == CONSTANT ? "constant"
                    : o->operation == LOOKUP ? "lookup"
                                             : "transaction");
  success(L, lua_pcall(L, 2, 2, 0));
  vm->publish = luaL_ref(L, LUA_REGISTRYINDEX);
  vm->read = luaL_ref(L, LUA_REGISTRYINDEX);
  if (o->mode == REUSE)
    vm->reuse = lua_newthread(L);
#ifdef EMBED_SDK
  if (o->mode >= IDLE) {
    luthr_lua_scheduler_config config = {0};
    config.parallelism = o->readers;
    config.callback_limit = o->readers + 1;
    check(luthr_lua_scheduler_new(L, &config, &vm->scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
    if (o->mode >= REGISTERED) {
      for (unsigned i = 0; i < o->readers + (o->updates != 0); i++) {
        if (o->mode == REGISTERED && i && i < o->readers)
          continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX,
                    i == o->readers ? vm->publish : vm->read);
        check(luthr_lua_callback_new(vm->scheduler, L, o->readers, NULL,
                                     &vm->callback[i]) == LUTHR_LUA_RUNTIME_OK);
        lua_pop(L, 1);
      }
    }
  }
#endif
}

static void teardown(struct vm *vm, unsigned readers) {
#ifdef EMBED_SDK
  for (unsigned i = 0; i <= readers; i++) {
    if (vm->callback[i]) {
      check(luthr_lua_callback_revoke(vm->callback[i]) == LUTHR_LUA_RUNTIME_OK);
      check(luthr_lua_callback_free(vm->callback[i]) == LUTHR_LUA_RUNTIME_OK);
    }
  }
  if (vm->scheduler)
    check(luthr_lua_scheduler_free(vm->scheduler) == LUTHR_LUA_RUNTIME_OK);
#else
  (void)readers;
#endif
  lua_close(vm->parent);
  check(vm->meter.live == 0);
  check(!pthread_mutex_destroy(&vm->lock));
}

static int arguments(lua_State *L, struct request *req) {
  if (req->update)
    lua_pushinteger(L, req->update);
  else if (req->operation == CONSTANT)
    return 0;
  else if (req->operation == LOOKUP)
    lua_pushstring(L, req->path);
  else if (req->operation == LAZY)
    object(L, "lazy_txn", req->path, 1);
  else {
    object(L, fields[0], req->path, 7);
    for (unsigned i = 1; i < 8; i++) {
      object(L, fields[i], req->path, 0);
      lua_setfield(L, -2, fields[i]);
    }
  }
  return 1;
}

static void consume(lua_State *L, struct request *req) {
  int count = req->update ? 1 : 2;
  check(lua_isinteger(L, -count));
  req->generation = lua_tointeger(L, -count);
  if (!req->update) {
    size_t length;
    const char *result = lua_tolstring(L, -1, &length);
    check(result && length < sizeof(req->result) && !memchr(result, 0, length));
    memcpy(req->result, result, length + 1);
  }
  lua_pop(L, count);
}

#ifdef EMBED_SDK
static void invoke(lua_State *L, void *context) {
  struct request *req = context;
  int n = arguments(L, req);
  lua_call(L, n, req->update ? 1 : 2);
  consume(L, req);
}
#endif

static void call(struct worker *worker, struct request *req) {
  struct vm *vm = worker->vm;
  const struct options *o = &worker->run->config;
  lua_State *parent = vm->parent, *L;
  int ref = LUA_NOREF, n;
#ifdef EMBED_SDK
  if (o->mode >= REGISTERED) {
    unsigned index = o->mode == REGISTERED && !req->update ? 0 : worker->index;
    char error[256];
    for (;;) {
      int status = luthr_lua_callback_call(vm->callback[index], invoke, req,
                                           NULL, error, sizeof(error));
      if (status == LUTHR_LUA_RUNTIME_OK)
        return;
      if (status != LUTHR_LUA_RUNTIME_BUSY) {
        fprintf(stderr, "callback %d: %s\n", status, error);
        abort();
      }
      worker->busy++;
    }
  }
#endif
  int shared = o->mode != SEPARATE && (o->readers > 1 || o->updates);
  if (shared) {
    uint64_t start = now(CLOCK_MONOTONIC);
    check(!pthread_mutex_lock(&vm->lock));
    worker->wait += now(CLOCK_MONOTONIC) - start;
  }
  L = vm->reuse;
  if (!L) {
    L = lua_newthread(parent);
    ref = luaL_ref(parent, LUA_REGISTRYINDEX);
  }
  lua_sethook(L, hook, LUA_MASKCOUNT, 10000);
  lua_rawgeti(L, LUA_REGISTRYINDEX, req->update ? vm->publish : vm->read);
  n = arguments(L, req);
  if (vm->reuse)
    success(L, lua_pcall(L, n, req->update ? 1 : 2, 0));
  else {
    int results = 0;
    success(L, lua_resume(L, NULL, n, &results));
    check(results == (req->update ? 1 : 2));
  }
  consume(L, req);
  if (!vm->reuse)
    luaL_unref(parent, LUA_REGISTRYINDEX, ref);
  if (shared)
    check(!pthread_mutex_unlock(&vm->lock));
}

static unsigned lookup(struct worker *worker, unsigned i, uint64_t *latency) {
  const struct options *o = &worker->run->config;
  struct request req = {0};
  char expected[64];
  unsigned id =
      o->varied
          ? 1 + (unsigned)(((uint64_t)i * 48271 + worker->index) % o->size)
          : 42;
  req.operation = o->operation;
  snprintf(req.path, sizeof(req.path), "/%u", id);
  uint64_t start = now(CLOCK_MONOTONIC);
  call(worker, &req);
  *latency = now(CLOCK_MONOTONIC) - start;
  check(req.generation >= worker->last && req.generation <= o->updates);
  worker->last = (unsigned)req.generation;
  snprintf(expected, sizeof(expected), "%u:%u", worker->last, id);
  check(!strcmp(req.result, expected));
  return worker->last;
}

static void *execute(void *context) {
  struct worker *worker = context;
  struct run *r = worker->run;
  const struct options *o = &r->config;
  check(!pthread_mutex_lock(&r->lock));
  r->ready++;
  check(!pthread_cond_broadcast(&r->changed));
  while (!r->started)
    check(!pthread_cond_wait(&r->changed, &r->lock));
  check(!pthread_mutex_unlock(&r->lock));
  if (worker->index == o->readers) {
    for (unsigned i = 1; i <= o->updates; i++) {
      struct request req = {0};
      req.update = i;
      check(!pthread_mutex_lock(&r->lock));
      while (r->offered < i)
        check(!pthread_cond_wait(&r->changed, &r->lock));
      check(!pthread_mutex_unlock(&r->lock));
      uint64_t start = now(CLOCK_MONOTONIC);
      call(worker, &req);
      uint64_t elapsed = now(CLOCK_MONOTONIC) - start;
      check(req.generation == i);
      r->published += elapsed;
      if (elapsed > r->max_publish)
        r->max_publish = elapsed;
    }
  } else {
    unsigned next = 0;
    for (unsigned i = 0; i < o->calls; i++) {
      if (worker->index == 0 && next < o->updates &&
          i == (uint64_t)next * o->calls / o->updates) {
        check(!pthread_mutex_lock(&r->lock));
        r->offered = ++next;
        check(!pthread_cond_signal(&r->changed));
        check(!pthread_mutex_unlock(&r->lock));
      }
#ifdef EMBED_WAITS
      uint64_t before = worker->wait;
#endif
      lookup(worker, i, &worker->latencies[i]);
#ifdef EMBED_WAITS
      worker->waits[i] = worker->wait - before;
#endif
    }
  }
  return NULL;
}
static int compare(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

#ifdef EMBED_WAITS
/* Keep each wait paired with its read through the end of timing. The
 * slowest reads need not be the reads with the longest lock waits. */
static void report_waits(uint64_t *latencies, uint64_t *waits, size_t total,
                         uint64_t expected) {
  size_t rank = total - total / 100 - 1;
  uint64_t sum = 0, tail_wait = 0, tail_service = 0;
  uint64_t *scratch = calloc(total, sizeof(*scratch));
  check(scratch);
  memcpy(scratch, latencies, total * sizeof(*scratch));
  qsort(latencies, total, sizeof(*latencies), compare);
  uint64_t threshold = latencies[rank];
  for (size_t i = 0; i < total; ++i) {
    check(waits[i] <= scratch[i]);
    sum += waits[i];
    if (scratch[i] >= threshold) {
      tail_wait += waits[i];
      tail_service += scratch[i];
    }
    scratch[i] -= waits[i];
  }
  check(sum == expected);
  qsort(scratch, total, sizeof(*scratch), compare);
  qsort(waits, total, sizeof(*waits), compare);
  printf("%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t", waits[rank],
         scratch[rank], tail_wait, tail_service);
  free(scratch);
}
#endif

static unsigned number(const char *text, unsigned low, unsigned high) {
  char *end;
  unsigned long n = strtoul(text, &end, 10);
  check(end != text && !*end && *text != '-' && n >= low && n <= high);
  return (unsigned)n;
}
static unsigned option(const char *name, const char **list) {
  for (unsigned i = 0; list[i]; i++)
    if (!strcmp(list[i], name))
      return i;
  fprintf(stderr, "unknown option %s\n", name);
  exit(2);
}
static uint64_t heap(struct vm *vms, unsigned count) {
  uint64_t bytes = 0;
  for (unsigned i = 0; i < count; i++) {
    lua_State *L = vms[i].parent;
    lua_gc(L, LUA_GCCOLLECT);
    bytes += (uint64_t)lua_gc(L, LUA_GCCOUNT) * 1024 + lua_gc(L, LUA_GCCOUNTB);
  }
  return bytes;
}

int main(int argc, char **argv) {
  const char *ops[] = {"constant", "lookup", "eager", "lazy", NULL};
  const char *modes[] = {"fresh", "reuse",      "separate",
#ifdef EMBED_SDK
                         "idle",  "registered", "per-thread",
#endif
                         NULL};
  const char *collectors[] = {"incremental", "generational", NULL};
  struct run run = {0};
  struct options *o = &run.config;
  struct vm vms[MAX_READERS] = {0};
  struct worker workers[MAX_READERS + 1] = {0};
  uint64_t start, cpu, elapsed, wait = 0, allocs = 0, bytes = 0, busy = 0,
                                after = 0;
  unsigned latest = 0;
  if (argc != 11) {
    fprintf(stderr,
            "usage: %s policy.lua operation mode readers calls routes varied "
            "updates metered collector\n",
            argv[0]);
    return 2;
  }
  /* A loader warning about a missing comparison library must never
   * silently turn the run into another sample of the default runtime. */
  const char *library = getenv("EMBED_LIBRARY");
  if (library) {
    Dl_info info;
    struct stat expected, actual;
    if (!dladdr(dlsym(RTLD_DEFAULT, "lua_resume"), &info) ||
        stat(library, &expected) || stat(info.dli_fname, &actual) ||
        actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino) {
      fprintf(stderr, "embed: expected lua_resume from %s\n", library);
      return 2;
    }
  }
  o->script = argv[1];
  o->operation = option(argv[2], ops);
  o->mode = option(argv[3], modes);
  o->readers = number(argv[4], 1, MAX_READERS);
  o->calls = number(argv[5], 1, 10000000);
  o->size = number(argv[6], 42, 1000000);
  o->varied = number(argv[7], 0, 1);
  o->updates = number(argv[8], 0, o->calls);
  o->counted = number(argv[9], 0, 1);
  o->gc = option(argv[10], collectors) ? LUA_GCGEN : LUA_GCINC;
  check(o->operation != CONSTANT || (!o->varied && !o->updates));
  check(!o->updates || o->mode != SEPARATE);
  unsigned count = o->mode == SEPARATE ? o->readers : 1;
  unsigned threads = o->readers + (o->updates != 0);
  size_t total = (size_t)o->readers * o->calls;
  uint64_t *latencies = calloc(total, sizeof(*latencies));
  check(latencies);
#ifdef EMBED_WAITS
  uint64_t *waits = calloc(total, sizeof(*waits));
  check(waits);
#endif
  check(!pthread_mutex_init(&run.lock, NULL));
  check(!pthread_cond_init(&run.changed, NULL));
  for (unsigned i = 0; i < count; i++)
    setup(&vms[i], o);
  for (unsigned i = 0; i < threads; i++) {
    struct worker *w = &workers[i];
    w->run = &run;
    w->index = i;
    w->vm = &vms[i % count];
    if (i < o->readers) {
      w->latencies = &latencies[(size_t)i * o->calls];
#ifdef EMBED_WAITS
      w->waits = &waits[(size_t)i * o->calls];
#endif
      for (unsigned j = 0; j < 1000; j++)
        lookup(w, j, w->latencies);
      w->wait = 0;
    }
  }
  uint64_t before = heap(vms, count);
  for (unsigned i = 0; i < count; i++)
    vms[i].meter.allocations = vms[i].meter.bytes = 0;
#ifdef EMBED_SWEEP
  check(threads == 1);
  scanned = 0;
#endif
  if (threads > 1) {
    for (unsigned i = 0; i < threads; i++)
      check(!pthread_create(&workers[i].thread, NULL, execute, &workers[i]));
    check(!pthread_mutex_lock(&run.lock));
    while (run.ready < threads)
      check(!pthread_cond_wait(&run.changed, &run.lock));
  }
  run.started = 1;
  cpu = now(CLOCK_PROCESS_CPUTIME_ID);
  start = now(CLOCK_MONOTONIC);
  if (threads == 1)
    execute(workers);
  else {
    check(!pthread_cond_broadcast(&run.changed));
    check(!pthread_mutex_unlock(&run.lock));
    for (unsigned i = 0; i < threads; i++)
      check(!pthread_join(workers[i].thread, NULL));
  }
  elapsed = now(CLOCK_MONOTONIC) - start;
  cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu;
  for (unsigned i = 0; i < o->readers; i++) {
    busy += workers[i].busy;
    wait += workers[i].wait;
    if (workers[i].last > latest)
      latest = workers[i].last;
  }
  for (unsigned i = 0; i < count; i++) {
    allocs += vms[i].meter.allocations;
    bytes += vms[i].meter.bytes;
  }
#ifdef EMBED_SWEEP
  printf("%" PRIu64 "\t", scanned);
#endif
  uint64_t collect = now(CLOCK_PROCESS_CPUTIME_ID);
  after = heap(vms, count);
  collect = now(CLOCK_PROCESS_CPUTIME_ID) - collect;
  uint64_t service = 0;
  for (size_t i = 0; i < total; i++)
    service += latencies[i];
  if (o->updates) {
    uint64_t latency;
    check(run.offered == o->updates);
    for (unsigned i = 0; i < o->readers; i++)
      check(lookup(&workers[i], i, &latency) == o->updates);
  }
  for (unsigned i = 0; i < count; i++)
    teardown(&vms[i], o->readers);
  check(!pthread_mutex_destroy(&run.lock));
  check(!pthread_cond_destroy(&run.changed));
#ifdef EMBED_WAITS
  report_waits(latencies, waits, total, wait);
  free(waits);
#else
  qsort(latencies, total, sizeof(*latencies), compare);
#endif
  printf("%" PRIu64 "\t%" PRIu64 "\t%zu\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64
         "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64
         "\t%" PRIu64 "\t%" PRIu64 "\t%u\t%" PRIu64 "\t%" PRIu64 "\n",
         service, collect, total, elapsed, cpu, latencies[(total - 1) / 2],
         latencies[total - total / 100 - 1], wait, busy, allocs, bytes, before,
         after, latest, run.published, run.max_publish);
  free(latencies);
  return 0;
}
