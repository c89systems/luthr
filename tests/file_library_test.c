#define _GNU_SOURCE
#include <errno.h>
#include <laccess.h>
#include <lapi.h>
#include <lauxlib.h>
#include <lstate.h>
#include <lualib.h>
#include <luthr/lua_runtime.h>
#include <luthr/tasks.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define require(c)                                                             \
  do {                                                                         \
    if (!(c)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                  \
      abort();                                                                 \
    }                                                                          \
  } while (0)
struct fixture {
  lua_State *state, *line_reader, *writer;
  luthr_lua_runtime *runtime;
  const char *mode, *directory;
  char *path;
  size_t live;
  unsigned remaining, failures, opened, closed, released, finalized, admissions;
  int deny, fail_open, armed, pinned;
  int wait_for_read;
  sem_t reading;
  int wait_for_buffered_read;
  sem_t resume_read;
  int wait_for_write, borrow_write;
  sem_t writing, resume_write;
  pthread_t carrier;
};
static struct fixture *active;
FILE *__real_fopen(const char *, const char *);
int __real_fclose(FILE *);
size_t __real_fwrite(const void *, size_t, size_t, FILE *);
FILE *__wrap_fopen(const char *path, const char *mode) {
  FILE *file;
  if (active->fail_open) {
    errno = EMFILE;
    return NULL;
  }
  file = __real_fopen(path, mode);
  if (file)
    active->opened++;
  return file;
}
/* Both entrypoints have 64-bit offsets on the supported x86_64 targets. */
FILE *__wrap_fopen64(const char *path, const char *mode) {
  return __wrap_fopen(path, mode);
}
int __wrap_fclose(FILE *file) {
  __atomic_add_fetch(&active->closed, 1, __ATOMIC_RELAXED);
  return __real_fclose(file);
}
int __real_luaA_cachedregistryfield(lua_State *, const char *, TValue *);
int __wrap_luaA_cachedregistryfield(lua_State *state, const char *name,
                                    TValue *value) {
  int found = __real_luaA_cachedregistryfield(state, name, value);
  if (active->borrow_write && active->writer == state &&
      luaX_nativebusy(
          __atomic_load_n(&state->stack_gate.native_state, __ATOMIC_ACQUIRE)) &&
      strcmp(name, LUA_FILEHANDLE) == 0) {
    /* Hold the short claim until the borrower has published its context. */
    active->borrow_write = 0;
    require(sem_post(&active->writing) == 0);
    while (!luaX_boundcontext(state))
      sched_yield();
  }
  return found;
}
size_t __wrap_fwrite(const void *data, size_t size, size_t count, FILE *file) {
  if (__atomic_load_n(&active->wait_for_write, __ATOMIC_RELAXED) > 0 &&
      __atomic_sub_fetch(&active->wait_for_write, 1, __ATOMIC_ACQ_REL) == 0) {
    int status;
    require(!active->borrow_write);
    require(luaE_getnativestackcontext()->file_leases != NULL);
    require(sem_post(&active->writing) == 0);
    do {
      status = sem_wait(&active->resume_write);
    } while (status == -1 && errno == EINTR);
    require(status == 0);
  }
  return __real_fwrite(data, size, count, file);
}
static void *allocate(void *context, void *old, size_t old_size, size_t size) {
  struct fixture *test = context;
  void *memory;
  if (old == NULL)
    old_size = 0;
  if (!size) {
    test->live -= old_size;
    free(old);
    return NULL;
  }
  if (test->deny && size > old_size) {
    if (!test->remaining) {
      test->failures++;
      return NULL;
    }
    test->remaining--;
  }
  memory = malloc(size);
  if (memory) {
    if (old) {
      memcpy(memory, old, old_size < size ? old_size : size);
      free(old);
    }
    test->live = test->live - old_size + size;
  }
  return memory;
}
static void *host_allocate(void *context, size_t size) {
  return allocate(context, NULL, 0, size);
}
static void host_free(void *context, void *p, size_t size) {
  (void)allocate(context, p, size, 0);
}
static int capture(void *state) {
  active->state = state;
  return 0;
}
static void execute(lua_State *state, const char *source) {
  int status = luaL_loadstring(state, source);
  if (status == LUA_OK)
    status = lua_pcall(state, 0, 0, 0);
  if (status != LUA_OK)
    fprintf(stderr, "file library: %s\n", lua_tostring(state, -1));
  require(status == LUA_OK);
}

static void check_process_status(lua_State *state) {
  int status = system("exit 7");
  require(status > 0);
  errno = ENOSYS;
  require(luaL_execresult(state, status) == 3);
  require(lua_isnil(state, -3) && lua_isstring(state, -2));
  require(strcmp(lua_tostring(state, -2), "exit") == 0);
  require(lua_tointeger(state, -1) == 7);
  lua_pop(state, 3);

  errno = ECHILD;
  require(luaL_execresult(state, -1) == 3);
  require(lua_isnil(state, -3) && lua_isstring(state, -2));
  require(lua_tointeger(state, -1) == ECHILD);
  lua_pop(state, 3);
}
void __real_flockfile(FILE *file);
int __real_ftrylockfile(FILE *file);
int __wrap_ftrylockfile(FILE *file) {
  if (__atomic_exchange_n(&active->wait_for_buffered_read, 0,
                          __ATOMIC_ACQ_REL)) {
    int status;
    require(sem_post(&active->reading) == 0);
    do {
      status = sem_wait(&active->resume_read);
    } while (status == -1 && errno == EINTR);
    require(status == 0);
  }
  return __real_ftrylockfile(file);
}
void __wrap_flockfile(FILE *file) {
  if (__atomic_exchange_n(&active->wait_for_read, 0, __ATOMIC_ACQ_REL))
    require(sem_post(&active->reading) == 0);
  if (active->line_reader != NULL) {
    lua_State *reader = active->line_reader;
    unsigned closed = active->closed;
    active->line_reader = NULL;
    require(luaX_boundcontext(reader) == NULL);
    execute(active->state,
            "assert(debug.setupvalue(iter,1,nil)); "
            "collectgarbage('collect'); collectgarbage('collect')");
    require(active->closed == closed);
  }
  __real_flockfile(file);
}
static void read_lines(struct fixture *test, int keep_newline) {
  lua_State *state = test->state;
  lua_State *reader;
  unsigned closed = test->closed;
  int results;
  execute(state, keep_newline ? "iter=assert(io.open(path,'rb')):lines('L')"
                              : "iter=assert(io.open(path,'rb')):lines()");
  reader = lua_newthread(state);
  require(luaL_loadstring(reader, "return iter(false)") == LUA_OK);
  test->line_reader = reader;
  require(lua_resume(reader, NULL, 0, &results) == LUA_OK);
  require(test->line_reader == NULL && results == 1);
  require(strcmp(lua_tostring(reader, -1),
                 keep_newline ? "return marker,42,nil,7\n"
                              : "return marker,42,nil,7") == 0);
  lua_pop(state, 1);
  lua_gc(state, LUA_GCCOLLECT);
  lua_gc(state, LUA_GCCOLLECT);
  require(test->closed == closed + 1);
}

static void blocked_lines(struct fixture *test) {
  static const unsigned char nested_read[] =
      "return coroutine.wrap(function() return pipe_lines() end)()";
  static const unsigned char peer_work[] =
      "local total=0; for i=1,50000 do total=total+i end; return total";
  luthr_lua_scheduler_config config = {.parallelism = 1, .native_limit = 1};
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *reader, *peer;
  luthr_lua_task_result result;
  struct timespec deadline;
  lua_State *state = luaL_newstate();
  int descriptors[2];
  require(state != NULL && pipe(descriptors) == 0);
  luaL_openlibs(state);
  lua_gc(state, strstr(test->mode, "generational") ? LUA_GCGEN : LUA_GCINC);
  lua_pushfstring(state, "/proc/self/fd/%d", descriptors[0]);
  lua_setglobal(state, "pipe_path");
  execute(state, "pipe_lines=assert(io.open(pipe_path,'rb')):lines()");
  require(close(descriptors[0]) == 0);
  require(luthr_lua_scheduler_new(state, &config, &scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  require(sem_init(&test->reading, 0, 0) == 0);
  __atomic_store_n(&test->wait_for_read, 1, __ATOMIC_RELEASE);
  require(luthr_lua_task_submit_buffer(scheduler, nested_read,
                                       sizeof(nested_read) - 1, "line-reader",
                                       NULL, &reader) == LUTHR_LUA_RUNTIME_OK);
  require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 5;
  require(sem_timedwait(&test->reading, &deadline) == 0);
  require(luthr_lua_task_submit_buffer(scheduler, peer_work,
                                       sizeof(peer_work) - 1, "line-peer", NULL,
                                       &peer) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_wait(peer, 5000, &result) == LUTHR_LUA_RUNTIME_OK);
  require(result.status == LUTHR_LUA_RUNTIME_OK && result.result_count == 1);
  require(luthr_lua_task_collect(peer, state, &result) == LUTHR_LUA_RUNTIME_OK);
  require(lua_tointeger(state, -1) == 1250025000);
  lua_pop(state, 1);
  require(luthr_lua_task_free(peer) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_poll(reader, &result) == LUTHR_LUA_RUNTIME_PENDING);
  require(write(descriptors[1], "pipe line\n", 10) == 10);
  require(close(descriptors[1]) == 0);
  require(luthr_lua_task_wait(reader, 5000, &result) == LUTHR_LUA_RUNTIME_OK);
  require(result.status == LUTHR_LUA_RUNTIME_OK && result.result_count == 1);
  require(luthr_lua_task_collect(reader, state, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  require(strcmp(lua_tostring(state, -1), "pipe line") == 0);
  require(luthr_lua_task_free(reader) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(sem_destroy(&test->reading) == 0);
  lua_close(state);
  require(test->opened == test->closed);
}

static int capture_writer(lua_State *state) {
  active->writer = state;
  int writes = strstr(active->mode, "loop") ? 2 : 1;
  __atomic_store_n(&active->wait_for_write, writes, __ATOMIC_RELEASE);
  return 0;
}

static void blocked_write(struct fixture *test) {
  static const unsigned char write_work[] =
      "local file <close> = assert(io.open(pipe_path,'wb')); "
      "assert(file:setvbuf('no')); assert(file:write('') == file); "
      "capture_writer(); assert(file:write('write',-42) == file); return 42";
  static const unsigned char loop_work[] =
      "local function write_loop(file,n) "
      "for i=1,n do assert(file:write('write-42')) end end; "
      "do local warmup <close> = assert(io.open('/dev/null','wb')); "
      "write_loop(warmup,128) end; "
      "local file <close> = assert(io.open(pipe_path,'wb')); "
      "assert(file:setvbuf('no')); assert(file:write('') == file); "
      "capture_writer(); write_loop(file,3); return 42";
  static const unsigned char peer_work[] = "return 99";
  static const unsigned char rebind_work[] =
      "local methods=getmetatable(io.stdout).__index; local "
      "write=methods.write; "
      "methods.write=function(self) return write(self,'updated!') end; "
      "return 99";
  int loop = strstr(test->mode, "loop") != NULL;
  int borrow = strstr(test->mode, "borrow") != NULL;
  const char *expected = loop ? "write-42write-42updated!" : "write-42";
  size_t length = strlen(expected);
  luthr_lua_scheduler_config config = {.parallelism = 1, .native_limit = 1};
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *writer, *peer;
  luthr_lua_task_result result;
  struct timespec deadline;
  lua_State *state = luaL_newstate();
  char bytes[24];
  int descriptors[2];
  require(state != NULL && pipe(descriptors) == 0);
  luaL_openlibs(state);
  lua_gc(state, strstr(test->mode, "generational") ? LUA_GCGEN : LUA_GCINC);
  lua_pushfstring(state, "/proc/self/fd/%d", descriptors[1]);
  lua_setglobal(state, "pipe_path");
  lua_pushcfunction(state, capture_writer);
  lua_setglobal(state, "capture_writer");
  test->borrow_write = borrow;
  require(sem_init(&test->writing, 0, 0) == 0);
  require(sem_init(&test->resume_write, 0, 0) == 0);
  require(luthr_lua_scheduler_new(state, &config, &scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_submit_buffer(
              scheduler, loop ? loop_work : write_work,
              (loop ? sizeof(loop_work) : sizeof(write_work)) - 1, "writer",
              NULL, &writer) == LUTHR_LUA_RUNTIME_OK);
  require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 5;
  require(sem_timedwait(&test->writing, &deadline) == 0);
  if (borrow) {
    int reservation = luaX_tryreserve(test->writer);
    require(reservation == 1);
    require(sem_timedwait(&test->writing, &deadline) == 0);
    require(luaE_getnativestackcontext()->file_leases == NULL);
    luaX_endreserve(test->writer, reservation);
  }
  require(close(descriptors[1]) == 0);
  require(luthr_lua_task_submit_buffer(
              scheduler, loop ? rebind_work : peer_work,
              (loop ? sizeof(rebind_work) : sizeof(peer_work)) - 1,
              "write-peer", NULL, &peer) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_wait(peer, 5000, &result) == LUTHR_LUA_RUNTIME_OK);
  require(result.status == LUTHR_LUA_RUNTIME_OK && result.result_count == 1);
  require(luthr_lua_task_collect(peer, state, &result) == LUTHR_LUA_RUNTIME_OK);
  require(lua_tointeger(state, -1) == 99);
  lua_pop(state, 1);
  require(luthr_lua_task_free(peer) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_poll(writer, &result) == LUTHR_LUA_RUNTIME_PENDING);
  require(lua_gettop(test->writer) == (loop ? 3 : 4));
  lua_gc(state, LUA_GCCOLLECT);
  require(sem_post(&test->resume_write) == 0);
  require(luthr_lua_task_wait(writer, 5000, &result) == LUTHR_LUA_RUNTIME_OK);
  require(result.status == LUTHR_LUA_RUNTIME_OK && result.result_count == 1);
  require(luthr_lua_task_collect(writer, state, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  require(lua_tointeger(state, -1) == 42);
  require(read(descriptors[0], bytes, sizeof(bytes)) == (ssize_t)length);
  require(memcmp(bytes, expected, length) == 0);
  require(close(descriptors[0]) == 0);
  require(luthr_lua_task_free(writer) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(sem_destroy(&test->resume_write) == 0);
  require(sem_destroy(&test->writing) == 0);
  lua_close(state);
  require(test->opened == test->closed);
}

static void shared_close(struct fixture *test) {
  static const unsigned char write_work[] =
      "assert(shared_file:write('lease') == shared_file)";
  static const unsigned char close_work[] = "assert(shared_file:close())";
  static const unsigned char observe_work[] =
      "while io.type(shared_file) == 'file' do end; "
      "assert(io.type(shared_file) == 'closed file')";
  const unsigned char *sources[] = {write_work, close_work, observe_work};
  size_t lengths[] = {sizeof(write_work) - 1, sizeof(close_work) - 1,
                      sizeof(observe_work) - 1};
  luthr_lua_scheduler_config config = {.parallelism = 2, .native_limit = 3};
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *tasks[3];
  luthr_lua_task_result result;
  struct timespec deadline;
  lua_State *state = luaL_newstate();
  char bytes[8];
  int descriptors[2];
  unsigned i, closed;

  require(state != NULL && pipe(descriptors) == 0);
  luaL_openlibs(state);
  lua_gc(state, strstr(test->mode, "generational") ? LUA_GCGEN : LUA_GCINC);
  lua_pushfstring(state, "/proc/self/fd/%d", descriptors[1]);
  lua_setglobal(state, "pipe_path");
  execute(state, "shared_file=assert(io.open(pipe_path,'wb')); "
                 "assert(shared_file:setvbuf('no'))");
  require(close(descriptors[1]) == 0);
  require(sem_init(&test->writing, 0, 0) == 0);
  require(sem_init(&test->resume_write, 0, 0) == 0);
  require(luthr_lua_scheduler_new(state, &config, &scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  closed = __atomic_load_n(&test->closed, __ATOMIC_RELAXED);
  __atomic_store_n(&test->wait_for_write, 1, __ATOMIC_RELEASE);
  require(luthr_lua_task_submit_buffer(scheduler, sources[0], lengths[0],
                                       "shared-write", NULL,
                                       &tasks[0]) == LUTHR_LUA_RUNTIME_OK);
  require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 5;
  require(sem_timedwait(&test->writing, &deadline) == 0);
  for (i = 1; i < 3; i++)
    require(luthr_lua_task_submit_buffer(scheduler, sources[i], lengths[i],
                                         "shared-close", NULL,
                                         &tasks[i]) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_wait(tasks[2], 5000, &result) == LUTHR_LUA_RUNTIME_OK);
  require(result.status == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_wait(tasks[1], 50, &result) ==
          LUTHR_LUA_RUNTIME_PENDING);
  require(__atomic_load_n(&test->closed, __ATOMIC_RELAXED) == closed);
  require(sem_post(&test->resume_write) == 0);
  for (i = 0; i < 3; i++) {
    require(luthr_lua_task_wait(tasks[i], 5000, &result) ==
            LUTHR_LUA_RUNTIME_OK);
    require(result.status == LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_task_collect(tasks[i], NULL, &result) ==
            LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_task_free(tasks[i]) == LUTHR_LUA_RUNTIME_OK);
  }
  require(read(descriptors[0], bytes, sizeof(bytes)) == 5);
  require(memcmp(bytes, "lease", 5) == 0);
  require(read(descriptors[0], bytes, sizeof(bytes)) == 0);
  require(close(descriptors[0]) == 0);
  require(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(sem_destroy(&test->resume_write) == 0);
  require(sem_destroy(&test->writing) == 0);
  lua_close(state);
  require(test->opened == test->closed && test->closed == closed + 1);
}

static void shared_close_read(struct fixture *test) {
  static const unsigned char read_work[] =
      "local ok,err=pcall(shared_lines); "
      "assert(not ok and err:find('file is already closed',1,true))";
  static const unsigned char buffered_work[] =
      "assert(shared_lines() == 'ready')";
  static const unsigned char close_work[] = "assert(shared_file:close())";
  int buffered = strstr(test->mode, "buffered") != NULL;
  luthr_lua_scheduler_config config = {.parallelism = 2, .native_limit = 1};
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *reader, *closer;
  luthr_lua_task_result result;
  struct timespec deadline, now, tick = {0, 1000000};
  lua_State *state = luaL_newstate();
  luaL_Stream *stream;
  int descriptors[2];

  require(state != NULL && pipe(descriptors) == 0);
  luaL_openlibs(state);
  lua_gc(state, strstr(test->mode, "generational") ? LUA_GCGEN : LUA_GCINC);
  lua_pushfstring(state, "/proc/self/fd/%d", descriptors[0]);
  lua_setglobal(state, "pipe_path");
  execute(state, "shared_file=assert(io.open(pipe_path,'rb')); "
                 "shared_lines=shared_file:lines()");
  lua_getglobal(state, "shared_file");
  stream = luaL_checkudata(state, -1, LUA_FILEHANDLE);
  lua_pop(state, 1);
  require(close(descriptors[0]) == 0);
  require(write(descriptors[1], "xready\n", 7) == 7);
  require(close(descriptors[1]) == 0);
  if (buffered)
    require(fgetc(stream->f) == 'x');
  require(sem_init(&test->reading, 0, 0) == 0);
  require(sem_init(&test->resume_read, 0, 0) == 0);
  require(luthr_lua_scheduler_new(state, &config, &scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  /* The test parks inside a bounded read probe. Keep automatic collection
   * from waiting for that probe while the host submits the closer. */
  lua_gc(state, LUA_GCSTOP);
  __atomic_store_n(&test->wait_for_buffered_read, 1, __ATOMIC_RELEASE);
  require(luthr_lua_task_submit_buffer(
              scheduler, buffered ? buffered_work : read_work,
              buffered ? sizeof(buffered_work) - 1 : sizeof(read_work) - 1,
              "shared-read", NULL, &reader) == LUTHR_LUA_RUNTIME_OK);
  require(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec += 5;
  require(sem_timedwait(&test->reading, &deadline) == 0);
  require(luthr_lua_task_submit_buffer(scheduler, close_work,
                                       sizeof(close_work) - 1, "shared-close",
                                       NULL, &closer) == LUTHR_LUA_RUNTIME_OK);
  require(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0);
  deadline.tv_sec += 5;
  while (__atomic_load_n(&stream->closef, __ATOMIC_ACQUIRE) != NULL) {
    require(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    require(now.tv_sec < deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec < deadline.tv_nsec));
    nanosleep(&tick, NULL);
  }
  require(luthr_lua_task_wait(closer, 50, &result) ==
          LUTHR_LUA_RUNTIME_PENDING);
  require(sem_post(&test->resume_read) == 0);
  lua_gc(state, LUA_GCRESTART);
  require(luthr_lua_task_wait(closer, 5000, &result) == LUTHR_LUA_RUNTIME_OK);
  require(result.status == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_collect(closer, NULL, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_free(closer) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_wait(reader, 5000, &result) == LUTHR_LUA_RUNTIME_OK);
  require(result.status == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_collect(reader, NULL, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_free(reader) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
  require(sem_destroy(&test->resume_read) == 0);
  require(sem_destroy(&test->reading) == 0);
  lua_close(state);
  require(test->opened == test->closed);
}

static void write_file(struct fixture *test, const char *bytes, size_t size) {
  FILE *file = fopen(test->path, "wb");
  require(file != NULL && fwrite(bytes, 1, size, file) == size);
  require(fclose(file) == 0);
}
static void *release_input(void *context, void *bytes, size_t old_size,
                           size_t size) {
  struct fixture *test = context;
  require(old_size > 0 && size == 0);
  test->released++;
  free(bytes);
  return NULL;
}
static void external(lua_State *state, const char *bytes, size_t size) {
  char *copy = malloc(size + 1);
  require(copy != NULL);
  memcpy(copy, bytes, size);
  copy[size] = 0;
  lua_pushexternalstring(state, copy, size, release_input, active);
}
static int finalize(lua_State *state) {
  (void)state;
  active->finalized++;
  return 0;
}
static void snapshot_poll(lua_State *state, void *context) {
  struct fixture *test = context;
  if (test->armed) {
    LuaWorldScope scope = luaW_detach(state);
    lua_Debug frame;
    test->armed = 0;
    require(lua_getstack(state, 0, &frame));
    for (int arg = 1; arg <= 3; ++arg) {
      lua_pushnil(state);
      require(lua_setlocal(state, &frame, arg) != NULL);
    }
    lua_gc(state, LUA_GCCOLLECT);
    lua_gc(state, LUA_GCCOLLECT);
    require(test->released == 0 && test->finalized == 0);
    luaW_attach(state, scope);
  }
}
static void snapshot(struct fixture *test) {
  lua_State *state = test->state;
  char *source = malloc(8194), *mode = malloc(8194);
  require(source != NULL && mode != NULL);
  memset(source, ' ', 8194);
  source[0] = source[1] = '-';
  memcpy(source + 8194 - 14, "\nreturn marker", 14);
  write_file(test, source, 8194);
  free(source);
  lua_getglobal(state, "loadfile");
  external(state, test->path, strlen(test->path));
  memset(mode, ' ', 8194);
  mode[0] = 't';
  external(state, mode, 8194);
  free(mode);
  lua_newtable(state);
  lua_pushinteger(state, 42);
  lua_setfield(state, -2, "marker");
  lua_newtable(state);
  lua_pushcfunction(state, finalize);
  lua_setfield(state, -2, "__gc");
  lua_setmetatable(state, -2);
  state->state_poll = snapshot_poll;
  state->state_poll_context = test;
  test->armed = 1;
  require(lua_pcall(state, 3, 1, 0) == LUA_OK && !test->armed &&
          lua_isfunction(state, 1));
  state->state_poll = NULL;
  require(lua_pcall(state, 0, 1, 0) == LUA_OK && lua_tointeger(state, 1) == 42);
  lua_settop(state, 0);
  lua_gc(state, LUA_GCCOLLECT);
  lua_gc(state, LUA_GCCOLLECT);
  require(test->released == 2 && test->finalized == 1);
}
static int check_body(lua_State *state) {
  LuaExecution *execution = luaQ_current();
  (void)state;
  require(execution != NULL &&
          (execution->native_depth != 0) == active->pinned);
  if (active->pinned)
    require(pthread_equal(active->carrier, pthread_self()));
  return 0;
}
static int native_dofile(lua_State *state) {
  lua_getglobal(state, "dofile");
  lua_getglobal(state, "path");
  lua_call(state, 1, 1);
  return 1;
}
static void native_enter(LuaExecution *execution, lua_State *state) {
  (void)state;
  ((struct fixture *)execution->context)->admissions++;
}
static void admission(struct fixture *test) {
  static const char source[] = "check_body(); return 42";
  LuaExecution execution = {0};
  NativeStackContext *previous = luaE_getnativestackcontext(),
                     context = *previous;
  lua_State *state = test->state;
  unsigned baseline;
  write_file(test, source, sizeof(source) - 1);
  luaQ_pushmanaged(state, check_body, 0);
  lua_setglobal(state, "check_body");
  lua_pushcfunction(state, native_dofile);
  lua_setglobal(state, "native_dofile");
  execute(state, "function loaded() return assert(loadfile(path))() end; "
                 "function direct() return dofile(path) end");
  execution.context = test;
  execution.native_enter = native_enter;
  context.execution = &execution;
  luaE_setnativestackcontext(&context);
  test->carrier = pthread_self();
  baseline = 0;
  for (int i = 0; i < 3; ++i) {
    test->pinned = i == 2;
    test->admissions = 0;
    lua_getglobal(state, i == 0   ? "loaded"
                         : i == 1 ? "direct"
                                  : "native_dofile");
    require(lua_pcall(state, 0, 1, 0) == LUA_OK &&
            lua_tointeger(state, -1) == 42);
    lua_pop(state, 1);
    if (i == 0) {
      baseline = test->admissions;
      require(baseline >= 3);
    } else
      require(test->admissions == baseline + (i == 2 ? 1u : 0u));
    require(execution.native_depth == 0 && execution.managed_depth == 0);
  }
  luaE_setnativestackcontext(previous);
}
static void oom(struct fixture *test) {
  lua_State *state = test->state;
  execute(state,
          "function attempt() return loadfile(path,'t',{marker=42}) end; "
          "function direct() marker=42; return dofile(path) end");
  for (int kind = 0; kind < 2; ++kind) {
    int complete = 0;
    for (unsigned budget = 0; budget < 160 && !complete; ++budget) {
      int status;
      lua_getglobal(state, kind ? "direct" : "attempt");
      test->remaining = budget;
      test->failures = 0;
      test->deny = 1;
      status = lua_pcall(state, 0, 2, 0);
      test->deny = 0;
      if (status == LUA_OK &&
          (kind ? lua_isinteger(state, 1) : lua_isfunction(state, 1))) {
        if (!kind) {
          lua_pop(state, 1);
          require(lua_pcall(state, 0, 1, 0) == LUA_OK);
        }
        require(lua_tointeger(state, 1) == 42);
        complete = 1;
      } else {
        require(status == LUA_ERRMEM ||
                (status == LUA_OK && lua_isnil(state, 1)));
        require(test->failures > 0);
      }
      require(test->opened == test->closed);
      require(state->native_roots == NULL && state->object_scopes == NULL);
      lua_settop(state, 0);
      lua_gc(state, LUA_GCCOLLECT);
    }
    require(complete);
  }
}
static void stdin_case(struct fixture *test) {
  lua_State *state = test->state;
  int saved = dup(STDIN_FILENO);
  FILE *file = fopen(test->path, "rb");
  require(saved >= 0 && file != NULL && dup2(fileno(file), STDIN_FILENO) >= 0);
  require(fclose(file) == 0);
  clearerr(stdin);
  execute(state, "marker=42; local f=assert(loadfile()); assert(f()==42)");
  rewind(stdin);
  execute(state, "assert(dofile(nil)==42)");
  require(dup2(saved, STDIN_FILENO) >= 0 && close(saved) == 0);
  clearerr(stdin);
}
static void *run(void *context) {
  static const char source[] = "return marker,42,nil,7\n";
  struct fixture *test = context;
  lua_State *state;
  size_t size = strlen(test->directory) + 40;
  int descriptor;
  test->path = malloc(size);
  require(test->path != NULL);
  require(snprintf(test->path, size, "%s/file-library-XXXXXX",
                   test->directory) > 0);
  descriptor = mkstemp(test->path);
  require(descriptor >= 0 && close(descriptor) == 0);
  if (strstr(test->mode, "facade")) {
    static const unsigned char load[] = "require('fixture')";
    luthr_lua_runtime_allocator_config config = {0};
    config.user = test;
    config.alloc_fn = host_allocate;
    config.realloc_fn = allocate;
    config.free_fn = host_free;
    require(luthr_lua_runtime_new_with_allocator(&test->runtime, &config) ==
            LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_runtime_openlibs(test->runtime) == LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_runtime_register_c_module(
                test->runtime, "fixture", capture) == LUTHR_LUA_RUNTIME_OK);
    require(luthr_lua_runtime_run_buffer(test->runtime, load, sizeof(load) - 1,
                                         "file-library", 0, NULL,
                                         0) == LUTHR_LUA_RUNTIME_OK);
  } else {
    test->state = lua_newstate(allocate, test, 0);
    require(test->state != NULL);
    luaL_openlibs(test->state);
  }
  state = test->state;
  if (strstr(test->mode, "generational"))
    lua_gc(state, LUA_GCGEN);
  lua_pushstring(state, test->path);
  lua_setglobal(state, "path");
  lua_pushstring(state, test->directory);
  lua_setglobal(state, "directory");
  write_file(test, source, sizeof(source) - 1);
  if (strstr(test->mode, "semantics")) {
    check_process_status(state);
    execute(state,
            "local f=assert(loadfile(path,'t',{marker=9})); local a,b,c,d=f(); "
            "assert(a==9 and b==42 and c==nil and d==7); marker=9; "
            "a,b,c,d=dofile(path); assert(a==9 and b==42 and c==nil and d==7); "
            "assert(select('#',dofile(path))==4); "
            "assert(not pcall(assert(loadfile(path,'t',nil)))); "
            "local old=dofile; assert(require('_G').dofile==old)");
  } else if (strstr(test->mode, "errors")) {
    execute(
        state,
        "for _,f in ipairs({function() loadfile({}) end, "
        "function() loadfile(path,{}) end,function() loadfile(path,'B') end, "
        "function() dofile({}) end}) do assert(not pcall(f)) end; "
        "local f,e=loadfile(path..'.absent'); assert(f==nil and "
        "type(e)=='string'); "
        "assert(not pcall(dofile,path..'.absent')); "
        "f,e=loadfile(directory); assert(f==nil and type(e)=='string'); "
        "assert(not pcall(dofile,directory)); assert(loadfile(path,'b')==nil)");
    test->fail_open = 1;
    execute(state, "local f,e=loadfile(path); assert(f==nil and "
                   "type(e)=='string'); assert(not pcall(dofile,path))");
    test->fail_open = 0;
    write_file(test, "return {", 8);
    execute(state,
            "assert(loadfile(path)==nil); assert(not pcall(dofile,path))");
  } else if (strstr(test->mode, "binary")) {
    size_t len;
    const char *bytes;
    execute(state, "binary=string.dump(function() return marker,42 end)");
    lua_getglobal(state, "binary");
    bytes = lua_tolstring(state, -1, &len);
    write_file(test, bytes, len);
    lua_pop(state, 1);
    execute(state, "local a,b=assert(loadfile(path,'b',{marker=9}))(); "
                   "assert(a==9 and b==42); "
                   "marker=9; a,b=dofile(path); assert(a==9 and b==42); "
                   "assert(loadfile(path,'t')==nil)");
  } else if (strstr(test->mode, "yield"))
    execute(state,
            "local f=assert(io.open(path,'wb')); f:write('local "
            "x=coroutine.yield(7); return x,42'); f:close(); "
            "local co=coroutine.create(function() return dofile(path) end); "
            "local ok,v=coroutine.resume(co); assert(ok and v==7); "
            "local a,b; ok,a,b=coroutine.resume(co,9); assert(ok and a==9 and "
            "b==42); "
            "assert(coroutine.status(co)=='dead'); "
            "co=coroutine.create(function() return dofile(path) end); "
            "assert(coroutine.resume(co)); "
            "assert(coroutine.close(co))");
  else if (strstr(test->mode, "bom")) {
    static const char bom[] = "\357\273\277#!/usr/bin/luthr\nreturn 42\n";
    write_file(test, bom, sizeof(bom) - 1);
    execute(state, "assert(assert(loadfile(path))()==42 and dofile(path)==42)");
    write_file(test, "", 0);
    execute(state, "assert(select('#',assert(loadfile(path))())==0 and "
                   "select('#',dofile(path))==0)");
  } else if (strstr(test->mode, "stack")) {
    static const char recursive[] =
        "file_depth=(file_depth or 0)+1; return dofile(path)\n";
    write_file(test, recursive, sizeof(recursive) - 1);
    execute(
        state,
        "local ok,e=pcall(dofile,path); assert(not ok and type(e)=='string' "
        "and e:find('stack overflow',1,true)); assert(file_depth>1)");
    write_file(test, "return 42", 9);
    execute(state, "assert(dofile(path)==42)");
  } else if (strstr(test->mode, "stdin"))
    stdin_case(test);
  else if (strstr(test->mode, "lines")) {
    read_lines(test, 0);
    read_lines(test, 1);
  } else if (strstr(test->mode, "snapshot"))
    snapshot(test);
  else if (strstr(test->mode, "admission"))
    admission(test);
  else
    oom(test);
  require(state->native_roots == NULL && state->object_scopes == NULL);
  if (test->runtime)
    luthr_lua_runtime_free(test->runtime);
  else
    lua_close(state);
  if (test->live != 0 || test->opened != test->closed)
    fprintf(stderr, "file cleanup: live=%zu opened=%u closed=%u\n", test->live,
            test->opened, test->closed);
  require(test->live == 0 && test->opened == test->closed);
  require(unlink(test->path) == 0);
  free(test->path);
  return NULL;
}
int main(int argc, char **argv) {
  struct fixture *test = calloc(1, sizeof(*test));
  pthread_t worker;
  require(test != NULL && argc == 3);
  active = test;
  test->mode = argv[1];
  test->directory = argv[2];
  if (strstr(test->mode, "blocked") || strstr(test->mode, "shared_close")) {
    if (strstr(test->mode, "shared_close_read"))
      shared_close_read(test);
    else if (strstr(test->mode, "shared_close"))
      shared_close(test);
    else if (strstr(test->mode, "write"))
      blocked_write(test);
    else
      blocked_lines(test);
    free(test);
    return 0;
  }
#if defined(LUTHR_TEST_SMALL_NATIVE_STACK)
  if (strstr(test->mode, "stack")) {
    pthread_attr_t attributes;
    require(pthread_attr_init(&attributes) == 0);
    require(pthread_attr_setstacksize(&attributes, 128u * 1024u) == 0);
    require(pthread_create(&worker, &attributes, run, test) == 0);
    require(pthread_attr_destroy(&attributes) == 0);
  } else
#endif
    require(pthread_create(&worker, NULL, run, test) == 0);
  require(pthread_join(worker, NULL) == 0);
  free(test);
  return 0;
}
