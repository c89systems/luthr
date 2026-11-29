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

### Embedded temperature monitor

A C host opens a temperature stream and exposes it through a blocking
`sensor.read()` binding. Lua implements the application. One task reads samples,
updates the running average, and raises alerts. When an operator types `status`
in the host console, another task reads the latest snapshot from the same VM.
Luthr lets that task run even while the sampler is blocked inside `sensor.read()`.

Save the application as `monitor.lua`. Each sample is a temperature in Celsius
on its own line.

```lua
local latest = { count = 0, sum = 0 }

local function sample()
  for line in sensor.read do
    local temperature = assert(tonumber(line), "expected a temperature")
    latest = { count = latest.count + 1, sum = latest.sum + temperature }
    if temperature >= 80 then
      print(("temperature alert: %.1f C"):format(temperature))
    end
  end
end

local function status()
  local snapshot = latest
  if snapshot.count == 0 then
    print("waiting for samples")
  else
    print(("%d samples, average %.1f C"):format(
      snapshot.count, snapshot.sum / snapshot.count))
  end
end

return sample, status
```

Save the host as `monitor.c`. It installs the C binding and runs the two Lua
functions as tasks. The host provides one Lua execution slot and two native
call permits so `status` can print while `sensor.read()` is blocked.

```c
#include <lauxlib.h>
#include <lualib.h>
#include <luthr/tasks.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(luthr_lua_runtime_status status) {
  if (status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "Luthr error %d\n", (int)status);
    exit(EXIT_FAILURE);
  }
}

static int read_sample(lua_State *L) {
  FILE *stream = lua_touserdata(L, lua_upvalueindex(1));
  char line[128];
  if (fgets(line, sizeof line, stream) == NULL) {
    if (ferror(stream))
      return luaL_error(L, "temperature read failed");
    return 0;
  }
  if (strchr(line, '\n') == NULL && !feof(stream))
    return luaL_error(L, "temperature line too long");
  lua_pushstring(L, line);
  return 1;
}

static luthr_lua_task *start(lua_State *vm, luthr_lua_scheduler *scheduler,
                            int function_index) {
  lua_State *script = lua_newthread(vm);
  luthr_lua_task *task;
  lua_pushvalue(vm, function_index);
  lua_xmove(vm, script, 1);
  check(luthr_lua_task_submit(scheduler, script, 0, NULL, &task));
  lua_pop(vm, 1);
  return task;
}

static void finish(luthr_lua_task *task, long timeout_ms) {
  luthr_lua_task_result result;
  check(luthr_lua_task_wait(task, timeout_ms, &result));
  if (result.status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "%s\n", luthr_lua_task_error(task));
    exit(EXIT_FAILURE);
  }
  check(luthr_lua_task_collect(task, NULL, &result));
  check(luthr_lua_task_free(task));
}

int main(int argc, char **argv) {
  luthr_lua_scheduler_config config = {0};
  lua_State *vm;
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *sampler;
  FILE *stream;
  char command[128];

  if (argc != 2) {
    fprintf(stderr, "usage: %s TEMPERATURE_STREAM\n", argv[0]);
    return EXIT_FAILURE;
  }
  stream = fopen(argv[1], "r");
  if (stream == NULL) {
    perror(argv[1]);
    return EXIT_FAILURE;
  }
  vm = luaL_newstate();
  if (vm == NULL)
    return EXIT_FAILURE;
  luaL_openlibs(vm);
  lua_newtable(vm);
  lua_pushlightuserdata(vm, stream);
  lua_pushcclosure(vm, read_sample, 1);
  lua_setfield(vm, -2, "read");
  lua_setglobal(vm, "sensor");

  if (luaL_loadfile(vm, "monitor.lua") != LUA_OK ||
      lua_pcall(vm, 0, 2, 0) != LUA_OK) {
    fprintf(stderr, "%s\n", lua_tostring(vm, -1));
    return EXIT_FAILURE;
  }

  config.parallelism = 1;
  config.carrier_limit = 3;
  config.native_limit = 2;
  check(luthr_lua_scheduler_new(vm, &config, &scheduler));
  sampler = start(vm, scheduler, 1);
  while (fgets(command, sizeof command, stdin) != NULL) {
    if (strcmp(command, "status\n") == 0)
      finish(start(vm, scheduler, 2), 5000);
    else
      fputs("Enter status, or close the console with Ctrl-D.\n", stderr);
  }
  finish(sampler, -1);

  check(luthr_lua_scheduler_free(scheduler));
  lua_close(vm);
  fclose(stream);
  return EXIT_SUCCESS;
}
```

Use this `CMakeLists.txt` in the embedding project, and set
`CMAKE_PREFIX_PATH` to the installed SDK directory when configuring it.

```cmake
cmake_minimum_required(VERSION 3.25)
project(monitor LANGUAGES C)
find_package(luthr 0.1 REQUIRED CONFIG)

add_executable(monitor monitor.c)
set_target_properties(monitor PROPERTIES
  C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(monitor PRIVATE luthr::shared)
```

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/staged/luthr-sdk
cmake --build build
mkfifo temperatures
./build/monitor temperatures
```

In a second terminal in the same directory, run `cat > temperatures` and leave
it open. In the monitor terminal, enter `status` to see `waiting for samples`
while the sampler waits inside the C binding. Enter `24` and `82` on separate
lines in the producer terminal. After the temperature alert, enter `status`
again to see `2 samples, average 53.0 C` while the stream remains open. Close
the producer with Ctrl-D, then close the monitor console with Ctrl-D.

With standard Lua coroutines on a single thread, a blocking C read prevents
the status coroutine in that VM from running until the read returns.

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
