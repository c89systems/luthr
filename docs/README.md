# Luthr documentation

## Run or embed Lua

- [Command line and Lua extensions](cli.md) covers the interpreter, bytecode compiler, channels, task groups, sorting and randomness.
- [Equipment monitor](embedding-example.md) builds a C host that runs blocking native calls and Lua tasks in one VM.
- [Embedding and execution policy](embedding-policy.md) covers both C interfaces, ownership, scheduling, callbacks, budgets and shutdown.
- [Lua 5.5 manual](lua/manual.html) describes the upstream language, standard libraries and Lua C API.

## Understand the runtime

- [Runtime contract](runtime-contract.md) explains what stays synchronous, what can run concurrently and what the application must coordinate.
- [Runtime architecture](parallel-state-design.md) describes the shared heap, stack ownership, scheduler, collector and native code generation.
- [Native workers](native-worker-expansion.md) explains blocking calls, worker growth, affinity and retirement.
- [Compatibility exceptions](review-exceptions.md) covers compiler listings, managed processes and VM shutdown.

## Build, measure and distribute

- [Building and testing](building.md) lists targets, prerequisites, commands, benchmarks and SDK installation steps.
- [Embedding benchmark](embedding-benchmark.md) describes the standalone C hosts and how to interpret their measurements.
- [Release verification](release-verification.md) distinguishes routine checks, release rehearsal, optional hardening and artifact verification.
- [Lua source provenance](lua-source.md) records archive checksums, test inputs and licensing.
