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

### Schedule two tasks

Save this as `example.c`. The host submits two chunks to one scheduler, then
collects each result onto the host Lua state's stack. The example prints `42`
twice.

```c
#include <luthr/tasks.h>
#include <stdio.h>
#include <stdlib.h>

static void check(luthr_lua_runtime_status status) {
  if (status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "Luthr error %d\n", (int)status);
    exit(EXIT_FAILURE);
  }
}

int main(void) {
  static const unsigned char source[] = "return 6 * 7";
  luthr_lua_state *vm = luthr_lua_l_newstate();
  luthr_lua_scheduler *scheduler;
  luthr_lua_task *tasks[2];
  luthr_lua_task_result result;
  int i;

  if (vm == NULL)
    return EXIT_FAILURE;

  check(luthr_lua_scheduler_new(vm, NULL, &scheduler));
  for (i = 0; i < 2; ++i)
    check(luthr_lua_task_submit_buffer(scheduler, source, sizeof(source) - 1,
                                      "=example", NULL, &tasks[i]));
  for (i = 0; i < 2; ++i) {
    check(luthr_lua_task_wait(tasks[i], -1, &result));
    check(luthr_lua_task_collect(tasks[i], vm, &result));
    check(result.status);
    printf("%u\n", luthr_lua_integer_low(luthr_lua_tointeger(vm, -1)));
    luthr_lua_pop(vm, 1);
    check(luthr_lua_task_free(tasks[i]));
  }
  check(luthr_lua_scheduler_free(scheduler));
  luthr_lua_close(vm);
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
  C_STANDARD 90 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_link_libraries(example PRIVATE luthr::shared)
```

Use `luthr_lua_task_submit` to schedule a prepared coroutine with arguments.
For event-driven hosts, poll the scheduler's completion descriptor and collect
ready task results from the host thread. The [task header](include/luthr/tasks.h)
defines the lifecycle and ownership rules.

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
