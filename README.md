# Luthr

<img align="right" src="logos/luthr-logo-white-on-black.svg" width="200" height="187" alt="Luthr logomark">

Luthr runs Lua 5.5.1 on multiple cores in one virtual machine. Coroutines
share tables, closures and a garbage-collected heap. Programs can pass a
table through a channel without serializing it or copying it into another VM.

The distribution includes the `luthr` interpreter, `luthrc` bytecode compiler
and a C SDK for standalone hosts and native modules. It supports Linux on
x86_64, AArch64 and ARMhf with glibc or musl, and macOS 15 or newer on
Apple Silicon.

## Run Lua

With an installed SDK, run `luthr app.lua` or start `luthr` for the REPL.
From a checkout on x86_64 Linux, follow the
[build prerequisites](docs/building.md#targets-and-prerequisites), then run

```sh
make prepare
make build CONFIG=release
build/release/luthr -v
build/release/luthr -e 'print(6 * 7)'
```

Ordinary Lua calls and `coroutine.resume` keep their synchronous semantics.
Use `coroutine.spawn` to schedule independent work. This program collects
two results in either arrival order.

```lua
local results = coroutine.channel(2)
for i = 1, 2 do
  coroutine.spawn(function()
    results:send(i * i)
  end)
end
local a = results:recv()
local b = results:recv()
print(a + b)  -- 5
```

The scheduler selects Lua execution slots when created, using visible logical
CPUs, CPU quotas and worker limits. A scheduled task that blocks in an
ordinary C binding keeps its OS thread and frees its Lua slot for other
work. The worker pool grows on demand. Individual shared accesses preserve
Lua values. Coordinate multi-step updates such as `count = count + 1` with
a single owner or another synchronization mechanism.

The runtime automatically compiles eligible hot loops and callback bodies
on all supported targets. If the host denies executable memory or a guard
fails, execution continues through a portable executor or the interpreter.
See [VM and code generation](docs/parallel-state-design.md#vm-and-code-generation)
for platform details, including Apple Silicon entitlements.
The [runtime cache policy](docs/runtime-contract.md#runtime-cache-policy)
requires fresh evaluation of each call and sets limits for new caches.

The [command-line guide](docs/cli.md) covers modules, bytecode, channels,
task groups, stable parallel sorting and OS-backed randomness.

## Embed Luthr

Choose the entry point that matches the host.

| Host requirement | Interface |
| --- | --- |
| Lua 5.5.1 API or native modules | `<lua.h>`, `<lauxlib.h>`, `<lualib.h>` or `<lua.hpp>` for C++ |
| Strict C89 Lua calls | `<luthr/lua.h>` with `luthr_lua_*` names |
| Owned VM, synchronous runs, memory limits and tracing | `<luthr/lua_runtime.h>` |
| Scheduled coroutines, foreign callbacks and event-loop integration | `<luthr/tasks.h>` |

Build against the SDK for the host's target and libc. Use `make install`
for a host installation or `make stage-install CONFIG=release` for a local
SDK. CMake exports `luthr::shared` and `luthr::static`. The pkg-config
package is `luthr`.

The installed headers include function descriptions for clangd. The C89
interface uses two 32-bit words for each Lua integer. Its calls operate on
the same VM and stacks as the Lua 5.5 API.

The [equipment monitor](docs/embedding-example.md) is a complete C and Lua
example with a CMake project. It keeps two blocking sensor feeds and a
console responsive on one Lua slot. The [embedding guide](docs/embedding-policy.md)
explains stack ownership, callback admission, completion notifications,
cancellation and shutdown.

## Tests and benchmarks

| Command | Scope |
| --- | --- |
| `make test` | Fast Release checks, relocated SDK consumers and basic performance checks on native x86_64 Linux |
| `make unit` | Debug unit tests by default |
| `make prerelease` | Warm release rehearsal across all seven targets, formatting and native GNU Debug checks |
| `make prerelease-hardening` | Optional full Linux suites, extended performance gates, memory and race checks |
| `make benchmark` | Sequential Lua workloads compared with the pinned upstream runtime |
| `make benchmark-scheduler` | Task throughput, completion latency and blocking native work |
| `make benchmark-embed` | [C host entry, policy lookup and concurrent refresh](docs/embedding-benchmark.md) |
| `make benchmark-suite` | Eleven concurrency demos on native Linux, including policy replacement, scheduler fairness, wakeup bursts and allocation churn |

The source checkout includes `demo/README.md` for the Luthr, Go, .NET,
Rust and Python comparisons and `demo/stack_six/README.md` for the interactive
TCP demo. Demo benchmarks run separately from release checks.

See the [documentation index](docs/README.md) for runtime internals,
build instructions and release verification. Luthr is distributed under
the [MIT license](LICENSE). [Notices](NOTICES) credit upstream work.
