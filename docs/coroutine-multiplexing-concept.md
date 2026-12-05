# Luthr runtime specification

## Compatibility

Luthr preserves the observable behavior of Lua 5.5.1 for sequential programs.
The compatibility contract covers the language, standard libraries,
interpreter and compiler options, portable bytecode, and the public Lua C API.
Native modules use the Lua ABI for the selected target and numeric
configuration. The C89 facade exposes the same Lua API under
`luthr_lua_*` names, with two-word representations for exact 64-bit integers.

Values and identity, lexical scope and mutable captures, metatables, protected
calls, coroutines, debug hooks, weak tables, finalizers, and close handlers follow
Lua semantics. The incremental and generational GC controls are available through
the standard interfaces. The runtime compares portable scripts, binary chunks
and native modules with the checksum-pinned Lua reference. [Lua source provenance](lua-source.md)

## Parallel execution

A scheduler admits multiple coroutines in one VM. Tasks share the heap and
ordinary Lua object identity. Independent tasks can execute Lua simultaneously
on separate cores, including table access, capture mutation, allocation, and
collector activity. Multi-step operations on shared state require application
coordination.

A task owns its coroutine's frames, roots, errors, hooks, and execution policy.
An execution slot grants managed execution capacity and holds local runtime
resources. A carrier is a reusable OS thread that runs a task while it holds a
slot. CPU-bound tasks can hand off at VM safepoints. Parking frees managed
capacity, and task migration preserves stack, roots, and error context.

Managed parallelism, total carriers, native occupancy, and foreign callback
admission have distinct limits. The host can wait for completion or integrate
a nonblocking completion descriptor into its event loop. [Embedding and execution policy](embedding-policy.md)

## Memory and collection

Synchronization follows the object, shared cell, or runtime resource being
accessed. Shared reads observe complete values and retain the underlying
storage for their admission. Captures retain one binding identity across
access, closing, stack movement, debug mutation, and upvalue joining.

Barriers publish pending references to concurrent mark-and-sweep work.
Safepoints provide coherent roots and coordinate phase transitions, weak
reference processing, and reclamation. Native roots, parked tasks, callback
frames, finalizers, and allocator failures participate in the same lifetime
protocol. [Runtime architecture](parallel-state-design.md)

## Native calls and task lifecycle

An eligible blocking C binding keeps its activation and arguments on its
carrier while managed capacity becomes available to unrelated tasks. Lua API
reentry reacquires the appropriate execution or stack rights. Nested and
registered foreign-thread callbacks enter protected scopes with bounded
capacity. A live C activation keeps its carrier until it unwinds. Resource
affinity and synchronization are part of the native binding's contract.

Instruction budgets and tracing belong to the invocation. Cancellation takes
effect at runtime boundaries. Native code must return before its retained
activation and roots can retire. Shutdown closes admission and requests task
cancellation. Completed outcomes stay rooted until the host collects or
discards them.

The chunk pipe transfers bounded strings incrementally and parks producers or
consumers when capacity or data is unavailable. Chunk ownership survives
parking, cancellation, and shutdown. [Embedding and execution policy](embedding-policy.md)

## Products and targets

The SDK ships `luthr`, `luthrc`, static and shared `libluthr`, native Lua
headers, and strict C89 headers under `include/luthr/`. CMake provides
`luthr::shared` and `luthr::static`, and pkg-config provides `luthr`.

Supported targets are x86_64, AArch64, and ARMhf Linux with GNU libc or musl,
and Apple Silicon with macOS 15.0 or newer. [Build and test](building.md)
