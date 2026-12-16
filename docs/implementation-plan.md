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
| Performance | At most 1.30× upstream one-worker wall time in each enabled gate, with warnings at 1.25× or above and a required two-worker app speedup |
| Artifacts | Interpreter, bytecode compiler, static/shared libraries, headers, public exports, relocatable CMake and pkg-config metadata, and installed consumers |

The local release matrix runs smoke tests with basic performance gates on
native x86_64 and Linux ARM smoke tests under QEMU. It verifies the extracted
SDK artifacts for all targets, including the Darwin archive built with osxcross.
Use `make prerelease` for a warm rehearsal with native GNU Debug smoke tests
and `make prerelease-hardening` for full Linux suites and performance gates,
including ARM under QEMU, plus native memory and race checks. The demo
benchmarks run separately.

Report which CPU and runner produced each timing. The optional GitHub Actions
workflow supplies native Apple Silicon correctness, consumer, and performance
diagnostics. Local builds and checks qualify the release artifacts.

Run the final `make release` gate on the signed default-branch commit with the
exact lightweight release tag. The gate cleans local generated state, reruns
the required suites, verifies the extracted SDKs, and assembles the checksum
inventory in `dist/` before publication.
