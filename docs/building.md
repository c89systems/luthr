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
Set `LIFECYCLE_SCRIPTS_DIR` to the `pkt-systems-cmake-lifecycle` skill's
`scripts/` directory when needed. The default is
`~/.codex/skills/pkt-systems-cmake-lifecycle/scripts`.

Required host tools are Bash 4.4+, Make, CMake 3.25+, Ninja, Python 3, pkg-config,
ripgrep and clang-format. x86_64 Linux also uses Valgrind client headers.
Python runs the C89 interface generator. Configure copies the Valgrind
headers into the build tree for x86_64 target compilation.
On the x86_64 Linux workstation, run `make prepare` and `make build` before
opening the checkout in clangd. The normal Debug build generates the C89 Lua
header and publishes `build/debug/compile_commands.json`. Clangd locates that
database through `.clangd` when checking implementation files and public headers.

`make prepare` acquires the selected toolchain and checksum-pinned upstream Lua
source/test archives. Configure and build only discover prepared inputs.
Reference sources are extracted into the build tree; product sources are the
checked-in files under `src/`.

Lua archives use the shared cpkt dependency cache at `$XDG_CACHE_HOME/cpkt/deps`
or `$HOME/.cache/cpkt/deps`. Set `CPKT_DEPENDENCY_CACHE` to select an owned
cache under `build/` or `.cache/`. Use the same selection for preparation and
configuration. Direct CMake builds can set `CPKT_DEPENDENCY_CACHE` as a cache
path, which takes precedence over the environment.

## Build and test

`TARGET`, `CONFIG` (`debug` or `release`) and `JOBS` select the build. The
defaults are `x86_64-linux-gnu`, `debug`, and one build job. Benchmark targets
and `make package` default to `release`. The default target builds in
`build/debug` or `build/release`. Other targets use `build/<target>/<config>`.
Run operations serially, keeping sources
and prepared tools stable until each operation finishes.

```sh
make
make prepare
make build
make unit
make test
make test CONFIG=debug

make prepare TARGET=x86_64-linux-musl
make test TARGET=x86_64-linux-musl
make test TARGET=x86_64-linux-musl CONFIG=debug
make stage-install TARGET=arm64-apple-darwin CONFIG=release

make format-check
make memcheck
make racecheck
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

Use `make build` to build all test programs for a configuration. Select an
existing test directly for a focused check.

```sh
ctest --test-dir build/debug -R '^public_tasks_' \
  --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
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

GNU Debug test processes use 128 KiB default worker stacks with guards and the
glibc stack cache disabled. Explicit stack requests and main-thread limits are
preserved. Native tests verify guard faults. QEMU user mode verifies worker
sizes and guard attributes, since it can acknowledge lightweight guard requests
without enforcing them. Musl workers use their libc defaults. Debug enables
internal invariants and C API assertions.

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
make benchmark-gc
make benchmark-scale
make benchmark-skynet SKYNET_LEAVES=10000
make test CONFIG=release
```

Native x86_64 GNU and musl Release tests compare tables, coroutines, allocation
and native callbacks with upstream Lua in both collector modes. The basic
gates take three paired samples after warmup. They also run the ledger and
event-report applications with shorter iteration counts and check two-worker
speedup when capacity permits. Results go to `benchmarks/performance-basic/`
inside the build directory.

The serial benchmark compares identical Lua workloads on pristine Lua and
Luthr. Its `skynet_serial` case follows the [upstream Lua traversal](https://github.com/atemerev/skynet/blob/master/luajit/skynet.lua).
Each parent creates and resumes one child at a time and takes its first yield.
The ten-way tree has a million leaves and must return 499999500000.
The benchmark prints a table of median wall-time ratios for both collectors and
saves `comparison.txt`, `samples.csv`, `summary.csv` and `metadata.json` under
`benchmarks/lua/` inside the build directory. A ratio above 1 means Luthr takes
longer; CPU-time medians are retained in the CSV summary. `CONFIG` can override
the Release default for diagnostic runs.
The parallel benchmark measures shared-VM execution with host workers.
The scheduler benchmark exercises the public task API, including mixed native
work, completion latency, carrier limits and allocator/RSS observations.
Drivers validate results and retain raw samples and summaries under
`benchmarks/` inside the build directory. Interpret results with the recorded
affinity, CPU quota, and configuration.

`make benchmark-skynet` runs the headless Skynet benchmark in `demo/skynet/`
on native Linux. The full workload schedules 1,111,111 tasks. Start with
10,000 leaves to check resource usage. Go, .NET and Rust are opt-in comparisons.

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

`make prerelease-hardening` runs the full standalone and application gates
with five paired samples in each collector mode. These require capacity
for two workers. The
median paired wall-time ratio for `skynet_serial` must be below 1.00× upstream
in each collector mode. Other one-worker cases retain the 1.30× limit and
warn at 1.25× or above. The ledger and event-report apps must also run faster with two workers
than with one. The build directory contains reports under `benchmarks/performance-gate/`.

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
are saved under `build/<target>/<config>/benchmarks/gc/`. The workloads separate
integer work, live tables and short-lived allocations at 1/2/4/8 managed slots.
Both collectors run with automatic collection enabled and stopped. The stopped
control measures remaining barriers and metadata coordination; it is not a
zero-coordination configuration. Explicit GC requests still run. Peak memory is
recorded because collection is stopped only during the bounded timed workload.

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
target toolchain and libc. See the root [README](../README.md#embed-luthr) for
a complete embedding example and CMake linkage.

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
[Command-line examples](cli.md) and [release verification](implementation-plan.md)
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
Their correctness checks are available with `ctest -L '^demo_benchmark$'`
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
