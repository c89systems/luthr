# Building and testing

## Targets and prerequisites

| Platform | `TARGET` values |
| --- | --- |
| x86_64 Linux | `x86_64-linux-gnu`, `x86_64-linux-musl` |
| AArch64 Linux | `aarch64-linux-gnu`, `aarch64-linux-musl` |
| ARMhf Linux | `armhf-linux-gnu`, `armhf-linux-musl` |
| Apple Silicon, macOS 15.0 or newer | `arm64-apple-darwin` |

Linux builds use pinned toolchains for the chosen CPU and libc. Darwin builds
use the selected osxcross SDK on Linux or the active Xcode SDK on macOS.
The pinned toolchain resolver is `cpkt-toolchains.sh`. Set
`LIFECYCLE_SCRIPTS_DIR` to the directory containing it if the lifecycle
scripts are outside `~/.codex/skills/pkt-systems-cmake-lifecycle/scripts`.

Required host tools are Bash 4.4+, Make, CMake 3.25+, Ninja, Python 3, pkg-config,
ripgrep and clang-format. The SDK consumer checks compile C and C++.
x86_64 Linux also uses Valgrind client headers.
Python runs the C89 interface generator and selected benchmark drivers.
Configure copies the Valgrind headers into the x86_64 build tree.
On the x86_64 Linux workstation, run `make prepare` and `make build` before
opening the checkout in clangd. The normal Debug build generates the C89 Lua
header and publishes `build/debug/compile_commands.json`. Clangd locates that
database through `.clangd` when checking implementation files and public headers.

The generator takes each Lua function description from the comment immediately
above its declaration in `src/runtime/lua.h`, `lauxlib.h` or `lualib.h`.
It translates API names and types for `<luthr/lua.h>`. To refresh this header
after a documentation edit, run
`cmake --build build/debug --target luthr_facade_header`. The owning runtime
and task headers live in `include/luthr/` and install directly.

`make prepare` acquires the selected pinned toolchain and checksum-pinned
upstream Lua source and test archives. On native macOS it uses the active
SDK. Configure and build discover prepared inputs. Reference sources are
extracted into the build tree. Product sources live under `src/`.

Lua archives use the shared cpkt dependency cache at `$XDG_CACHE_HOME/cpkt/deps`
or `$HOME/.cache/cpkt/deps`. Set `CPKT_DEPENDENCY_CACHE` to select an owned
cache under `build/` or `.cache/`. Use the same selection for preparation and
configuration. Direct CMake builds can set `CPKT_DEPENDENCY_CACHE` as a cache
path, which takes precedence over the environment.

## Build and test

`TARGET`, `CONFIG` (`debug` or `release`) and `JOBS` select the build. The
default target is `x86_64-linux-gnu` and the default job count is one.
Build, unit and stage-install default to Debug. Test, install, package
and benchmark targets default to Release. The default target builds in
`build/debug` or `build/release`. Other targets use `build/<target>/<config>`.
Run operations serially, keeping sources
and prepared tools stable until each operation finishes.

```sh
make help
make prepare
make build
make test
make unit
make test CONFIG=debug
make format-check
```

Prepare each additional target before building it. For example, on the
Linux build host run

```sh
make prepare TARGET=x86_64-linux-musl
make test TARGET=x86_64-linux-musl
make test TARGET=x86_64-linux-musl CONFIG=debug
make prepare TARGET=arm64-apple-darwin
make stage-install TARGET=arm64-apple-darwin CONFIG=release
```

For local Linux ARM tests, set `TEST_RUNNER` to a semicolon-separated QEMU
command and use the sysroot for the selected target. For example, after
`make prepare TARGET=aarch64-linux-gnu`:

```sh
make test TARGET=aarch64-linux-gnu CONFIG=release \
  TEST_RUNNER='qemu-aarch64;-cpu;max;-L;/path/to/target/sysroot'
```

Use `qemu-arm` for ARMhf. The lifecycle toolchain resolver reports the
sysroot on its `sysroot=` line. Apple Silicon correctness and performance
checks can run on a Mac or through the GitHub Actions diagnostics workflow.

`make test` defaults to Release and builds the programs for a fast set of
runtime, ABI, compatibility and installed SDK checks. Native x86_64 Linux
Release builds also run the basic performance gates. Explicit Debug builds
retain the correctness and resource checks. Native GNU Debug checks version
resolution. `make unit` runs a separate unit selection and defaults to Debug.

Use `make build` to build all test programs for a configuration. To check
the public scheduler API or a single notification protocol directly, use

```sh
ctest --test-dir build/debug -R '^public_tasks_' \
  --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
ctest --test-dir build/debug -R '^public_tasks_(shared_)?notifications$' \
  --parallel 1 --output-on-failure --no-tests=error
```

The format targets check SDK and test code; `src/runtime/` retains Lua's source
formatting. All generated files, binaries, local SDKs and logs belong under
`build/`. `make clean` removes `build/`, `dist/` and local `.cache/`, including
hidden entries, while preserving installed workstation tools and global
toolchain and dependency caches.

## Verification coverage

The full suite covers the raw and C89 APIs, shared tables and captures,
allocation/GC, weak references, finalizers, error/unwind behavior, coroutine
ownership, scheduler fairness, blocking native calls, nested/foreign callbacks,
affinity, budgets, tracing, cancellation, shutdown and bounded chunk pipes.

On Linux and Apple Silicon, `make unit` runs the host coroutine tests under
both collectors. Native `make test` runs them too. With a cross-compiling
emulator configured, they stay in the unit suite. The tests cover stack
handoff, yields, errors and changes to method bindings during a native
`__index` call. To rerun both cases after a default unit build, use

```sh
ctest --test-dir build/debug -R '^host_coroutine_' \
  --parallel 1 --output-on-failure --no-tests=error
```

Portable E2E programs run unchanged on pristine Lua 5.5.1 and Luthr, with output
comparison in both collector modes. Bytecode is compiled by each compiler and
executed by the other runtime. Generic native modules built against upstream
headers are loaded unchanged by both interpreters.

The official Lua suite runs on both runtimes in fresh working directories.
GNU uses the supplied scripts. Musl and Darwin use the same platform-specific
fixture adjustments for both runtimes. The suite exercises CLI, native modules,
and I/O, and the portable locale test compares actual libc behavior.
[Source provenance and fixture adjustments](lua-source.md#official-compatibility-inputs)

To run the optional Stack Six TCP demo check, install LuaSocket for both test
interpreters, build the native Debug configuration, and select its CTest label.

```sh
ctest --test-dir build/debug -L '^demo_network$' \
  --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
```

Linux musl tests use libc's unchanged 128 KiB worker stack default. Linux
glibc Debug tests set the same default in test executables and installed SDK
test consumers, disable the glibc stack cache and preserve main-thread limits.
Debug also enables internal invariants and C API assertions.

On these configurations, the smoke and unit suites check the default and
nested workers, a 256 KiB explicit request and a scheduler worker. With both
static and shared linkage, workers parse a Lua source file, exercise hot
branches and recover from stack overflow. The recovery tests also run with
32 KiB of stack already in use by the caller. When a coroutine closes
itself from its overflow handler, the parent must still catch another
overflow on the same worker. Installed C and C++ hosts run
the C89 facade and Lua API checks on both the main thread and a default
worker. Each host opens and closes its own VM under a 4 MiB heap limit,
recovers from allocation and instruction limits, and resumes yielding
coroutines across collection. The hosts exercise both eager fields and
fields that a C `__index` callback creates on first access. After collection
they check that the cached field still exists before calling its method again.

The stack tests and installed hosts check that the default stack size
attribute is exactly 128 KiB. On musl the live stack can include less than one
extra page because libc rounds the mapping containing the stack and thread-local
storage. Native tests also check that accessing the guard faults and that an
executed child has the same default. For pthread stacks, QEMU user mode checks
guard sizes because it can acknowledge lightweight guard requests without
enforcing them.

The scheduler maps task stacks separately from pthread stacks. The smoke
and unit suites check that each task stack has exactly 128 KiB of usable
space and that writes just beyond either end fault. They repeat these
checks after stack reuse and after adjacent mappings are released.

`make memcheck` runs registered memory checks under Valgrind on native x86_64
GNU Linux. Valgrind's synthetic main stack on musl does not provide the stack
bounds Luthr requires at startup. `make racecheck` runs ThreadSanitizer on
native x86_64 GNU Linux with a detector self-test. The foreign-error
panic/longjmp test runs under Helgrind to cover the libc jump-buffer path.

## Benchmarks

```sh
make benchmark
make benchmark-parallel
make benchmark-scheduler
make benchmark-embed
make benchmark-gc
make benchmark-cms
make benchmark-scale
make benchmark-skynet SKYNET_LEAVES=10000
```

### Concurrent mark and sweep

On native Linux, `make benchmark-cms` builds an uninstrumented control and
a phase probe against the same static Luthr library. The separate build
directory uses `BUILD_TESTING=OFF` and needs only the Luthr sources and build
toolchain. The runner alternates fresh processes after a warmup. It checks
the results of coroutine churn, mutations of a retained table graph, and
weak-key tables with values that refer back to their keys. The `growth`
workload expands each row's array and hash before publishing it into the
graph and checks the retained data after collection. The `ephemeron`
workload repeatedly replaces the roots of weak-key chains. It verifies
that the collector keeps each chain reachable from its current root and
clears the entries from older chains. Runs cover both collector modes
and use one and up to three scheduler slots.

The default release results are in `build/cms-release/benchmarks/cms`.
`samples.jsonl` contains each process's timing, CPU time, memory, and work
counters. `summary.csv` reports medians across processes. Phase p50, p99 and
maximum are measured within each process on completed intervals. A cycle
spans arm or stopped mark initialization through sweep publication.
Rendezvous measures each observed stop request through root publication.
Pause measures the interval from root publication through the stopped
owner's first root check after resume.
Marker and sweeper work timers sum elapsed time across invocations and can
exceed execution wall time. Compare the control with the probe to estimate
instrumentation overhead.

The probe reports elapsed time in ephemeron scan batches, how many table
scans they attempt, and how many they defer when a table is busy. Repeated
visits count as separate attempts.

For short paired experiments, keep the same CPU mask and work settings.
Save the previous probe before rebuilding and pass it with `--reference`.

```sh
taskset -c 0-2 python3 -IB tests/e2e/cms.py \
  --control build/cms-release/scheduled_gc_control \
  --profile build/cms-release/scheduled_gc_profile \
  --reference build/cms/reference-profile \
  --output build/cms/paired --workload weak --collector incremental \
  --slots 3 --samples 2
```

### Runtime and application comparisons

Native x86_64 GNU and musl Release tests compare tables, coroutines, allocation
and native callbacks with upstream Lua in both collector modes. The basic
gates take three paired samples after warmup. They also run the ledger and
event-report applications with shorter iteration counts and check two-worker
speedup when capacity permits. Results go to `benchmarks/performance-basic/`
inside the build directory.

`make benchmark` runs 19 sequential workloads under both incremental
and generational collection. For each workload and collector, each runtime
runs two warmups and five measured samples in one process. A sample starts
after a full collection and includes another full collection at the end.
The driver checks the result across samples and against upstream Lua 5.5.1.

The `skynet_serial` case follows the [upstream Lua traversal](https://github.com/atemerev/skynet/blob/master/luajit/skynet.lua).
Each parent creates and resumes one child at a time and takes its first yield.
The ten-way tree has a million leaves and must return 499999500000.
Use `make benchmark-skynet` to measure concurrent task scheduling.

The table reports Luthr's median wall time divided by upstream's median
wall time. A ratio above 1 means Luthr took longer. Look at each collector
separately. The performance gates alternate launch order and use the median
of paired wall-time ratios. In either mode, `summary.csv` also records CPU
medians. The standalone run writes that file, `comparison.txt`, `samples.csv`
and `metadata.json` under `benchmarks/lua/` inside the build directory.
`CONFIG` can override the Release default for diagnostic runs.

The parallel benchmark measures shared-VM execution with host workers.
The scheduler benchmark exercises the public task API, including mixed native
work, completion latency, carrier limits and allocator/RSS observations.
Drivers validate results and retain raw samples and summaries under
`benchmarks/` inside the build directory. Interpret results with the recorded
affinity, CPU quota, and configuration.

`make benchmark-embed` compares [synchronous policy lookups](embedding-benchmark.md)
on native Linux. It measures transaction construction, coroutine reuse
and concurrent registered callbacks separately. The optional
`make benchmark-native` target requires LoneJSON on `LUA_PATH` and `LUA_CPATH`.

Only `make benchmark-pslog` acquires the [libpslog 0.15.0 release](https://github.com/c89systems/libpslog/releases/tag/v0.15.0).
It uses the cpkt dependency cache and verifies the SHA-256 pins for the
target's prebuilt SDK and the Lua binding archive. CMake compiles only the
binding against the Lua 5.5.1 headers. All three benchmark drivers use that
module and the released shared library. No system Lua module is required.
Normal preparation, builds, tests and packaging skip this dependency.

`make benchmark-skynet` runs the headless Skynet benchmark in `demo/skynet/`
on native Linux. The full workload schedules 1,111,111 tasks. Start with
10,000 leaves to check resource usage. Go, .NET, Rust and Python 3 are
opt-in comparisons. `make benchmark-suite` runs all eleven headless demos
in sequence. Each demo checks its result and records timing and peak RSS.
Policy Engine, Fairness, Wakeup Storm and Allocation Churn also report
round or probe latency. See `demo/README.md` in the checkout for the runtime
prerequisites, CPU budgets and measurement boundaries.

`make benchmark-scale` sweeps Lua slots up to the process's detected CPU capacity
with fixed work per trial. It reports the smallest width within 5% of the fastest
tested result for CPU, allocation, and shared-table workloads in both collectors.
The allocation sweep includes an automatic-GC-stopped control and, where linker
probes are available, collector and coordination timings from a separate build.
The task and coroutine sweeps measure batch throughput, latency, and memory as
the population grows. The native sweep holds opaque C calls simultaneously,
checks that Lua can run while the calls are held, and verifies that the worker
threads exit on shutdown.

Override the sweep endpoints with `LUTHR_SCALE_SLOTS` (up to 998),
`LUTHR_SCALE_TASKS` (default 8192), `LUTHR_SCALE_COROUTINES` (default 16384), and
`LUTHR_SCALE_THREADS` (default 256, maximum 10,000 total OS threads in the process).
Slot widths beyond detected capacity test oversubscription. Results under
`benchmarks/scale/` include `knees.csv`, `scaling.csv`, `threads.jsonl`, and raw
samples. Workload throughput includes host submission, completion, and final
collection. Execution and cleanup times are reported separately.

Both basic and full gates warn at 1.25× upstream one-worker wall time
and fail above 1.30×. The optional `make prerelease-hardening` runs the
full standalone and application gates with five paired samples per
collector. These require capacity for two workers. The full gate also
requires the median paired ratio for `skynet_serial` to be below 1.00×
in each collector mode. The ledger and event-report apps must run faster
with two workers than with one. Full reports go under
`benchmarks/performance-gate/` in the build directory.

On a shared host, the detected CPU count and quota describe capacity.
Neither guarantees CPU time, and setting affinity does not reserve CPUs.
For each two-worker app sample, the log reports process CPU time divided by
wall time. A value near 2 means the process used two CPUs on average. A value
near 1 can reflect host contention, time spent waiting, or serialized work.
Compare `apps/samples.csv` with scheduling data from the same interval.
On Linux, increases in the cgroup's `cpu.pressure` counter for `some` mean
at least one runnable task in the group had to wait for CPU time. That task
could belong to another process. Only wall times determine the timing verdict.

The GC diagnostic compares pristine upstream, the shared library, an unwrapped
static control and a linker-wrapped static probe. It uses the same production
objects and does not change the collector. Raw samples, medians and input hashes
are saved under `benchmarks/gc/` in the build directory. The workloads separate
integer work, live tables and short-lived allocations at 1/2/4/8 managed slots.
Both collectors run with automatic collection enabled and stopped. The stopped
control measures remaining barriers and metadata coordination; it is not a
zero-coordination configuration. Explicit GC requests still run. Peak memory is
recorded because collection is stopped only during the bounded timed workload.

The GC summary lists the probe fields in the order reported by
`scheduled_gc_profile --gc-fields`. Each field is the median across samples.
For example, `gc_root_snapshot_max_ns` reports the median of each sample's
longest root snapshot. Runs without instrumentation show `n/a` in these columns.

Probe counters are invocation-local, including across carrier movement.
Collector-body time excludes coordination and page reclamation. Coordination
includes nested publication, drain and wait measurements, so those columns must
not be added together. Wait times sum across logical tasks and can exceed wall
time. Compare the probe with its unwrapped control to assess instrumentation
overhead; neither timing breakdown nor collector choice alone proves causality.

## SDK installation

```sh
make install
make install PREFIX=/opt/luthr
make install DESTDIR="$PWD/build/install-check" PREFIX=/usr/local
make stage-install TARGET=x86_64-linux-musl CONFIG=release
```

`make install` builds the host Release SDK and installs under `~/.local` for
regular users and `/usr/local` for root. `CONFIG`, `PREFIX`, and `DESTDIR`
select the build configuration, install prefix, and optional staging root.
Use `BINDIR`, `LIBDIR`, `INCLUDEDIR`, and `DATADIR` for directories inside
the prefix. Their defaults are `bin`, `lib`, `include`, and `share`.
Local installs build under `build/local-install/` and preserve the test configuration.

Linux installs use the pinned Bootlin collection for the host ABI.
Provision it with `make prepare TARGET=<host-target>`. `make install TARGET=native`
also prefers the pin and uses `${CC:-cc}` on Linux hosts that cannot run the
pinned tools or their SDK. Linux installs check the interpreter and compiler
against the host libc before writing the destination. Apple Silicon uses the
active macOS SDK. The host needs a Luthr runtime backend.

`make stage-install` builds a selected target SDK and stages it under
`build/install/<target>/<config>/`. Each SDK contains static/shared
libraries, native and C89 headers, the interpreter/compiler, CMake/pkg-config
metadata, documentation and license notices. Installed consumers use a matching
target toolchain and libc. The [equipment monitor](embedding-example.md)
shows the C and Lua sources and CMake linkage for a complete application.

`make test` installs and relocates the SDK, then builds and runs strict C89
consumers through CMake and pkg-config with static and shared linkage. C and
C++ hosts exercise the C89 facade and the Lua 5.5 API with a capped allocator
and an instruction hook. They check recovery from errors, coroutine identity
across yields and collection, and memory release on close. A synchronous
host checks overlapping callbacks, shared state and per-stream CPU limits.
Cross builds for macOS compile and link the C and C++ hosts.
The suite also loads a native module and checks
public exports and installed documentation links.

The installed `luthr` interpreter resolves `libluthr` relative to its own
location. `luthrc` links the static library. SDK test binaries use the
selected toolchain's loader or an emulator where needed.
[Command-line examples](cli.md) and [release verification](release-verification.md)
cover the installed tools and the checks for shipped artifacts.

## Binary packages

```sh
make package TARGET=x86_64-linux-gnu CANDIDATE_VERSION=0.0.2
```

`make package` produces `luthr-<version>-<target>.tar.gz` and its SHA-256
checksum in `build/packages/`. Each archive contains the full Release SDK
for one architecture and libc. The build uses the exact lightweight Git
release tag on `HEAD` or an explicit candidate version. Untagged builds
without an override use `0.0.0`.

Packaging requires GNU tar and gzip. It checks metadata and builds consumers
from an extracted copy of the archive. For cross-target Linux execution it
uses `TEST_RUNNER` when set, or selects QEMU for ARM. Apple Silicon packages
built on Linux receive Mach-O inspection, including the macOS 15.0 deployment
floor, and consumer link checks. Consumer execution requires a macOS host.

Run `make release-matrix CANDIDATE_VERSION=0.0.2` to exercise the seven-target
matrix locally. It runs the x86_64 Release smoke tests and basic gates, ARM
unit and end-to-end smoke tests under QEMU, and extracted SDK verification.
The binary manifest lands in `build/packages/`.
`make package-verify CANDIDATE_VERSION=0.0.2` rechecks that inventory.
`make prerelease` adds formatting and native Debug smoke tests.
`make prerelease-hardening` runs full Release performance gates and
correctness suites on GNU and musl for native x86_64 and emulated Linux
ARM, then the native GNU Debug suite, memory checks and race checks.
Run `make benchmark-suite` separately for the workloads under `demo/`.
Their correctness checks are available with
`ctest --test-dir build/release -L '^demo_benchmark$' --parallel 1`
in a fully built test directory.
The **ARM diagnostics** workflow checks generated callbacks, argument
publication, conditional traces and numeric, table, read and call loops.
It compares results and timings with portable execution or ordinary VM
dispatch on each host. The Linux runner uses its distribution
compilers for this diagnostic. It times ARMhf only when it can run AArch32
directly. Otherwise it checks ARMhf correctness under QEMU. The Apple job
also checks native correctness, the extracted SDK and upstream Lua performance.
The release matrix uses the pinned Linux toolchains and osxcross for Darwin.

`make release` runs the clean local release gate on the x86_64 Linux
workstation with the prepared toolchains and QEMU. It requires a clean default
branch with a verified signed commit and its exact lightweight release tag.
On success, `dist/` contains the verified tarballs and `luthr-<version>-CHECKSUMS`.
`make lifecycle-version-contract` checks the release identity without a build.
