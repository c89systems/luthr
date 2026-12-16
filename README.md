# Luthr

Luthr is a multicore Lua runtime for building concurrent software and
extending native applications. It combines Lua's simplicity and flexibility
with parallel execution that keeps independent work moving during blocking I/O.
A familiar interpreter and bytecode compiler serve standalone programs, and
the C SDK lets larger systems reuse Lua code and native libraries.

The free-threaded Lua 5.5.1 VM executes coroutines in parallel on a shared
heap. A work-stealing M:N scheduler multiplexes tasks across OS threads.
Blocking C calls retain thread affinity while releasing managed
execution slots. The garbage collector uses concurrent mark-and-sweep in both
incremental and generational modes, with write barriers to track references
and safepoint handshakes for root publication and phase transitions. The
runtime uses slot-local allocation caches, versioned table storage, and stable
shared upvalue cells. The VM executes Lua 5.5.1 bytecode. On x86_64 it emits
guarded machine code for selected loops and callbacks. Linux AArch64 emits
native code for selected call bodies and call loops. ARMhf and Apple Silicon
use portable loop and call specializations.

The C89 SDK exposes the Lua API, task scheduling, and host execution policy.
Native modules use the standard Lua C API.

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
and callbacks. By default, the scheduler fixes Lua parallelism at startup
using the available CPU capacity and adds OS workers as native calls need them.
The SDK provides registered foreign-thread callbacks, explicit carrier pinning
for native resources, tracing and bounded chunk pipes with backpressure.

## Command line

Luthr targets x86_64, AArch64 and ARMhf Linux with GNU libc or musl, and
Apple Silicon with macOS 15.0 or newer. Use `luthr` in place of Lua 5.5.1's `lua`
and `luthrc` in place of `luac` in command invocations. Existing Lua 5.5.1
scripts use the same options, arguments, and module paths. See the
[build guide](docs/building.md) for prerequisites and toolchain setup.

```sh
make prepare
make build CONFIG=release

bin=build/release
"$bin/luthr" -v
"$bin/luthr" -e 'print(6 * 7)'
printf '%s\n' 'print("Hello, " .. (arg[1] or "Lua"))' > build/hello.lua
"$bin/luthr" build/hello.lua Luthr
"$bin/luthrc" -p build/hello.lua
"$bin/luthrc" -o build/hello.luac build/hello.lua
"$bin/luthr" build/hello.luac Luthr
```

Run `"$bin/luthr"` in a terminal to start the interactive interpreter. Use
`printf '%s\n' 'print(_VERSION)' | "$bin/luthr" -` to run a chunk from standard
input. The [command-line guide](docs/cli.md) covers module loading, startup
variables, script arguments, and bytecode inspection.

Use [`require("luthr")`](docs/cli.md#secure-randomness) for cryptographically
secure numbers and byte strings. The same module provides
[stable parallel sorting](docs/cli.md#parallel-sorting) with `luthr.sort`
and `luthr.sort_by`.

Use [`coroutine.spawn` and `coroutine.channel`](docs/cli.md#spawn-and-channels)
to run independent Lua functions in one VM and pass values between them.
The source checkout includes seven headless benchmarks for
Luthr, Go, C#/.NET, Rust and Python 3. Run them with `make benchmark-suite`
on native Linux. See `demo/README.md` for the cross-language settings.
The Stack Six panel shows how players waiting on TCP replies share a VM with players that
are still running. See `demo/stack_six/README.md` for setup.

## Embed Luthr

Run `make install` to install the host SDK in `~/.local` as a user or
`/usr/local` as root. `make stage-install CONFIG=release` stages an SDK in
the checkout. The SDK includes `luthr`, `luthrc`, both library variants, headers,
and build metadata. Build the embedding application with a matching target
and libc. CMake exports `luthr::shared` and `luthr::static`. The pkg-config
package is `luthr`.

Use `<luthr/lua.h>` for the C89 Lua API, `<luthr/lua_runtime.h>` for synchronous
file and buffer execution with embedding policy, and `<luthr/tasks.h>` for
scheduling. Native modules and hosts can use `<lua.h>`, `<lauxlib.h>` and
`<lualib.h>`.

### Equipment monitor

This application monitors two temperature feeds and provides an operator
console. The C host opens the feeds and exposes their blocking reads and an
alarm sink as a Lua module. Lua implements the sampling loops, running
averages, alarm thresholds, and console commands.

The example runs with one Lua execution slot. While the coolant sampler is
blocked in the module's `fscanf` call, the motor sampler can process readings
and the console can accept commands. Luthr releases the slot during the C
call. With upstream Lua coroutines on a single OS thread, the same blocking
call occupies the thread until it returns.

Save the application as `monitor.lua`. Each sample is a temperature in Celsius
on its own line.

```lua
local device = require "monitor_io"
local latest = {}
local limits = { motor = 80, coolant = 95 }

io.stdout:setvbuf("line")

local function sampler(name, read)
  return function()
    local count, sum = 0, 0
    for temperature in read do
      count, sum = count + 1, sum + temperature
      latest[name] = { count = count, average = sum / count }
      if temperature >= limits[name] then
        device.alarm(("%s alarm: %.1f C"):format(name, temperature))
      end
    end
  end
end

local function console()
  for line in io.lines() do
    local name, value = line:match("^limit%s+(%a+)%s+(%S+)%s*$")
    local limit = tonumber(value)
    if line:match("^status%s*$") then
      for _, sensor in ipairs { "motor", "coolant" } do
        local snapshot = latest[sensor]
        if snapshot then
          print(("%s: %d sample%s, average %.1f C"):format(
            sensor, snapshot.count, snapshot.count == 1 and "" or "s",
            snapshot.average))
        else
          print(sensor .. ": waiting for samples")
        end
      end
    elseif limit and limits[name] then
      limits[name] = limit
      print(("%s threshold: %.1f C"):format(name, limit))
    else
      print("Commands: status, limit SENSOR CELSIUS")
    end
  end
end

return sampler("motor", device.motor), sampler("coolant", device.coolant), console
```

Save the host as `monitor.c`. It registers the native module, loads the
application, and submits the two samplers and the console as tasks. One
managed execution slot runs Lua. Three native call permits let each task
enter C while the other two are blocked there.

```c
#include <lauxlib.h>
#include <lualib.h>
#include <luthr/tasks.h>
#include <stdio.h>
#include <stdlib.h>

static void check(luthr_lua_runtime_status status) {
  if (status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "Luthr error %d\n", (int)status);
    exit(EXIT_FAILURE);
  }
}

static int read_sample(lua_State *L) {
  FILE *stream = lua_touserdata(L, lua_upvalueindex(1));
  double temperature;
  int scanned = fscanf(stream, "%lf", &temperature);
  if (ferror(stream))
    return luaL_error(L, "temperature read failed");
  if (scanned == EOF)
    return 0;
  if (scanned != 1)
    return luaL_error(L, "expected a temperature reading");
  lua_pushnumber(L, (lua_Number)temperature);
  return 1;
}

static int emit_alarm(lua_State *L) {
  const char *message = luaL_checkstring(L, 1);
  if (fprintf(stderr, "%s\n", message) < 0)
    return luaL_error(L, "alarm write failed");
  return 0;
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

static void finish(luthr_lua_task *task) {
  luthr_lua_task_result result;
  check(luthr_lua_task_wait(task, -1, &result));
  if (result.status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "%s\n", luthr_lua_task_error(task));
    exit(EXIT_FAILURE);
  }
  check(luthr_lua_task_collect(task, NULL, &result));
  check(luthr_lua_task_free(task));
}

int main(int argc, char **argv) {
  enum { sensor_count = 2, task_count = sensor_count + 1 };
  static const char *const sensors[sensor_count] = {"motor", "coolant"};
  luthr_lua_scheduler_config config = {0};
  lua_State *vm;
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *tasks[task_count];
  FILE *streams[sensor_count];
  int i;

  if (argc != sensor_count + 1) {
    fprintf(stderr, "usage: %s MOTOR_STREAM COOLANT_STREAM\n", argv[0]);
    return EXIT_FAILURE;
  }
  for (i = 0; i < sensor_count; ++i) {
    streams[i] = fopen(argv[i + 1], "r");
    if (streams[i] == NULL) {
      perror(argv[i + 1]);
      return EXIT_FAILURE;
    }
  }
  vm = luaL_newstate();
  if (vm == NULL)
    return EXIT_FAILURE;
  luaL_openlibs(vm);
  luaL_getsubtable(vm, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
  lua_newtable(vm);
  for (i = 0; i < sensor_count; ++i) {
    lua_pushlightuserdata(vm, streams[i]);
    lua_pushcclosure(vm, read_sample, 1);
    lua_setfield(vm, -2, sensors[i]);
  }
  lua_pushcfunction(vm, emit_alarm);
  lua_setfield(vm, -2, "alarm");
  lua_setfield(vm, -2, "monitor_io");
  lua_pop(vm, 1);

  if (luaL_loadfile(vm, "monitor.lua") != LUA_OK ||
      lua_pcall(vm, 0, task_count, 0) != LUA_OK) {
    fprintf(stderr, "%s\n", lua_tostring(vm, -1));
    return EXIT_FAILURE;
  }

  config.parallelism = 1;
  config.native_limit = task_count;
  config.carrier_limit = config.parallelism + config.native_limit;
  check(luthr_lua_scheduler_new(vm, &config, &scheduler));
  for (i = 0; i < task_count; ++i)
    tasks[i] = start(vm, scheduler, i + 1);
  for (i = 0; i < task_count; ++i)
    finish(tasks[i]);

  check(luthr_lua_scheduler_free(scheduler));
  lua_close(vm);
  for (i = 0; i < sensor_count; ++i)
    fclose(streams[i]);
  return EXIT_SUCCESS;
}
```

Use this `CMakeLists.txt` in the embedding project, and set
`CMAKE_PREFIX_PATH` to the installed SDK directory when configuring it.

```cmake
cmake_minimum_required(VERSION 3.25)
project(monitor LANGUAGES C)
find_package(luthr REQUIRED CONFIG)

add_executable(monitor monitor.c)
set_target_properties(monitor PROPERTIES
  C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(monitor PRIVATE luthr::shared)
```

For a versioned SDK, specify the minimum supported version in the consumer.
For example, use `find_package(luthr 0.0.1 REQUIRED CONFIG)` or
`pkg-config --cflags --libs 'luthr >= 0.0.1'`.

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/staged/luthr-sdk
cmake --build build
mkfifo motor.fifo coolant.fifo
./build/monitor motor.fifo coolant.fifo
```

From two more terminals in the same directory, run `cat > motor.fifo` and
`cat > coolant.fifo`. Keep both writers open. Leave the coolant writer idle
through the first three steps.

1. In the monitor console, enter `limit motor 75`. It prints
   `motor threshold: 75.0 C` while both samplers wait for input.
2. In the motor producer terminal, enter `68` and `77` on separate lines.
   The monitor prints `motor alarm: 77.0 C` while the coolant read is pending.
3. In the console, enter `status`. It reports
   `motor: 2 samples, average 72.5 C` and `coolant: waiting for samples`.
4. In the coolant producer terminal, enter `98`. The monitor prints
   `coolant alarm: 98.0 C`. Run `status` again to see the coolant average.

Close both producers and the monitor console with Ctrl-D to exit.

Use `luthr_lua_task_submit` to schedule a prepared coroutine with arguments.
For event-driven hosts, poll the scheduler's completion descriptor and collect
ready task results from the host thread. `<luthr/tasks.h>` defines the lifecycle
and ownership rules.

## Tests and benchmarks

```sh
make test
make prerelease-hardening
make benchmark
make benchmark-scheduler
```

`make test` defaults to Release. It runs fast correctness checks and, on
native x86_64 Linux, paired performance checks against upstream Lua.
`make prerelease-hardening` runs the full Linux suites, extended performance
gates, memory checks and race detection. Run the demos separately with
`make benchmark-suite`.

`make benchmark` runs the same Lua workloads on Luthr and upstream Lua 5.5.1
with both collector modes. It prints wall-time ratios and saves samples and
medians under `build/release/benchmarks/lua/` for the default target. A ratio
of `1.25×` means Luthr took 25% longer. The scheduler benchmark measures task
execution, completion latency and multicore scaling. The performance gates limit
one-worker wall time to 1.30× upstream and warn at 1.25× or above. The
application workloads also require a two-worker speedup.

The [runtime design](docs/parallel-state-design.md) and [embedding policy
guide](docs/embedding-policy.md) cover internals and host controls. Luthr is
distributed under the [MIT license](LICENSE). The [upstream notices](NOTICES)
credit the code, documentation, and artwork included in Luthr.
