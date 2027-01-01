# Embedding and execution policy

## Interfaces and ownership

`<luthr/lua_runtime.h>` owns a VM and supplies synchronous execution, allocation
caps, module registration, warnings and default invocation policy.
`luthr_lua_runtime_state()` borrows its state for the full C89 Lua API in
`<luthr/lua.h>` or the scheduler API in `<luthr/tasks.h>`. Native bindings use
the ordinary Lua headers. The two interfaces share a state. A C++ binding
can include `<lua.hpp>` for the Lua declarations with C linkage.

The C89 interface represents a Lua integer as high and low 32-bit words.
Use `luthr_lua_integer_make(high, low)` to construct it. For example, the
`%I` conversion in `luthr_lua_pushfstring` expects a `luthr_lua_integer` by
value. The same conversion in `lua_pushfstring` expects a `lua_Integer`.
Pass the type required by the entry point even when both occupy eight bytes.

Clangd shows the stack effects and ownership rules on function declarations.
For a convenience macro, follow the expansion to the function it calls.
For example, `lua_pcall` calls `lua_pcallk` with no continuation. Its C89
counterpart `luthr_lua_pcall` calls `luthr_lua_pcallk` the same way.

### A synchronous C89 host

This program opens the standard libraries, runs a Lua buffer and releases
the VM. Link it with `luthr::shared` or `luthr::static` as shown in the
[equipment monitor](embedding-example.md).

```c
#include <luthr/lua_runtime.h>
#include <stdio.h>

int main(void) {
  static const unsigned char code[] = "print(6 * 7)";
  luthr_lua_runtime *runtime = NULL;
  luthr_lua_runtime_status status = luthr_lua_runtime_new(&runtime);
  if (status != LUTHR_LUA_RUNTIME_OK) {
    fprintf(stderr, "%s\n", luthr_lua_runtime_status_string(status));
    return 1;
  }
  status = luthr_lua_runtime_run_buffer(runtime, code, sizeof(code) - 1,
                                        "=example", 0, NULL,
                                        LUTHR_LUA_RUNTIME_OPEN_LIBS);
  if (status != LUTHR_LUA_RUNTIME_OK)
    fprintf(stderr, "%s\n", luthr_lua_runtime_error(runtime));
  luthr_lua_runtime_free(runtime);
  return status != LUTHR_LUA_RUNTIME_OK;
}
```

File and buffer runs replace the global `arg` table and discard script
return values. Globals and loaded modules persist between runs. To work
with values directly, borrow the main state and use the Lua stack API.
Release the runtime through its owner. Do not close the borrowed state.

### Libraries and ownership

Opening the package library makes the built-in `require("luthr")` module
available. With selective library loading, include
`LUTHR_LUA_RUNTIME_LIB_PACKAGE` through the facade or `LUA_LOADLIBK` through
the native Lua API. An explicit `package.preload.luthr` entry takes precedence.
See [parallel sorting](cli.md#parallel-sorting) and
[secure randomness](cli.md#secure-randomness).

Serialize synchronous host operations on a runtime handle. Scheduler creation,
stack preparation and result collection on the same receiver are also
host-serialized. Task poll, wait and cancel operations may run from other host
threads. Admitted tasks execute concurrently within one VM; the host must stop
accessing an adopted coroutine after successful admission.

A VM outlives its scheduler, task handles and callback registrations. Outcomes
remain rooted until collected, including Lua errors. Collection transfers them
once to a receiver in the same VM. A NULL receiver discards them without using
a host stack. If receiver stack growth fails, the outcome remains available
for retry. Free task handles after collection and before freeing the scheduler
or VM.

The VM creates a scheduler on demand for `coroutine.spawn` and large parallel
sorts. Sort workers are scoped to the call and produce no host task handles
or completion events. A sort with an invocation policy or debug hook runs
on its caller so callbacks retain the same controls. A host can
acquire a compatible runtime-owned scheduler with
`luthr_lua_scheduler_new()`. Once host handles and registrations are
retired, `luthr_lua_scheduler_release_to_vm()` gives ownership back to the
VM and invalidates the host's scheduler pointer. Detached work can keep
running until VM shutdown cancels and retires it.

Use `luthr_lua_task_submit()` to hand the scheduler a prepared coroutine
and arguments. On a fresh coroutine, put the function at index 1 followed
by exactly `nargs` arguments. On a yielded coroutine, the top `nargs` values
become the resume arguments. If the count is invalid, submission returns
`LUTHR_LUA_RUNTIME_ERR_ARG` and the host retains the unchanged stack.

A scheduled Lua yield hands off execution and discards
intermediate values. Use ordinary `lua_resume` when the host needs to
inspect a yield or provide values at the next resume. The convenience
function `luthr_lua_task_submit_buffer()` loads a chunk without replacing
the shared `arg` table. A protected load failure leaves the Lua error
on the host stack.

### Concurrent stream callbacks

With the Lua C API, separate host threads can resume distinct, rooted
coroutines in one Luthr VM. A synchronous `lua_resume` runs on the calling
thread. The host chooses how many streams to admit. Scheduler slots and
registered callback limits do not bound these direct calls.

For a stream binding such as an HAProxy sample fetch, keep one owner for
each active stream. Reuse its coroutine for sequential calls only after
consuming the previous results. Pass `NULL` as `from` for a top-level host
call or the actual resuming Lua thread for a nested call. Keep the stream
and its native resources alive through every resume and cleanup. Copy
results that must outlive the stack values.

Keep the instruction hook and elapsed-time budget with the stream. A
synchronous fetch can handle a forced hook yield by checking the budget,
reinstalling the hook and resuming with zero arguments. Reject unsupported
application yields. A yieldable action can instead retain its suspended
coroutine until the host schedules it again. Handle errors on the owning
thread and check `lua_closethread` for cleanup errors before reusing a stack.

HAProxy's shared-state lock also protects host operations. Before narrowing
it, separate these responsibilities in the binding.

* Serialize multi-call operations on the parent stack, including creating
  and rooting a child. Coordinate releasing registry references with the
  last user of each child.
* Keep a stable VM-wide panic handler. `lua_atpanic` exchanges the function
  pointer atomically. It does not reserve the handler for the calling
  thread or wait for an earlier invocation to finish. Protect fallible
  setup and result handling on the calling thread. Swapping handlers around
  a per-thread jump buffer can expose another stream to the wrong handler.
* Synchronize shared native objects and compound policy updates. Publish
  complete snapshots and keep transaction handles out of background jobs.
  Stop admission and drain active calls before releasing their resources
  or closing the VM.

For a synchronous, non-yielding operation on plain data, a
[registered callback](#native-work-callbacks-and-stopping) provides
protected entry and a configurable admission limit.

## Scheduler configuration

| Field | Default when zero |
| --- | --- |
| `parallelism` | Visible logical CPUs, including SMT siblings. Limited by the CPU quota rounded up and the startup worker ceiling minus one. |
| `native_limit` | Carrier ceiling minus managed slots |
| `carrier_limit` | Process worker limit. An explicit `native_limit` alone selects managed slots plus native permits. |
| `callback_limit` | Twice the selected number of managed slots |
| `quantum_instructions` | An elapsed-time scheduling slice checked at safepoints |

A nonzero scheduling quantum rounds up to a multiple of 1,024 VM
instructions. It controls when tasks can hand off. Use the invocation's
`instruction_limit` to stop work that exceeds a budget.

Linux uses affinity and visible quotas. macOS uses the online logical CPU count.
The slot count stays fixed for the scheduler's lifetime. The scheduler starts
one worker per managed slot plus one spare. Blocking native calls grow the
live pool as needed. An explicit carrier ceiling must cover the managed slots
and native permits.

`luthr_lua_process_set_thread_limit()` configures the shared worker budget
for all VMs in the process. The default is 10,000 Luthr-owned workers. A
reduction below existing reservations returns `BUSY`. The interpreter sets
this budget from `--max-threads` or `LUTHR_MAX_THREADS`. An embedding host
sets it through the SDK.

`luthr_lua_scheduler_set_thread_limit()` and Lua's
`require("luthr.tasks").thread_limit([N])` control one scheduler within the
configured ceiling. Excess workers retire at idle boundaries, retaining
stack affinity for active native frames and pins. The scheduler reports an
allocation error if shared capacity or the OS prevents worker creation.

`luthr_lua_scheduler_snapshot()` samples activity while the scheduler runs.
`running` counts occupied Lua slots. `native_active` counts native permits,
including cached grants, and `callbacks_active` includes admitted providers
outside Lua. These counters can change between reads. To determine whether
a particular task has completed, poll its handle.

## Task completion and event loops

`luthr_lua_task_wait()` and `luthr_lua_task_poll()` return `OK` when an outcome
is ready. Read `result.status` for the task outcome and `result.lua_status`
for the Lua status. Wait accepts milliseconds, with zero for a poll and a
negative value for an indefinite wait. `PENDING` leaves the result record
unchanged.

For an event loop, register the borrowed descriptor from
`luthr_lua_scheduler_fd()` for readability. Have one dispatcher handle
notifications for the scheduler.

1. On readability, call `luthr_lua_scheduler_drain()` and check its status.
   A direct `read()` bypasses rearming and can prevent future wakeups.
2. Call `luthr_lua_task_poll()` on **every outstanding handle**. A task
   that finishes during the drain can share the wakeup just consumed.
3. Collect each ready outcome and free its handle after successful
   collection. Wait for readability again only after finishing the scan.

The descriptor signals a change. Several tasks can finish on one wakeup,
and a wakeup can have no remaining result, for example after a synchronous
wait and collection. The scheduler closes the descriptor when freed.

## Invocation policy

Synchronous runs create fresh invocation policy from the facade defaults.
Task options are copied at submission. NULL options snapshot facade defaults,
or unrestricted defaults for a raw VM. Explicit zero fields disable limits;
a NULL trace callback disables observation. Callback and context storage remain
caller-owned for the lifetime of the invocation or registration.

Replacing or removing the facade's observer revokes its use by existing tasks
that inherited it. A host setter waits for retired observer calls to return,
after which their context can be reclaimed. A setter called by an observer
changes the registration without waiting for in-flight calls. Use a later
host setter or runtime destruction before reclaiming that context.

An instruction budget belongs to one invocation and follows its nested
coroutines and same-carrier callbacks across yields. It is not reset by a yield
or shared as a mutable VM-wide task budget. Registered foreign callbacks use
their own invocation policy. Exhaustion reports
`LUTHR_LUA_RUNTIME_ERR_LIMIT`; Lua protected calls cannot repeatedly swallow it
and continue indefinitely. Instruction limits bound VM work, not elapsed time
or arbitrary native execution.

Trace callbacks receive borrowed source bytes and a positive one-based line.
Copy data needed after return. Callbacks must return normally; yielding, Lua
errors and longjmp across the observer boundary are unsupported. Respect the
public facade's reentry restrictions and keep callback/context storage alive
until observation ends. Separate task invocations may invoke observers
concurrently, so shared observer context requires caller synchronization.

Warning callbacks receive one borrowed fragment at a time. A nonzero
continuation flag indicates another fragment follows. The runtime keeps
fragments from different carriers in separate messages. Replacing the warning
sink takes effect on the next fragment.

## Native work, callbacks and stopping

Blocking native calls keep their live C activation on its original carrier
while releasing managed execution capacity. Native API reentry follows the
runtime's managed ownership protocol. Explicit carrier pins let binding authors
keep create/use/close operations on the required thread; they do not make a
foreign library reentrant.

Foreign callbacks are registered with bounded entry capacity. Revoke the
registration, then obtain provider acknowledgment that no further caller
can start using the handle. This includes providers holding a copy of the
handle who have yet to enter the API. Acknowledge only after synchronizing
with those providers. Joining the provider threads is one way to do this.
`luthr_lua_callback_free()` returns `BUSY` while a caller is attempting
admission, executing or cleaning up. Retry after those calls return.

The invoke function marshals and calls through Lua
inside a protected boundary and cannot yield across the provider boundary.
Calls return `BUSY` when an entry limit is exhausted and `ERR_CLOSED` when
admission is closed. Nested callbacks on the same carrier share the current
invocation policy. Foreign entries use the options copied at registration or
snapshot the runtime defaults at entry when registration used NULL options.

Zero or one for `entry_limit` admits one outer call at a time. With a
larger limit, concurrent callers of one registration can run the same
closure on separate coroutines in the same VM. The runtime adds stacks on
demand. [Idle stack retention](runtime-contract.md#runtime-cache-policy)
is bounded separately by `LUA_CALLBACK_STACK_SPARES`. Overflow stacks,
oversized stacks and stacks with private allocator leases are released
for collection on return. The same applies to stacks that return with an
active hook or whose coroutine identity was exposed through Lua or the C
API. At zero, every execution stack is released. Periodic collection
polling continues when the callback stack is replaced.
The scheduler's callback limit bounds outer foreign calls across registrations.
By default, the scheduler admits two outer calls per managed slot. A provider
keeps its admission while marshalling or waiting in native code. A second
provider can use the available slot during that time. Even with one slot,
native code can overlap. Set `callback_limit` to one if all outer callbacks
on this scheduler must be serialized. Managed parallelism still bounds how
many calls can run Lua at once. A host mutex held across entry still
serializes those calls.

When a provider enters native code, it keeps its callback stack. The
scheduler can offer its managed slot for reuse through the stack's ownership
word. A short native call can then reclaim both in one atomic operation.
Another provider, a queued Lua task or a collector can take the slot while
the first provider is still in C. In that case the returning provider waits
for managed capacity before continuing Lua on its original stack.

An outer scheduled callback can allocate temporary tables, strings and
userdata in a private part of the VM heap. References to shared objects
remain visible to the collector. Publishing a private object transfers its
allocation group to the shared heap without moving it. Full collection
coordinates this transfer with active providers. On a successful return
the runtime can discard unreachable private allocations together after
restoring the stack. Errors, open upvalues and pending finalizers use
shared collection when the group cannot be discarded.

With the built-in allocator, each managed slot can retain up to four empty
8 KiB pages for reuse. An admitted callback can borrow those pages while
its provider is outside Lua, even if another provider acquires the slot.
Only empty storage is reused. Separate invocations get fresh Lua objects.

Nested calls to the same registration from the same execution reuse its
stack and admission, even at capacity. Separate outer calls have no affinity
to a particular coroutine or provider thread. Pass request data through the
invoke context and copy out results before returning. Restore hooks and
clear borrowed pointers before returning a stack to the runtime. Protect
shared host data and multi-step updates to shared Lua state when necessary.
For handlers relying on exclusive access through this registration, use
a limit of one and handle `BUSY`. A handler that needs a fresh identity
per request or must suspend back to the host needs a separate coroutine.

An instruction budget counts VM instructions. A host enforcing a CPU budget
can use a count hook on an otherwise unrestricted registration to sample
the calling thread's CPU clock. Keep accumulated CPU time with the request.
Protect the Lua call so the host can restore the hook and clear borrowed
request pointers on success and on error. This requires control of the hook
and does not preempt opaque native work.

Cancellation requests stop at supported boundaries. A timeout or cancellation
does not forcibly interrupt arbitrary native C. Shutdown stops admission and
requests task cancellation; pending native activations must still unwind.
Observe completion, collect outcomes and retire registrations before freeing
the scheduler. Explicit shutdown permanently closes task admission for
that VM. To end a group and allow future submissions, free a quiescent
scheduler without shutting down the VM.

During Linux early boot, `luthr.wait_random_ready()` can wait in the kernel.
A scheduled task releases its Lua slot during the wait. In a synchronous
host invocation, the calling thread waits until the syscall returns.

Bounded pipes expose Lua `send`, `recv`, `close`, and `stats` methods. A chunk
is at most 1024 bytes. `luthr_lua_pipe_new()` accepts up to 64 chunk slots.
Zero selects one slot. `send` waits
for space and returns the byte count. `recv` waits for a chunk and returns
`nil` after the pipe is closed and drained. Close wakes pending operations,
and further sends raise a Lua error. Create pipes inside a protected Lua
boundary so allocation errors can be handled.

## Allocation, stacks and module state

The facade allocator owns runtime-managed memory. A zero byte cap means
unrestricted; a nonzero cap applies to physical allocator requests, including
pooled backing pages. This is not a process RSS limit or a cap on memory
allocated independently by native libraries.

Measure live VM bytes after collection separately from peak process RSS.
A module can close a native resource while retaining its buffers until
the userdata finalizer runs. Overlapping owners multiply that peak, and
the system allocator can retain freed pages for later use.

Lua-owned recursion checks the current OS thread's stack bounds and reports
exhaustion as a Lua error. On Linux with glibc, this check caps the native
worker budget at 128 KiB, matching musl's default worker stack. The main
thread uses its operating-system stack bounds. The budget follows the
native thread across nested Lua states and coroutines and reserves 32 KiB
for error recovery. Native modules remain responsible for their own stack
consumption and cleanup.

Module openers borrow a state and must preserve embedder-owned extra space.
Keep module data in owned userdata or registry keys. Registered Lua source and
C opener records are retained until facade destruction, including replaced
registrations; failed registration releases its new record.

The public headers specify exact status codes, defaults and lifetimes. The
`public_tasks_*`, `native_lifecycle_*`, `lua_contract_*` and
`lua_native_stack_*` tests exercise these contracts. The
[build guide](building.md) describes target and linkage coverage.
