# Luthr runtime specification

## Compatibility

Luthr preserves the observable behavior of Lua 5.5.1 for sequential programs.
The compatibility contract covers the language, standard libraries,
interpreter and compiler options, compatible binary chunks, and the public Lua C API.
Binary chunks require matching byte order, instruction size and numeric
representation. Generated machine code stays in the VM and never enters a dump.
Native modules use the Lua ABI for the selected target and numeric
configuration. The C89 facade exposes the same Lua API under
`luthr_lua_*` names, with two-word representations for exact 64-bit integers.

Values and identity, lexical scope and mutable captures, metatables, protected
calls, coroutines, debug hooks, weak tables, finalizers, and close handlers follow
Lua semantics. The incremental and generational GC controls are available through
the standard interfaces. The compatibility suite compares portable scripts,
binary chunks and native modules with the [pinned Lua reference](lua-source.md).

## Runtime cache policy

Luthr must execute each call against its live inputs. Never memoize the
outputs of Lua functions, native callbacks or standard library operations
across invocations, even for pure code, constant arguments or a single
entry. This applies to every executor and architecture. Lua-defined state
such as `package.loaded` keeps its specified semantics.

A lookup may reuse a validated field position or binding. A pattern
matcher may reuse a parsed plan. Each call still performs the operation,
including any required metamethods, hooks and errors. A C API view of
results already on the stack expires on stack mutation and cannot
satisfy a later invocation.

Apply **all** of these rules when introducing a cache, increasing its
capacity or extending its lifetime. Include inline hints, thread-local
storage and reuse pools.

1. **Use an established runtime technique.** Cite a production implementation
   or published study and explain why its assumptions hold here. Reject
   special cases for particular applications, modules or benchmark inputs.
2. **Keep storage small and bounded.** Document the owner, lifetime, entry
   limit and maximum bytes, including referenced storage and metadata.
   Account for multiplication across VMs, threads, coroutines and code
   sites. Use the smallest capacity supported by measurements. Reject
   storage that grows with input history or keeps an unbounded object
   graph alive.
3. **Make the bound configurable.** Provide a documented build or embedding
   setting with a small default, a checked upper limit and a zero setting
   that disables retention. At capacity, evict an entry or bypass the
   cache. Execution must work with caching disabled and no Lua changes.
4. **Prove correctness.** Define ownership, synchronization, invalidation
   and reclamation. Test disabled, minimum and maximum capacities, overflow,
   collisions, mutation, collection and concurrent use wherever applicable.
   Stale entries must be safe to reject before dereferencing retired storage.
5. **Prove the benefit.** Compare against disabled caching with repeated,
   changing and cold inputs. Measure throughput, tail latency, CPU, peak
   and retained memory under both collectors at one and multiple workers.
   Reject gains confined to repeated benchmark inputs or accompanied by a
   material regression elsewhere.

Set these limits through C preprocessor definitions when building Luthr.

Empty allocator pages can return to a per-VM backing reserve once their
slots are free and all allocation and sweep cursors have detached. A refill
rebuilds the slot layout before publishing the page to its new size class.
This follows the separation between page ownership and span size classes
used by the [Go runtime page heap](https://go.dev/src/runtime/mheap.go#L1215).
The reserve lock protects the queue and per-execution allocation leases
continue to serve ordinary slot allocations.

The allocator reserve counts backing bytes, including headers and alignment
padding. The build define `LUA_ALLOC_SPARE_LIMIT` sets the combined maximum
per VM for shared pages, private callback pages and private blocks, from
zero to 64 MiB. The default is 64 MiB and shared pages get an OS discard hint
past 16 MiB. Each managed slot can retain up to four initial callback
pages of 8 KiB plus backing overhead. Empty pages borrowed by a callback
stay charged until used or freed. Custom allocators use at most two
target-size shared pages within the same bound. Zero disables retention
and heap closure and emergency collection release idle backing.

`LUA_SPAWN_SPARE_LIMIT` sets the retirement budget per scheduler, from
zero to 64 MiB, with a default of 64 MiB. The scheduler divides the budget
among slot-local records, shared records, idle stacks and unissued
mappings. Each record is budgeted for a guarded native stack and the
maximum reusable coroutine storage. Zero disables all of these reserves.
The coroutine charge includes the original embedded value stack, any
replacement value stack, retained call frames and the stack's string cache.
An idle carrier releases the spare mappings and scheduler records after
15 minutes of scheduler inactivity. It also drops the roots of
reusable coroutine stacks so the collector can reclaim them.

The reserve avoids remapping guarded stacks between bursts. Linux x86-64
Release comparisons used Skynet and Wakeup Storm with one and three
workers under both collectors. Disabling the reserve substantially
increased Skynet batch time and CPU use. At 48 MiB, the paired cold
one-worker Wakeup Storm p95 increased by 9–13% relative to 64 MiB while
idle virtual size fell by about 15 MiB in that workload. The default
preserves burst latency. The capacity and expiry bound retention per
scheduler in hosts that run multiple VMs.

`LUA_REGISTRY_FIELDS` sets the number of named binding hints on ordinary
stacks. It accepts 0, 1, 2 and 4 and defaults to 4.
`LUA_HOST_REGISTRY_FIELDS` sets the capacity for host-entry and registered
callback stacks and accepts 0, 1, 2, 4, 8 and 16, defaulting to 16. Host-entry
stacks use this capacity whether or not they hold the VM cache loan. Each
entry stores validated lookup metadata. A zero capacity goes straight to
the registry. `LUA_RECURSIVE_FIELD_HINTS` controls one packed word of
field positions per eligible compiled prototype and up to four positions
and layout pointers per native activation. Generated reads validate the live
layout before using a position. Zero disables both forms of retention
and selects uncached field lowering. `LUA_CALLBACK_SLOT_HINT` controls
one stamped registration-slot hint per provider thread. Both accept 0 or
1 and default to 1.

`LUA_SCAN_FIELD_HINTS` accepts 0 through 4 and defaults to 4.
`LUA_SCAN_CAPTURE_HINTS` accepts 0 through 2 and defaults to 2.
`LUA_SCAN_ARRAY_HINT` accepts 0 or 1 and defaults to 1. These bounds apply
to the native and portable scan executors. Each active scan uses at most
four record borrows, two captured-field borrows and one dense-array
descriptor, with storage aligned to the executor's stack ABI. The
maximum scan cache is 288 bytes on 64-bit targets. The descriptors reuse
the same versioned lookup metadata as table borrows.
Every probe validates the relevant layout and binding and reads the
current cell. The scan discards the descriptors when it exits. A zero
setting skips that hint, and disabling all three removes the scan cache
frame.

`LUA_ARM_LOOP_ARRAY_HINTS` and `LUA_ARM_LOOP_CAPTURE_HINTS` each accept 0
through 8 and default to 8. They bound the array and captured-field
descriptors used by ordinary bounded loops on AArch64 and ARMv7, independent
of the scan hints. The descriptors borrow storage only during a native
loop activation and validate the table layout before reuse. These inline
layout guards use the same technique as the read-loop descriptors above.
Together with the borrow header they require at most 1 KiB of stack.
Zero selects ordinary lookup or store for that kind of access. With both
zero, the generated loop allocates no borrow frame.

`LUA_DARWIN_JIT_SLOTS` accepts 0 through 128 and defaults to 128 on Apple
Silicon. Native prototypes share one process-wide `MAP_JIT` mapping divided
into 16 KiB slots, for at most 2 MiB of executable address space plus 128
bytes of occupancy metadata and the pool's lock and counters. The single
mapping supports hardened processes. The pool lock serializes publication
and release. Unloading a prototype returns its slot for reuse, and releasing
the last live slot tears down the mapping. Exhaustion uses the existing
portable or VM path for the affected prototype. Zero reserves no mapping and
always uses those paths. The Apple Silicon diagnostic compares generated
and portable execution and exercises exhaustion and reclamation.

`LUA_ARMHF_JIT_BYTES` bounds the allocator backing for generated ARMhf
machine code per VM, from zero to 2 MiB, with a default of 2 MiB. It uses
the same reservation, prototype ownership and reclamation as the Linux
JIT on AArch64 and x86-64. Zero and exhausted reservations leave eligible
sites on the portable or VM path.

`LUA_LOOP_BINDING_HINTS` controls one method and one capture binding
snapshot per guarded native loop. The two snapshots and their slot indices
use 136 bytes on 64-bit targets. Each validates the live table, collector
epoch, layout and writer revision. They borrow storage for the activation.
Zero resolves the current binding under storage admission on every use.

`LUA_TASK_FINALIZER_HINT` controls one metatable pointer and layout per task
heap, occupying 16 bytes on 64-bit targets. It borrows the metatable from
the nursery's bounded root directory. Layout changes invalidate the
prediction and root pruning or heap teardown clears it. Zero reads the live
`__gc` binding under storage admission.

`LUA_REGISTRY_REFERENCE_HINTS` controls one integer lookup position per
participating stack and one free-list position per reference directory.
`LUA_PACKAGE_BINDING_HINTS` controls two weak binding snapshots per VM
for `_LOADED` and `_PRELOAD`. Both accept 0 or 1 and default to 1.
Zero resolves the current table or reference without keeping the hint.

`LUA_HOST_STRING_CACHE` controls retention of one weak API string cache
between host borrowers in each VM. At most one idle cache is retained, with
`STRCACHE_N` rows of `STRCACHE_M` entries and up to
`LUA_HOST_REGISTRY_FIELDS` binding hints. At zero the backing is freed when
the borrower returns it. The allocation-page loan has its own bounds.
`LUA_RECENT_STRING_HINT` controls one weak short-string pointer per API
string cache. A hit checks the current input bytes and collection epoch.
Both accept 0 or 1 and default to 1.

`LUA_IMMUTABLE_NATIVE_STRING_HINT` controls reuse of one weak immutable
long string in the stack's existing native string slot. Its complete Lua
object fits in the 512-byte small-object class. An epoch and a byte-for-byte
comparison validate a hit, as in Lua's weak API string cache. Zero keeps
shared-heap allocation and single-use recycling available. The loop binding,
task finalizer and immutable native string switches accept 0 or 1 and
default to 1.

`LUA_PATTERN_PLAN_CACHE` sets the number of parsed pattern plans held per
OS thread. It accepts 0 through 8 and defaults to 8. Each entry holds up
to 64 input bytes, 16 three-byte steps and three counters, for at most
920 bytes of TLS. Zero compiles directly into the current call's plan.
Every call runs the matcher against its current subject.

`LUA_CALLBACK_STACK_SPARES` sets how many idle execution stacks each
registration may retain. It accepts 0 through 32 and defaults to 8.
Each retained stack allows up to 1,024 value slots, 8 KiB of call frames
and the bounded per-stack string cache. Larger stacks and stacks with
private allocator leases are released for collection. Stacks with an
active hook or a published Lua thread identity are also released. An
application can associate arbitrary state with an exposed coroutine.
Each registration has one private builder stack for initialization and
replacement.
The reserve size is independent of the number of admitted providers.

`LUA_CHANNEL_METHOD_HINT` accepts 0 or 1 and defaults to 1. It uses
one flag on the VM's channel metatable to certify the original `send`
and `recv` bindings. As with Lua's metamethod presence flags, mutations
clear the proof before publishing a new binding. No extra storage or roots are
retained. At zero, calls resolve both methods through ordinary lookup.

## Parallel execution

A scheduler admits multiple coroutines in one VM. Tasks share the heap and
ordinary Lua object identity. Independent tasks can execute Lua simultaneously
on separate cores, including table access, capture mutation, allocation, and
collector activity. Multi-step operations on shared state require application
coordination. For example, two tasks can read the same value of `t.count`
before either writes back `t.count + 1`. A single task receiving updates
through a channel can own that counter.

| Entry | Execution and yield behavior |
| --- | --- |
| `lua_resume` and `coroutine.resume` | Run synchronously. An explicit yield returns values to the resumer. |
| `coroutine.spawn` | Schedule independent work in the VM. No host task handle is created. |
| SDK task submission | Transfer a coroutine to the scheduler. A yield gives other tasks a turn and discards intermediate values. The host collects the final outcome. |
| Registered callback | Invoke synchronously on the provider thread. Independent outer entries can overlap up to both admission limits. Yielding across the provider boundary is an error. |
| CLI `luthr.tasks.run` | Wait for the submitted group, discard normal results and propagate the first failure after cleanup. |

A task owns its coroutine's frames, roots, errors, hooks, and execution policy.
An execution slot grants managed execution capacity and holds local runtime
resources. A carrier is a reusable OS thread that runs a task while it holds a
slot. CPU-bound tasks can hand off at VM safepoints. Parking frees managed
capacity, and task migration preserves stack, roots, and error context.

Creating a coroutine with `lua_newthread` gives it a separate stack in
the same VM. The host controls when it runs and must keep it reachable.
After submitting it as an SDK task, leave its stack to the scheduler.
The host can wait for completion or integrate a nonblocking completion
descriptor into its event loop.

A compiled Lua loop can complete a first resume on the current stack when
the new coroutine's handle is consumed immediately and its first activation
can only read scalar values until return or yield. A call or operation that
can observe the handle uses the ordinary coroutine stack and ownership
protocol. Lua hooks and execution limits use ordinary dispatch.

The scheduler sizes managed parallelism once at startup. By default it
uses the available logical CPUs, subject to CPU quota and the worker
ceiling. A spare worker needs room above the slot count. Native calls
and foreign callback admission have separate limits. With one managed
slot, the scheduler can admit two outer callbacks by default. They can
overlap in native code while taking turns in Lua. Calls through the same
registration also need an entry limit of at least two to overlap.
See [embedding and execution policy](embedding-policy.md#scheduler-configuration).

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

After a major trace, automatic collection can switch to young collections
when recent allocations are mostly short-lived. The collector keeps the
default allocation allowance and reports incremental as the default Lua
mode. Explicit mode switches select the requested policy. A manual step
can drive an incremental cycle while leaving automatic selection available.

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
discards them. See [compatibility exceptions](review-exceptions.md) for
managed process I/O and process exit from spawned work.

The chunk pipe transfers bounded strings incrementally and parks producers or
consumers when capacity or data is unavailable. Chunk ownership survives
parking, cancellation, and shutdown. [Embedding and execution policy](embedding-policy.md)

## Products and targets

The SDK ships `luthr`, `luthrc`, static and shared `libluthr`, native Lua
headers, and strict C89 headers under `include/luthr/`. CMake provides
`luthr::shared` and `luthr::static`, and pkg-config provides `luthr`.

Supported targets are x86_64, AArch64, and ARMhf Linux with GNU libc or musl,
and Apple Silicon with macOS 15.0 or newer. [Build and test](building.md)
