# Release verification

Run the [build commands](building.md) from the checkout root. The local
release matrix requires an x86_64 Linux host, prepared target toolchains,
QEMU for ARM Linux and osxcross for Apple Silicon.

| Command | What it verifies |
| --- | --- |
| `make test` | Fast correctness checks, public exports, relocated SDK consumers and basic performance checks on native x86_64 Release builds |
| `make release-matrix` | Linux Release smoke tests, basic native x86_64 performance gates, seven extracted SDKs and the binary checksum inventory |
| `make prerelease` | Formatting, the release matrix and native GNU Debug smoke tests |
| `make prerelease-hardening` | Optional extended Linux correctness and performance checks, native GNU Debug tests, Valgrind and race detection |
| `make release` | Clean local release matrix, formatting, native GNU Debug smoke tests and final distribution assembly on the signed, tagged default branch |

`make prerelease` is the release rehearsal. Hardening is independent and
does not replace it. The demo benchmarks are separate from both.
Use a candidate version for an untagged rehearsal as described in
[binary packages](building.md#binary-packages). The final release requires
an exact lightweight tag and a clean checkout. It removes local generated
state before building and puts the archives and checksum inventory in `dist/`.

## Coverage and limits

- Linux runs natively on x86_64 and under QEMU on AArch64 and ARMhf, each
  with glibc and musl. The local Darwin package gets Mach-O inspection and
  consumer compile and link checks. Running those consumers requires macOS.
- The extracted SDK checks exercise the C89 facade and Lua API from C and
  C++, shared and static libraries, native modules, bytecode, public exports,
  documentation, and relocatable CMake and pkg-config metadata.
- Full Linux suites add the official Lua reference tests and broader
  scheduling, collection, native callback, cancellation and streaming checks.
  The [source provenance](lua-source.md) describes the platform adjustments.
- [Performance gates](building.md#benchmarks) compare paired wall times
  with upstream Lua. Basic gates check two-worker scaling when capacity
  permits. Full gates require two-worker capacity and a serial Skynet win.
  Report the target, compiler, configuration and runner alongside timings.
  Emulated results cannot establish native speedups.

The [ARM diagnostics workflow](building.md#binary-packages) also checks
native JIT execution on hosted Linux and Apple Silicon. Linux ARMhf
timings require a runner that can execute AArch32 directly. The Apple job
runs native consumers and performance gates. These jobs provide diagnostics.
The release artifacts come from the local matrix.
