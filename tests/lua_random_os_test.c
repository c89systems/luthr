#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "luthr/tasks.h"

#define require(condition)                                                     \
  do {                                                                         \
    if (!(condition)) {                                                        \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);          \
      abort();                                                                 \
    }                                                                          \
  } while (0)

struct random_read {
  size_t size;
  ssize_t result;
  int error;
  unsigned char byte;
  unsigned flags;
};

static const struct random_read *next_read;
static size_t reads_left;
static const struct random_read *paused_read;
static pthread_mutex_t gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_changed = PTHREAD_COND_INITIALIZER;
static int read_entered, release_read;

ssize_t __wrap_getrandom(void *buffer, size_t size, unsigned flags) {
  const struct random_read *read;
  if (reads_left == 0 || flags != next_read->flags || size != next_read->size) {
    fprintf(stderr, "unexpected getrandom call for %zu bytes, flags %u\n", size,
            flags);
    abort();
  }
  read = next_read++;
  reads_left--;
  if (read == paused_read) {
    require(pthread_mutex_lock(&gate_mutex) == 0);
    read_entered = 1;
    require(pthread_cond_signal(&gate_changed) == 0);
    while (!release_read)
      require(pthread_cond_wait(&gate_changed, &gate_mutex) == 0);
    require(pthread_mutex_unlock(&gate_mutex) == 0);
  }
  if (read->result > 0) {
    memset(buffer, read->byte, (size_t)read->result);
  } else if (read->result < 0) {
    errno = read->error;
  }
  return read->result;
}

static void run(lua_State *state, const char *code,
                const struct random_read *reads, size_t count) {
  next_read = reads;
  reads_left = count;
  if (luaL_dostring(state, code) != LUA_OK) {
    fprintf(stderr, "%s\n", lua_tostring(state, -1));
    exit(EXIT_FAILURE);
  }
  if (reads_left != 0) {
    fprintf(stderr, "%zu expected getrandom calls were skipped\n", reads_left);
    exit(EXIT_FAILURE);
  }
}

static void check_scheduled_wait(lua_State *state,
                                 const struct random_read *reads, size_t count,
                                 int cancel) {
  static const unsigned char waiter_source[] =
      "assert(select('#', require('luthr').wait_random_ready()) == 0)";
  static const unsigned char peer_source[] = "return 42";
  luthr_lua_scheduler_config config = {0};
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *waiter, *peer;
  luthr_lua_task_result result;
  luthr_lua_runtime_status expected =
      cancel ? LUTHR_LUA_RUNTIME_CANCELLED : LUTHR_LUA_RUNTIME_OK;
  config.parallelism = 1;
  config.native_limit = 1;
  config.carrier_limit = 2;
  require(luthr_lua_scheduler_new(state, &config, &scheduler) ==
          LUTHR_LUA_RUNTIME_OK);
  next_read = reads;
  reads_left = count;
  paused_read = &reads[1];
  read_entered = 0;
  release_read = 0;
  require(luthr_lua_task_submit_buffer(scheduler, waiter_source,
                                       sizeof(waiter_source) - 1, NULL, NULL,
                                       &waiter) == LUTHR_LUA_RUNTIME_OK);
  require(pthread_mutex_lock(&gate_mutex) == 0);
  while (!read_entered)
    require(pthread_cond_wait(&gate_changed, &gate_mutex) == 0);
  require(pthread_mutex_unlock(&gate_mutex) == 0);
  require(luthr_lua_task_submit_buffer(scheduler, peer_source,
                                       sizeof(peer_source) - 1, NULL, NULL,
                                       &peer) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_wait(peer, 5000, &result) == LUTHR_LUA_RUNTIME_OK &&
          result.status == LUTHR_LUA_RUNTIME_OK && result.result_count == 1);
  if (cancel)
    require(luthr_lua_task_cancel(waiter) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_poll(waiter, &result) == LUTHR_LUA_RUNTIME_PENDING);
  require(pthread_mutex_lock(&gate_mutex) == 0);
  release_read = 1;
  require(pthread_cond_signal(&gate_changed) == 0);
  require(pthread_mutex_unlock(&gate_mutex) == 0);
  require(luthr_lua_task_wait(waiter, 5000, &result) == LUTHR_LUA_RUNTIME_OK);
  if (result.status != expected) {
    fprintf(stderr, "random wait task outcome %d, expected %d: %s\n",
            (int)result.status, (int)expected, luthr_lua_task_error(waiter));
    abort();
  }
  if (!cancel)
    require(result.result_count == 0);
  require(reads_left == 0);
  require(luthr_lua_task_collect(peer, state, &result) ==
              LUTHR_LUA_RUNTIME_OK &&
          lua_tointeger(state, -1) == 42);
  lua_pop(state, 1);
  require(luthr_lua_task_collect(waiter, NULL, &result) ==
          LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_free(peer) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_task_free(waiter) == LUTHR_LUA_RUNTIME_OK);
  require(luthr_lua_scheduler_free(scheduler) == LUTHR_LUA_RUNTIME_OK);
}

int main(void) {
  static const struct random_read numbers[] = {
      {8, 8, 0, 0, GRND_NONBLOCK},   {8, 8, 0, 255, GRND_NONBLOCK},
      {8, 8, 0, 255, GRND_NONBLOCK}, {8, 8, 0, 0, GRND_NONBLOCK},
      {8, 8, 0, 255, GRND_NONBLOCK}, {8, 8, 0, 0, GRND_NONBLOCK},
      {8, 8, 0, 1, GRND_NONBLOCK},
  };
  static const struct random_read bytes[] = {
      {256, -1, EINTR, 0, GRND_NONBLOCK},
      {256, 13, 0, 0, GRND_NONBLOCK},
      {243, 243, 0, 'x', GRND_NONBLOCK},
      {1, 1, 0, 255, GRND_NONBLOCK},
  };
  static const struct random_read unavailable[] = {
      {8, -1, EAGAIN, 0, GRND_NONBLOCK}};
  static const struct random_read unknown[] = {
      {8, -1, 123456, 0, GRND_NONBLOCK}};
  static const struct random_read failure[] = {
      {256, 256, 0, 'x', GRND_NONBLOCK}, {256, -1, EIO, 0, GRND_NONBLOCK}};
  static const struct random_read recover[] = {{1, 0, 0, 0, GRND_NONBLOCK},
                                               {1, 1, 0, 255, GRND_NONBLOCK}};
  static const struct random_read ready[] = {{1, 1, 0, 255, GRND_NONBLOCK}};
  static const struct random_read denied[] = {{1, -1, EPERM, 0, GRND_NONBLOCK}};
  static const struct random_read wait_success[] = {
      {1, -1, EAGAIN, 0, GRND_NONBLOCK},
      {1, -1, EINTR, 0, 0},
      {1, 1, 0, 255, 0},
  };
  static const struct random_read wait_error[] = {
      {1, -1, EAGAIN, 0, GRND_NONBLOCK}, {1, -1, EIO, 0, 0}};
  lua_State *state = luaL_newstate();
  if (state == NULL) {
    return EXIT_FAILURE;
  }
  luaL_openselectedlibs(
      state, LUA_GLIBK | LUA_LOADLIBK | LUA_STRLIBK | LUA_MATHLIBK, 0);
  run(state,
      "r = require('luthr'); assert(coroutine == nil); "
      "assert(r.random_bytes(0) == '')",
      NULL, 0);
  run(state,
      "assert(r.random() == 0.0); assert(r.random() == 1 - 2^-53); "
      "assert(r.random(0) == -1); "
      "assert(r.random(math.mininteger, math.maxinteger) == "
      "math.mininteger); "
      "assert(r.random(math.mininteger, math.maxinteger) == "
      "math.maxinteger); "
      "assert(r.random(4, 6) == 6)",
      numbers, sizeof(numbers) / sizeof(*numbers));
  run(state,
      "assert(r.random_bytes(257) == "
      "string.char(0):rep(13) .. ('x'):rep(243) .. string.char(255))",
      bytes, sizeof(bytes) / sizeof(*bytes));
  run(state,
      "local ok, err = pcall(r.random); "
      "assert(not ok and err:find('OS random generator is not ready'))",
      unavailable, sizeof(unavailable) / sizeof(*unavailable));
  run(state,
      "local ok, err = pcall(r.random); "
      "assert(not ok and err:find('errno 123456', 1, true))",
      unknown, sizeof(unknown) / sizeof(*unknown));
  run(state,
      "local ok, err = pcall(r.random_bytes, 4096); "
      "assert(not ok and err:find('getrandom failed'))",
      failure, sizeof(failure) / sizeof(*failure));
  run(state,
      "local ok, err = pcall(r.random_bytes, 1); "
      "assert(not ok and err:find('getrandom failed')); "
      "assert(r.random_bytes(1) == string.char(255))",
      recover, sizeof(recover) / sizeof(*recover));
  run(state, "assert(select('#', r.wait_random_ready()) == 0)", ready,
      sizeof(ready) / sizeof(*ready));
  run(state,
      "local ok, err = pcall(r.wait_random_ready); "
      "assert(not ok and err:find('getrandom failed'))",
      denied, sizeof(denied) / sizeof(*denied));
  run(state,
      "local ok, err = pcall(r.wait_random_ready); "
      "assert(not ok and err:find('getrandom failed'))",
      wait_error, sizeof(wait_error) / sizeof(*wait_error));
  check_scheduled_wait(state, wait_success,
                       sizeof(wait_success) / sizeof(*wait_success), 0);
  check_scheduled_wait(state, wait_success,
                       sizeof(wait_success) / sizeof(*wait_success), 1);
  check_scheduled_wait(state, wait_error,
                       sizeof(wait_error) / sizeof(*wait_error), 1);
  lua_close(state);
  return EXIT_SUCCESS;
}
