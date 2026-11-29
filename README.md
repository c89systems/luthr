# Luthr

Luthr is a free-threaded Lua 5.5.1 runtime that executes coroutines in parallel
on a shared heap. Its work-stealing M:N scheduler multiplexes tasks across OS
threads. Blocking C calls retain thread affinity while releasing managed
execution slots. The garbage collector uses concurrent mark-and-sweep in both
incremental and generational modes, with write barriers to track references
and safepoint handshakes for root publication and phase transitions. The
runtime uses slot-local allocation caches, versioned table storage, and stable
shared upvalue cells. The VM interprets portable Lua bytecode and JIT-compiles
eligible loops to x86-64 machine code with guards on types and shared storage.

Luthr provides the Lua language, standard libraries, native C API and bytecode
format, plus a C89 SDK for embedding.

## Runtime architecture

Each task owns a Lua coroutine and its execution state. A carrier borrows an
execution slot while it runs a task. CPU-bound tasks hand off at runtime
safepoints, which also service cancellation and instruction budgets. The host
integrates task completion with `poll` or `epoll`.

Synchronization follows the object or resource being shared. Shared table
reads validate storage versions, and published Lua closures refer to shared
upvalue cells. Write barriers record references for the collector. Collection
phase transitions coordinate root publication and weak reference processing.

The host sets separate limits for managed parallelism, carriers, native calls
and callbacks. The SDK provides registered foreign-thread callbacks, explicit
carrier pinning for native resources, tracing and bounded chunk pipes with
backpressure.

## Run Lua

Luthr builds on x86_64 Linux with GNU libc or musl. See the [build
guide](docs/building.md) for prerequisites and toolchain setup.

```sh
make prepare
make build CONFIG=Release

bin=build/x86_64-linux-gnu/Release
printf '%s\n' 'print(6 * 7)' > build/hello.lua
"$bin/luthr" build/hello.lua
"$bin/luthrc" -o build/hello.luac build/hello.lua
"$bin/luthr" build/hello.luac
```

Both runs print `42`. Invoke `luthr` without a script for the interactive
interpreter. Use `TARGET=x86_64-linux-musl` to select a musl build.

## Embed Luthr

Run `make install CONFIG=Release` to stage the SDK in
`build/sdk/x86_64-linux-gnu/Release/`. Build the embedding application with a
matching target and libc. CMake exports `luthr::shared` and `luthr::static`.
The pkg-config package is `luthr`.

Use `<luthr/lua.h>` for the C89 Lua API, `<luthr/lua_runtime.h>` for synchronous
file and buffer execution with embedding policy, and `<luthr/tasks.h>` for
scheduling. Native modules and hosts can use `<lua.h>`, `<lauxlib.h>` and
`<lualib.h>`.

### Embedded event handlers

A C application owns the event transport and exposes it to Lua as the `events`
module. Luthr releases the consumer's Lua execution slot when it enters the
blocking receive binding. The dispatcher uses that slot to publish an event in
the same VM. The host configures one execution slot and two native call permits
so both C bindings can be active at once.

Save the consumer as `consume.lua` and the dispatcher as `dispatch.lua`.

```lua
-- consume.lua
local events = require("events")
assert(events.receive() == "A")
print("handled approval event")
```

```lua
-- dispatch.lua
local events = require("events")
print("dispatching approval event")
events.publish("A")
```

Save the host as `example.c`. It uses a socket pair for the event transport and
waits for the consumer's C binding to start before submitting the dispatcher.

```c
#include <lauxlib.h>
#include <lualib.h>
#include <luthr/tasks.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

static void check(luthr_lua_runtime_status status) {
  if (status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "Luthr error %d\n", (int)status);
    exit(EXIT_FAILURE);
  }
}

static int receive(lua_State *L) {
  int fd = (int)lua_tointeger(L, lua_upvalueindex(1));
  char event;
  if (write(fd, "R", 1) != 1 || read(fd, &event, 1) != 1)
    return luaL_error(L, "event receive failed");
  lua_pushlstring(L, &event, 1);
  return 1;
}

static int publish(lua_State *L) {
  int fd = (int)lua_tointeger(L, lua_upvalueindex(1));
  size_t size;
  const char *event = luaL_checklstring(L, 1, &size);
  luaL_argcheck(L, size == 1, 1, "expected a one-byte event code");
  if (write(fd, event, size) != 1)
    return luaL_error(L, "event publish failed");
  return 0;
}

static void bind_event(lua_State *L, const char *name, lua_CFunction fn,
                       int fd) {
  lua_pushinteger(L, fd);
  lua_pushcclosure(L, fn, 1);
  lua_setfield(L, -2, name);
}

static luthr_lua_task *start(lua_State *vm, luthr_lua_scheduler *scheduler,
                            const char *path) {
  lua_State *script = lua_newthread(vm);
  luthr_lua_task *task;
  if (luaL_loadfile(script, path) != LUA_OK) {
    fprintf(stderr, "%s\n", lua_tostring(script, -1));
    exit(EXIT_FAILURE);
  }
  check(luthr_lua_task_submit(scheduler, script, 0, NULL, &task));
  lua_pop(vm, 1);
  return task;
}

static void finish(luthr_lua_task *task) {
  luthr_lua_task_result result;
  check(luthr_lua_task_wait(task, 5000, &result));
  if (result.status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "%s\n", luthr_lua_task_error(task));
    exit(EXIT_FAILURE);
  }
  check(luthr_lua_task_collect(task, NULL, &result));
  check(luthr_lua_task_free(task));
}

int main(void) {
  luthr_lua_scheduler_config config = {0};
  lua_State *vm;
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *consumer, *dispatcher;
  int sockets[2];
  struct pollfd ready;
  char signal;

  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
    perror("socketpair");
    return EXIT_FAILURE;
  }
  vm = luaL_newstate();
  if (vm == NULL)
    return EXIT_FAILURE;
  luaL_openlibs(vm);
  luaL_getsubtable(vm, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
  lua_newtable(vm);
  bind_event(vm, "receive", receive, sockets[1]);
  bind_event(vm, "publish", publish, sockets[0]);
  lua_setfield(vm, -2, "events");
  lua_pop(vm, 1);

  config.parallelism = 1;
  config.carrier_limit = 3;
  config.native_limit = 2;
  check(luthr_lua_scheduler_new(vm, &config, &scheduler));
  consumer = start(vm, scheduler, "consume.lua");
  ready.fd = sockets[0];
  ready.events = POLLIN;
  if (poll(&ready, 1, 5000) != 1 ||
      read(sockets[0], &signal, 1) != 1 || signal != 'R') {
    fputs("consumer did not reach the event wait\n", stderr);
    return EXIT_FAILURE;
  }
  dispatcher = start(vm, scheduler, "dispatch.lua");
  finish(dispatcher);
  finish(consumer);

  check(luthr_lua_scheduler_free(scheduler));
  lua_close(vm);
  close(sockets[0]);
  close(sockets[1]);
  return EXIT_SUCCESS;
}
```

Use this `CMakeLists.txt` in the embedding project, and set
`CMAKE_PREFIX_PATH` to the installed SDK directory when configuring it.

```cmake
cmake_minimum_required(VERSION 3.25)
project(example LANGUAGES C)
find_package(luthr 0.1 REQUIRED CONFIG)

add_executable(example example.c)
set_target_properties(example PROPERTIES
  C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(example PRIVATE luthr::shared)
```

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/staged/luthr-sdk
cmake --build build
./build/example
```

The dispatcher prints `dispatching approval event` while the consumer is in
the native receive call. The consumer then prints `handled approval event`.

Use `luthr_lua_task_submit` to schedule a prepared coroutine with arguments.
For event-driven hosts, poll the scheduler's completion descriptor and collect
ready task results from the host thread. `<luthr/tasks.h>` defines the lifecycle
and ownership rules.

## Tests and benchmarks

```sh
make test CONFIG=Release
make benchmark
make benchmark-scheduler
```

`make benchmark` runs the same Lua workloads on Luthr and upstream Lua 5.5.1
with both collector modes. It prints wall-time ratios and saves samples and
medians under `build/<target>/Release/benchmarks/lua/`. A ratio of `1.25×`
means Luthr took 25% longer. The scheduler benchmark measures task execution,
completion latency and multicore scaling.

The [runtime design](docs/parallel-state-design.md) and [embedding policy
guide](docs/embedding-policy.md) cover internals and host controls. Luthr is
distributed under the [MIT license](LICENSE).
