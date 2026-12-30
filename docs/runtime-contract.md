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

### Standalone date table layout

The standalone serial runtime can reuse the hash shape of the nine-field
`os.date("*t")` record. LuaJIT's table duplication similarly uses a
template to initialize independent tables. Luthr stores field names,
positions, and collision links and writes the current conversion's
values into a fresh table on every call. [LuaJIT table duplication](https://github.com/LuaJIT/LuaJIT/blob/v2.1/src/lj_tab.c)

`LUTHR_SERIAL_DATE_LAYOUTS` accepts 0 or 1 and defaults to 1. With 0, the
standalone runtime inserts the fields on every call and allocates no
layout storage. With 1, a Lua global state owns one fixed-size layout
(`sizeof(SerialRecordPlan)`) and roots up to nine interned short strings
of at most five characters (`9 * sizestrshr(5)` bytes). Coroutines share
the layout within that state. It is populated from the second eligible
record with that state's seed and lives until the state closes. Garbage
collection marks the interned names when the layout is ready and
reclaims them at state close. The layout references no result table.

The standalone runtime has a single executor. Once published, the
layout is immutable. Returned table mutation, resize, and collection do
not affect it. An incomplete layout is ignored after allocation failure.
If a GC step at table creation could expose the unfinished table to Lua,
ordinary field writes preserve any changes made by finalizers. Records
with unspecified daylight-saving status use direct insertion.

### Standalone field-loop plans

LuaJIT guards table slot references and follows eligible metamethods while
recording a trace. The standalone serial executor uses a bounded C-frame
plan for short, integer-controlled loops over existing table fields.
Each operation reads the live slot. The plan checks live metamethod
bindings, upvalue receivers, operand types, and builtin identity before
using an inlined Lua handler. [LuaJIT indexed access recording](https://github.com/LuaJIT/LuaJIT/blob/v2.1/src/lj_record.c)

The prepared plan replaces its opcodes with relative handler offsets and
dispatches between handlers using computed gotos.

`LUTHR_SERIAL_FIELD_STEPS` defaults to 24 and accepts 0 through 48.
Zero selects the ordinary execution paths. A plan that exceeds its limit
also uses the ordinary paths. The bound covers the plan's descriptors and
temporary values, with one descriptor and one value per configured step
and one descriptor for the loop backedge.
The handler decoder uses up to 16 register references while building the
plan. The loop entry reuses the existing arithmetic-loop offset in its
prototype.

Borrowed slots belong to the current serial invocation. The plan may
update existing non-nil fields, with the regular GC barrier. A failed
guard returns to the exact Lua opcode, where callbacks, allocation, or
table growth can proceed after the plan is discarded. The bounded plan
has no heap allocation or independent roots. It expires on loop
completion, interpreter exit from the plan, or transfer to a debug hook.

### Standalone callback plans

LuaJIT records upvalue loads and stores in compiled traces. The standalone
callback executor lowers short, forward-only Lua functions to a portable
plan. It resolves arguments and captures from the live closure on each
invocation and stages capture writes until all guards have passed.
[LuaJIT upvalue recording](https://github.com/LuaJIT/LuaJIT/blob/v2.1/src/lj_record.c)

`LUTHR_SERIAL_CALLBACK_KIB` defaults to 4 and accepts 0 through 16.
Each global state counts the bytes of its immutable plans against that
budget. Each eligible prototype can own one allocation of
`sizeof(SerialCallback) + count * sizeof(CallbackStep)`, bounded by
24 steps. Plan storage uses the state allocator and is reclaimed with
the prototype. Zero selects the ordinary execution paths. Reaching the
budget or an allocation failure also selects the ordinary paths.

Plans store operand indices, literals and branch destinations. They read
the current upvalue cells, field contents and builtin identity on each
call. Writes and return values live on the active C frame until commit.
Aliased captures read the last staged write for their cell. Failed guards
discard the staged values before the interpreter runs the original call.
Hooks, errors and yields retain their ordinary Lua call behavior.

### Standalone compiled table reads

Verified straight-line table reads can use generated x86-64 code. Like
LuaJIT's guarded table accesses, the generated code checks live types
and array bounds before it loads a value. Hash reads use Lua's raw
lookup routines. A failed guard leaves the call frame available to the
portable executor. [LuaJIT x86-64 table access compiler](https://github.com/LuaJIT/LuaJIT/blob/v2.1/src/lj_asm_x86.h#L1275)

A compiled prototype owns one read-execute mapping. It shares the
existing `LUTHR_SERIAL_NATIVE_PAGES` limit of 32 pages by default and
256 pages at most. A setting of zero, an embedder-supplied allocator, a
full budget, or mapping failure uses the portable executor. Prototype
collection releases the mapping and its budget slot. Constants referenced
by the code belong to that prototype. Captures, keys, values, and result
storage are read or supplied anew for each invocation.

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
