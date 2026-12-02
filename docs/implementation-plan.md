# Release verification

Qualify an exact revision and target configuration. Record the commit, target,
toolchain, build type, test runner, and benchmark settings with the results.
The [build guide](building.md) gives the commands for the checks below.

| Area | Evidence |
| --- | --- |
| Lua compatibility | Official suite on Luthr and the pinned reference, differential Lua applications in both collector modes, bytecode cross-execution, and standard native modules |
| Shared runtime | Parallel tables and captures, weak references and finalization, root publication, allocation failure, and storage reclamation |
| Scheduling and native boundaries | Fairness and wakeups, progress during blocked C calls, callback saturation and revocation, carrier affinity, cancellation, error unwind, and shutdown |
| Streaming | Bounded incremental transfer, backpressure in both directions, and cleanup across cancellation and native saturation |
| Tooling | Debug and Release checks, formatting, and the memory and race checks available on the target |
| Performance | At most 1.30× upstream one-worker wall time in both collector modes, with warnings at 1.25× or above and a required two-worker app speedup |
| Artifacts | Interpreter, bytecode compiler, static/shared libraries, headers, public exports, relocatable CMake and pkg-config metadata, and installed consumers |

Build the CLI and SDK with the pinned toolchains. Linux ARM targets can run
compatibility, installed-consumer, and performance checks locally through
QEMU. Identify the emulator and CPU model in the report. Measure any claims
about hardware performance on the corresponding native platform. The Apple
Silicon workflow runs native correctness, installed-consumer, and performance
checks for `arm64-apple-darwin`.

Use `make package` for each target to verify the archive's layout and link
consumers against its extracted headers and libraries. Read the benchmark
samples alongside their summaries when a gate is near its threshold. Record
incomplete checks and the evidence for each supported target before tagging a
release.
