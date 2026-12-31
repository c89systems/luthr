# Luthr runtime architecture

Luthr runs Lua coroutines concurrently over one heap. The scheduler
multiplexes tasks across OS threads, and the VM coordinates object access,
collector participation, and native reentry through explicit ownership
boundaries. [Runtime specification](runtime-contract.md)

## Source map

The owning runtime and task headers live in `include/luthr/`. The Lua 5.5
headers in `src/runtime/` also supply the declarations and descriptions for
the [generated C89 interface](building.md#targets-and-prerequisites).
The SDK entry points in `src/` connect the host to the Lua core.

| Operation | Entry points in `src/` | Implementation in `src/runtime/` |
| --- | --- | --- |
| Start the interpreter or compile a chunk | `lua_tasks.c` for CLI task groups | `lua.c`, `luac.c`, `lparser.c`, `lcode.c`, `ldump.c` |
| Call Lua from a host | `lua_runtime.c`, `policy.c` | `lapi.c`, `lapinative.c`, `ldo.c`, `lpolicy.c`, `lgate.c` |
| [Schedule tasks and callbacks](#scheduling-and-native-execution) | `tasks.c`, `cpu_capacity.c` | `lcorolib.c`, `lscheduler.c`, `ltask.c`, `lcallback.c`, `lcontext.c` |
| [Share values](#ownership) | | `laccess.c`, `lsharing.c`, `ltableaccess.c`, `ltablestorage.c`, `lregistry.c` |
| [Allocate and collect](#allocation-and-garbage-collection) | | `lmem.c`, `lmempage.c`, `lworld.c`, `lcollector.c`, `lpacer.c`, `lsweep.c` |
| [Execute bytecode and native code](#vm-and-code-generation) | | `lvm.c`, `lvmexecute.h`, `ljit.c`, `ljit_*.c` |

## Ownership

| Owner | State and responsibility |
| --- | --- |
| VM | Shared object identity, interned strings, prototypes, lifecycle, and collector phases |
| Execution slot | Managed admission, local runnable work, allocation caches, and publication bookkeeping |
| Task | Coroutine frames, roots, policy, cancellation, errors, outcomes, and wait registrations |
| Shared object or cell | Mutable contents, storage versions, and access synchronization |
| Carrier | Physical stack, live C activations, and pinned native resources |

A state gate coordinates managed execution and short stack API admissions for
one Lua thread. An admitted task retains exclusive execution of its own
coroutine. Shared table reads validate versions and use storage that remains
live through the admission. Layout changes and conflicts enter the relevant
object's slow path. Weak-reference reads account for the collector's phase.

A short store in an unpartitioned shared table can claim its layout
version while there are no advertised writer groups. It publishes the
value before advancing the version. A rejected store reopens the same
version so the caller can enter the ordinary assignment path. A layout
owner joins an in-flight short store before changing the layout. A
collector defers the scan if the table is busy.

The VM hashes the remaining element claims into 512 writer rows. Each
row records the table that owns the claim and uses the low bit of
that pointer to request a wake. A waiter sets the bit only while the
same table owns the row. Release clears the owner and takes the wake
request in one atomic exchange. Waiters recheck the owner after waking
and register again if needed. Layout owners also check outstanding
claims in the groups advertised by the table.

### Host coroutines and guarded reads

At the main stack's base C frame, `lua_newthread` can allocate the
coroutine, its extra space and its initial Lua value stack in one block.
The main stack supplies the block from its allocation cache. The child can
separately borrow the VM's [host allocation cache](#allocation-and-garbage-collection)
for objects it creates. Each call creates a distinct Lua thread, even
when the allocator reuses storage from a collected thread.

The embedded host value stack holds twice the space counted as live for an
idle base frame, matching the collector's trim target. With the builtin
allocator, an ordinary coroutine also stores its default-size value stack
with the coroutine state. Managed allocation pages pack the coroutine
records together and place their initial value stacks in a trailing array.
Each record and its stack slot have the same lifetime. Either stack can grow
into a separate allocation.
When `lua_closethread` resets the coroutine or the collector trims it to fit,
the runtime reuses the embedded storage. It preserves live values, including
an error object returned by close, and retargets the frame pointers before
releasing the separate allocation.

The bounded constructor requires the main stack to be on a publisher
list and its current page to have a free block. It checks GC pressure
before taking the block. If the check or reservation fails,
managed entry checks for collector work and can refill the page or use the
ordinary constructor. The cost of `lua_newthread` can therefore include
collection work triggered by earlier calls.

The ordinary constructor reserves both the coroutine and its value stack
before publishing the child. A custom allocator or large initial frame uses
separate storage. An emergency collection can run while the coroutine storage
is still an unpublished block. If the stack allocation fails, the runtime
releases that block before raising the memory error. Configured thread hooks
retain protected construction so the hook can observe its rooted child and
raise an error during initialization.

The main stack publishes the inline child's participation record before
returning it. The bounded push clears the main stack's top-relative
result view and leaves existing arguments in place. The main stack
gate serializes these publications. Under the world mutex, a scanner
takes the pending list as a batch and links it into the participant list.
When stopping the VM, the collector requests the stop before scanning.
After joining the main stack, it takes any children published during
the stop before inspecting the quiescent heap.

In generational mode, an inline child published onto an empty pending
list can withdraw when the host pops its last result. The child must
still be the only pending entry. Under the stack gate, the VM checks
that the coroutine is at its empty base frame with no pending close,
open upvalues, native activation, outstanding roots, private storage
or allocation debt. An atomic removal fails if a scanner took the
batch or the main stack published another child first.

Withdrawal leaves the coroutine dormant. Its Lua identity, references
and GC ownership are unchanged. An inline host child re-enrolls before executing
again, consuming the retirement proof established during withdrawal.
A managed caller holding both stack gates can borrow an ordinary dormant
child while one admission covers both root ranges. Independent entry or
publication of an operation root enrolls the child under the world mutex.
Status observations can borrow dormant stacks directly.

When an inline host child becomes unreachable, the sweeper checks the stack
gate and value reservations under the world mutex. If the gate is still
dormant and unreserved, withdrawal already established that the stack
can be returned directly. Reentered children need the full storage
and participation checks.

When a trace starts while the VM is running, the collector first marks
the enrolled collector threads, coroutine operations and task roots.
Under the same world mutex it requests acknowledgement and links the
pending children. In that pass it publishes any operation roots on those
children through the marking barrier and settles their allocation charges
until it reaches a stack that still owes acknowledgement. It finishes
linking the batch and resumes the handshake at that stack. The initiating
thread stays active and acknowledges only after the root queue is ready,
so other workers cannot start scanning a partial queue.

The participant list links and thread pointer sit next to the operation
root counts, pending allocation charge and gate fields that the collector
checks in this pass. This keeps the scan local even when consecutive
participants occupy different pages. The gate's wait queue follows the
native argument and result slots. Each field retains its own synchronization
rules.

The main stack records the current storage epoch before publishing an
inline child. The child has no outstanding storage borrows. Its first
managed entry still checks the epoch and collector requests after
acquiring the stack gate. If the epoch has advanced, the child reports
the new epoch before borrowing table storage.

The runtime initializes the stack gate separately from the surrounding
thread state. Each range of thread state is cleared from its end in
fixed-size blocks. The allocation header and the two spare call frames
lie outside those ranges.

An inline stack starts with its C base frame. Bounded API operations
initialize each value before advancing the stack top. A guarded read
uses scratch registers and writes only its results back to the stack.
The collector scans the live prefix. Before exposing a larger register
range, the runtime links the two reserved call frames and clears the
unused slots to nil in one pass. This happens under the stack gate or
a storage ticket held by a host entering `lua_resume` or `lua_pcall`.
The clear starts at the stack top, preserving arguments and any links
between to-be-closed values below it.
This transition also applies when another thread first enters the child
or a Lua caller resumes it through a paired stack reservation.

`coroutine.resume` and `coroutine.wrap` share paired admission and result
handling. The parent and child can hold both stack gates under one managed
admission. A bounded yield continuation can return directly to the parent,
including the success flag for `resume`. A Lua hook on the child can read
the hook registry under the same admission. The active gate belongs to the
parent until the runtime transfers admission to the child or the child returns.

When a call chain outgrows the two spare frames, each of the first two
allocations adds three frames. For an inline host stack without a cache
loan, private allocation directory or active execution, the first block
uses an exact-size allocation. If that fails, the normal frame pool
handles the request and its emergency retry. Further extensions use
the pool. Deeper calls add six frames per block.
Ordinary trimming keeps both small blocks if allocated. Deeper chains
return at most half the allocated frame storage per pass.
`lua_closethread` leaves the blocks available for immediate reuse.
Once only the small blocks remain, a collector trim can release them
if the closed stack is empty and at its base frame. A pending close
error keeps the stack nonempty until the host removes it. Active frames
and the two spare frames needed by finalizers remain at stable addresses.

When a host passes a parent to `lua_resume` or `lua_closethread`, the VM
samples its C call depth and releases the parent before entering the child.
For an idle parent, a values ticket, an empty stack gate and the absence
of a preferred native carrier suffice. Depth writers hold that ticket
or join it before modifying the count. Reading the count touches no Lua
values, so sibling calls can sample it during root collection without
waiting for a stack snapshot. Other parents use the ordinary observation
checks or managed entry. A zero depth permits the same guarded reads as
a null parent. A pending hook event or a suspended child requires ordinary
execution.

The VM also tries the guarded reader at the first instruction of a
verified Lua function, including after a tail call. The installed frame
already holds the stack and keeps shared storage live. The reader runs
in scratch registers and commits only if the entire body fits before
the next poll or count hook. Line, call and return hooks, open captures
in the result area and resumed hook frames require ordinary dispatch.

During a guarded call, consecutive integer reads from the same table
register can share a layout check. The first index may be dynamic and
subsequent indices must be constants. Each slot still has its own bounds
and value checks. Writing to the receiver register ends the group.
For a direct host read, a storage ticket retains the array. A miss or layout
change discards the scratch values and restarts ordinary execution with
the original stack and hook count.

For an interned short string, the guarded reader checks up to four nodes
in a flat hash and validates the table layout before accepting a hit.
Records, partitioned hashes and split values use their own read protocols.
An unresolved lookup returns to ordinary dispatch so that a missing key
can invoke `__index` with the original receiver and key.

Each call evaluates the verified body from its current arguments,
captures and table entries. Scratch registers belong to that invocation.
The VM keeps no history of the inputs or computed results for later calls.
The [result view](#returning-results-and-sharing-captures) describes
values already on the stack for the current caller.

### Registry references and binding caches

Pointer-key raw lookups read the current slot under a storage ticket or
ordinary managed admission.

A serial host can remember the location of one integer registry reference
across coroutine handoffs. Other stacks keep their own location in the
string cache when one already exists. Reading a reference never allocates
a cache. Under a storage ticket, `lua_rawgeti`
checks the registry binding, table layout and block version before
following the cached pointers. Each lookup samples the current tag and
payload directly into the next free stack slot. The stack top advances
only after the reader verifies that the partition stayed stable. A failed
read leaves the live stack unchanged for the ordinary lookup. A host can
replace a value with another of the same type without invalidating the
location. Other stacks can read the registry independently.

The main stack allocates registry references in the last array partition,
outside the string hash partitions. For bounded `luaL_ref` and `luaL_unref`
operations, it publishes both the values and shared-read bits in one stack
claim. That claim also reserves the main partition once the caller has
checked that neither a partition writer nor a layout owner is present.
Ordinary writers check the main claim after taking the partition gate.
The sequentially consistent claim and checks ensure that at least one
side sees the conflict. A layout owner closes admission before waiting
for an earlier claim to finish. A collector can defer that scan.

The bounded writer retains the storage ticket through the value update,
partition version changes and GC barriers. The writer reserves a stack
slot but uses it only to root the registry table during a partition
wake. It releases the ticket before any wake, allocation or retry.
A sibling returning a reference uses the partition gate. The registry
directory stays fixed, so either reservation can validate the current
layout before reading the free list or locating an array block. A partition
writer clears its writer bit by subtracting one, preserving any waiter bit
and observing it in the same atomic operation. The reservation belongs to
the Lua stack, so a different host thread can take it on the next call.

A coroutine is outside the task nursery and has no sharing word, so
storing a thread reference skips the promotion checks. The partition
writer still checks the old tag to decide whether to advance the
version. During tracing it also reads the old collectable value and
shades both the removed and inserted edges before writing, even when
the tag stays the same.

The registry directory records the location of the last slot released
under the main stack's bounded claim. Registry growth appends blocks and
keeps existing cells in place. The main stack can use this location to
release the same slot again or to allocate it when it heads the free
list. Allocation reads the current link from the cell under the claim,
since a sibling can return other references between calls. Replacing the
registry also changes which directory, if any, supplies the location.

The VM shares one weak binding hint for each of `_LOADED` and `_PRELOAD`.
Readers copy a hint under its sequence counter before following any
pointers. Managed admission retains storage while readers check the
registry binding, layout and partition revision. A miss reads the actual
registry. Only a reader that can still claim the sampled sequence may
publish a replacement. Concurrent readers can proceed without waiting.

On a cache miss, `require` retains the selected loaded table even if the
loader replaces the registry entry. For a single short module name with
no embedded zero, the VM can probe the current package, searcher list
and preload table without calling Lua. If the first searcher is the
built-in preload searcher and the loader is a function, the VM pushes
the loader and its arguments directly. It keeps four temporary roots for
the key, loaded table, origin and result. Hooks, pending collector work,
metamethods and custom searchers use the full search path. Both paths
call the loader once and apply the same cache and return-value rules.

Named registry reads use the VM's binding cache while a stack holds the
host cache loan. Other stacks can use their own string cache. The address
of the supplied name selects a starting slot. Native and managed readers
compare the complete name with the cached copy and probe up to four slots
on a collision. A matching name alone cannot identify a binding. Before
following a cached table pointer, the reader checks the registry version.
It then validates the layout and partition revision and checks the registry
version again. A native stack claim can reuse an existing snapshot.
Refreshing one requires shared read access to the registry storage.

Lua debug hooks use this cache for the registry binding of the hook
table. Each event still looks up the current thread in that table, so
replacing the hook takes effect on the next event. A missing registry
field follows the ordinary `__index` path.

### Returning results and sharing captures

After a guarded host read, a successful `lua_resume` back to the base
frame or a successful fixed-result `lua_call` or `lua_pcall` into Lua,
the VM can publish compact descriptions of the top two results for C API
queries at indices `-1` and `-2`. The Lua stack keeps the values alive.
The caller publishes both positions, clearing any absent second result,
before marking them available in the stack gate. A reader on any thread
checks the marker before and after reading one position. The next stack
claim consumes the marker before mutation, including a push that changes
both relative indices. Attached runtime code that can edit slots directly
does not publish a result view on return to C.

When the preferred native thread copies a stack slot with `lua_pushvalue`,
it can publish the copied type at index `-1` as it releases its stack
claim. The type identifies integer and floating-point values separately
and distinguishes both booleans. Queries that need the actual payload
still read the stack. The original argument slots remain unchanged.

Outside concurrent marking, the preferred carrier can copy an ordinary
slot or pop a relative number of slots under a short stack claim.
A pop retires argument observations before moving the top. If the pop
would remove a to-be-closed slot, the carrier releases the claim without
moving the top. The general path checks the live stack again and runs
the close methods. Pseudo-index copies and operations during marking
keep their usual snapshot and tracing checks.

A published Lua closure uses stable upvalue cells for mutable bindings. An
open binding can identify its owner register with a stack offset. The VM routes
captured register reads and writes through cell-aware paths where needed.
Debug operations, closing, and upvalue joining use the same binding protocol.
Shared cells can hold an integer in a single atomic word. Compiled and
interpreted writes can replace an existing packed integer directly. A
change between packed and general storage takes the cell lock and advances
the binding version. This prevents a loop from continuing to read a field
of a previously captured table after an integer replaces it.

The compiler and collector share the opcode rules for register access.
When choosing dispatch handlers the compiler includes potential call
results and the whole generic-for group. At suspension the collector
retains the cells and only those shared register shadows the current
instruction can use. Native frames retain their full live stack range.

## Scheduling and native execution

See [native workers](native-worker-expansion.md) for the distinction
between a managed execution slot, a worker thread and a native permit.

Carriers draw tasks from slot-local queues and steal runnable work from peers.
Safepoints serve fairness, collector requests, cancellation, and instruction
budgets. A carrier can hand its slot to another runnable task at a safepoint
while peer carriers continue executing. Park and wake operations coordinate
readiness with context publication. A resumed task carries its state and
ownership to the selected carrier.

When dispatch has assigned a slot, an unpinned task returning from a wait
can claim a free stack gate directly. It still joins outstanding stack
accesses, checks collector requests and the storage epoch, and applies
the current execution policy. A busy gate or a queued predecessor sends
the task through ordinary admission.

An execution slot is the scheduler's logical processor. It owns a run queue,
allocation caches, and up to 96 retired spawn records with guarded stacks.
At capacity, a processor moves 32 records to a shared reserve and releases
any excess. The reserve grows on demand to 512 records per processor, capped
at 4096 per VM on 64-bit platforms and 256 on 32-bit platforms.

When a detached task needs a new native stack, the scheduler maps up to
16 stacks together. Each stack has its own guard page at each end and can
be released independently. When trimming the cache or shutting down, the
scheduler combines consecutive retired stacks that touch in virtual memory
into one unmap operation. A live stack or an unused part of the reservation
ends the range. Shutdown also releases the unused part of the reservation.
If a batch cannot be mapped or protected, the scheduler
discards it and switches to individual mappings. Allocation can still fail
synchronously before admission.

A carrier borrows local state while holding the slot. Each spawn gets a
fresh execution context and an independent coroutine identity.
The slot may retain a small private Lua stack after a successful empty return.
Publishing the thread, invoking opaque native code, or running a debug hook
precludes reuse. The collector sees a continuous root from admission through
retirement and while cached. Other carriers can steal queued work, while only
the slot owner can reuse its retired records.
Work submitted from a running processor starts on its queue. New tasks
submitted from outside the processors enter queues in round-robin order. All tasks
use the same dispatch rules regardless of who collects the result. A local
child or resource handoff can run ahead of older work, subject to a dispatch
count and a time limit. On one processor, the same limits apply when an
interrupted [native burst](native-worker-expansion.md) resumes ahead of
a fresh queue head to limit the number of live native resources.
The processor retains its peer rotation and dispatch
count when carriers change. Periodic peer turns prioritize queues whose owners
have stopped dispatching. An idle processor searches all peers and can steal
a batch.

### Channels and interruptible waits

Rendezvous channels and single-slot buffers use the object gate to
serialize writers. An owning call advances the userdata version on entry
and exit. A nested call borrows the existing write interval.

Channels with multiple buffer slots can transfer a scalar by claiming the
userdata's even version and making it odd. The transfer requires a free
object gate and no outstanding wait lease. It only changes a scalar slot,
the ring indices and the caller's stack. Publishing the next even version
releases the buffer. A failed probe leaves the message and stack untouched.
With more than two execution slots, a caller that encounters contention
reports the conflict for scheduling and retries with bounded exponential
backoff before taking ordinary object access. Smaller pools go directly
to ordinary admission after a failed probe.

An ordinary shared writer takes the object gate first, then claims the
same version on multi-slot userdata. This closes admission while it waits
for an in-flight scalar transfer to finish. A scanner can defer instead.
Transfers that need GC barriers, a wakeup or a wait use the object gate.
If a scalar probe already holds the odd version, it can claim a free gate
in one attempt and continue under both protections. It never waits for the
gate while holding the version. If another writer has taken the gate, the
probe publishes the next even version before trying ordinary admission.
A waiter sets the lease flag before releasing the gate. New operations
normally take the transport mutex while the lease is active.
A sender whose offer was accepted can retire under the mutex alone,
leaving the flag set. The next caller holding both the gate and the
mutex can clear it when the active call count reaches zero.
Close and finalization always take the mutex on a live channel.

A detached task that can withdraw in place can register the first wait
on an empty, unleased channel under the object gate alone. A receiver
joins the data FIFO. On a rendezvous channel, a scalar sender can arrive
first and wait for acceptance. It stores the offer in the channel's user
value, which stays visible to Lua while the sender is parked. If the
slot already contains a collectable value, the sender uses the ordinary
write barrier and wait path.

The channel retains a direct reference to the detached task while it
has the only wait. The matching peer claims the task's atomic wait slot
before unlinking the waiter. It can then retire the sole lease without
taking the transport mutex. A sender writes a scalar into the
receiver's receipt. A receiver takes the current user value, including
any replacement made through the debug API, and clears the slot. Once
accepted, the delivery survives a subsequent close.

If a stop wins the claim, the peer takes the mutex before inspecting
waiter links. Any ordinary admission, including a second waiter on the
same side, clears the direct reference under the gate. From then on the
mutex protects the queue and clearing the lease requires both locks.
The direct reference is cleared before the task can reuse the slot for
another wait.

The VM verifies the channel metatable's self-referencing `__index` and
original `send` and `recv` methods before publishing it. A method lookup
can use those bindings directly while the receiver's metatable version
is stable and the table retains its direct-index flag. A write clears
the flag before changing the binding, even for a same-tag replacement.

If a resource wait receives a notification before its carrier saves the
context, the scheduler counts the wake as pending. Polls keep checking for
work during this interval. The carrier publishing the saved context adds
the task to its run queue and publishes the runnable count before clearing
the pending notification. It holds the queue lock through both updates so
another carrier cannot resume the task while its wake is still pending.

Scheduled channel senders and receivers wait in separate FIFO queues.
A sender can deliver a scalar to a waiting receiver.
A receiver taking the head of a full buffer can refill that slot from a
waiting sender. The runtime claims the peer's wait before committing the
transfer and wakes it after removing the wait. Values that require garbage
collection stay rooted through the ordinary channel operations.

A host running Lua can group short, detached continuations after their
scalar transfers commit. The task registry keeps each continuation rooted.
A group can hold up to 256 tasks. With multiple execution slots, the host
counts these wakes across VM polls. After 256 wakes it publishes groups of
up to 32 until a poll finds no pending wakes or the host probes a buffer
with multiple positions for a receive. Short bursts stay together and
sustained sends expose more work to other carriers. A full group goes
straight to the first waiter's home queue. VM polls, ordinary C calls,
stack handoffs and withdrawal also publish partial groups. Pinned tasks,
pending native admissions and tasks with large retained heaps keep their
usual routing.

A carrier can drain a group while others steal from it. A worker parking
in the group can pass its slot directly to the next eligible FIFO head.
The queue lock serializes selection with thieves. While holding it, the
worker can prefetch the following queued continuation's stack gate and
saved context without reserving that continuation. Direct handoffs count
toward the periodic peer check every 61 dispatches on a multislot scheduler.
Competing broadcasts, continuation turns, provider yields and native
returns go through ordinary selection.

The scheduler checks the backlog before recruiting another carrier.
When a poll splits a short burst, the next group can share the wake
of a group already at the head of the same queue if the combined queue
fits in 256 tasks. An active carrier draining a group can also cover
short bursts across queues while at most 256 tasks are runnable.
These checks apply when no native call is active.
The scheduler counts a carrier running the last task of a group even
when its queue is empty. If those carriers occupy all but one slot, the
host can keep publishing without waking a worker to compete for its CPU.
This deferral ends when a host gives workers a turn. With three or more
carriers draining groups, or only one slot left during a host turn, the
backlog allowed per carrier grows with the number of active drainers,
up to 256 tasks.
On multiple slots, one regular carrier can briefly poll for the next
group after draining a short burst. It releases the slot first and checks for
work again after clearing the polling flag. The first publication of a
short group can rely on that check. A carrier entering native code or
reaching a second poll in the same turn stops counting as a short-task
worker and wakes eligible carriers for outstanding work. The first poll
alone can fall immediately after resumption.

With one execution slot, the host also publishes the group before a
longer or pinned peer enters the queue. An isolated wake uses ordinary
carrier notification. When a group already heads the queue and no native
call is active, an appended group shares the pending wake.

A host with multiple pending wakes can give workers a turn before it
waits on an empty channel buffer with multiple positions and no waiters.
After at least 32 wakes on multiple slots, the first receive can also give
workers a turn when the buffer is less than half full. The host counts
wakes across partial publications and uses the ordinary bounded retry
when a writer holds the channel. It releases channel access and keeps
the channel rooted. If fewer than two wakes remain private, the host
registers for notification and checks that published work is still queued
before waiting. When preparing to sleep on a sustained burst, it also
checks the published backlog even if a partial group remains private.
With multiple slots and more than 256 runnable tasks it requests another
eligible carrier. Leaving managed execution publishes any remaining group.
Workers can then fill the buffer without a host wait lease.
Only one host per VM can take
this turn. For short groups on multiple slots the host polls briefly
before sleeping. A carrier can notify it directly during polling or
signal under the world mutex once it starts sleeping. A world notification
or a 500 microsecond timeout also ends the sleep. The host reacquires the
channel and checks for finalization, data or close before entering the
ordinary wait path. Worker code always runs on scheduler carriers.

A detached task publishes an interruptible wait in an atomic slot under
the resource mutex or exclusive channel admission. A peer can claim it with one
compare-and-exchange before transferring a value. A normal wake lets
the task withdraw its own record.

A stop request takes the world and task group locks, closes the slot for
the rest of the task's lifetime and takes ownership of any wait still in
it. This happens before the stop flag is set. If a peer already claimed
the record, delivery completes. Otherwise the task waits for any stop
observers to release the record before leaving the wait. Cleanup waits
use the task group lock and can continue during scheduler shutdown.
A wait on the world mutex itself already excludes stop requests.

Repeated conflicts on the same channel or table cell give the contending
tasks a temporary preference for the same carrier. This leaves other
slots available to unrelated work. Native calls and pinned tasks retain
their carrier constraints.

Detached task roots are grouped by admitting processor within each VM.
A task keeps that group across steals and resumptions. Collection and shutdown
take the world mutex followed by all groups in index order for a complete scan.

### Native calls and slot handoff

The managed slot count is fixed at startup. The OS worker pool grows when
native admission needs capacity, up to the configured worker limit.
Native admission is bounded separately from managed slots. The runtime
publishes the arguments and roots of an eligible C call before releasing
managed capacity. A loop passing one integer publishes its type and, when
it fits, its value directly. The traced stack holds the full integer in
either case. Another carrier can then run Lua in that slot while the
original carrier remains in C. Lua API reentry uses a bounded stack claim or
reacquires managed ownership according to the operation. Explicit pins keep a
native resource's create, use, and close operations on the same carrier.

Ordinary and prepared detached C frames share the stack withdrawal and
return protocol. A prepared frame passes its validated slot offer to that
protocol. Withdrawal settles allocation debt before releasing the stack.
On return, an unmanaged carrier can claim an idle gate directly and
checks the storage epoch and collector requests before resuming execution.

For native calls, the stack gate can publish up to eight argument
observations. The publisher reads userdata payload addresses and string
bytes and lengths from the live arguments. The value accessors check
positive argument slots directly. On x86-64 Linux, AArch64 Linux and
Apple Silicon, the frame state can hold a tagged observation of the top
value. One acquire load supplies the tag and any inline payload. A stack
copy publishes only the type, so reading a userdata address still requires
the stack. Frame depths and storage claims cannot supply a value. For
either of the two top-relative positions, accessors recheck the marker
after reading any separate result word.
For a positive argument index,
`luaL_checklstring` can read an observed string directly. The address must
fit in 48 bits and the length in 10 bits. Other cases fall back to
`lua_tolstring`, which can convert numbers. The auxiliary library reports
a type error if conversion fails. A stack owner retires the observations
before replacing an argument. The original stack slots keep the objects alive.

In compiled loops, the x86-64, AArch64 and ARMhf emitters select a
fixed call path when the loop needs only a stack claim and the
bytecode passes a fixed list of zero to two arguments and requests
one result. Loops that borrow table storage keep a single result
handler across call sites.
Table `__index` calls resume with a shared storage ticket. In bounded
loops where only field and captured-name reads can touch table storage,
ordinary C calls and userdata `__index` calls can resume under the
carrier's stack claim. Outside tracing, a field read can use that claim
when the calling stack owns the table, its layout is stable and its hash
is inside the table allocation. The loop checks the current node address
on each read and copies only present values. A miss, a shared table or
separate storage requires a storage ticket. The carrier upgrades its claim
in place. If storage admission is closed, the loop exits at the pending
instruction without repeating a completed callback.
A userdata lookup passes exactly two arguments, the receiver and key.
On direct return the carrier clears those two observations without
checking for more. A nested call clears its own observations, including
on error.

The fixed path checks the current callee, poll budget and hooks each
time. A light C function gets a normal C frame with its arguments on the
stack. Other callees use the general result dispatcher. On a direct
return the carrier clears both argument observations, takes the
first result or supplies `nil` for an empty return, and clears discarded
registers. A nested call retires its own observations before restoring
the outer frame.

When the next call consumes all results, the general dispatcher can
also move a single returned value directly. Zero or multiple results
keep their actual count.

When C calls Lua with one argument and one result, the native carrier
can check for a bounded integer return before reclaiming a scheduler
slot. For unprotected calls, `lua_callk` makes this check directly.
A miss enters general dispatch without repeating the check.
A detached task can try this on its first unprotected call.
For a protected call the task first needs a successful scalar return.
A host callback needs a previous eligible integer return in either mode.
Calls with a continuation or message handler use ordinary admission.

The hint only selects the check. The carrier claims the stack and verifies
the current Lua closure, integer argument, protection boundary and stack
limits. Only a validated affine expression (including the argument itself)
can commit a result here. It cannot throw or yield, and its instructions
count against the poll budget. A pending stop, active hook, policy or
insufficient budget rules out this path. On a miss, the original arguments
and protection mode remain intact, so a metamethod error still reaches
the calling `lua_pcall`.

A native provider can also reenter a compiled Lua callback through
`lua_call` or `lua_pcall` without a continuation or message handler.
The prototype has one entry for bounded callbacks, including read-only
bodies that load fields and perform numeric arithmetic. The carrier
checks the actual callee on each entry. It holds a stack claim and
also needs a storage ticket for table reads. Recursive bodies require
managed frames and stay separate. Functions with a validated affine
integer plan keep the scalar executor. It checks the argument type and
uses ordinary Lua arithmetic for other numbers.

The bounded part cannot throw. If a guard
fails, the VM installs the frame at the first unfinished instruction.
For a protected call it establishes recovery back to the original C
caller before running that instruction. Earlier writes to captured
variables happen exactly once.

The native entry protocol preserves stack bounds and protected error handling.
Registered foreign calls enter through their own callback scope. Revocation
closes admission, and entered calls retain their context until they unwind.
Successful native stack discovery carries back to the provider's original
stack context. Each invocation keeps its own overflow recovery state.

Protected calls save the active chain of collector frames from the
current native stack context. For a managed task the chain belongs to
its execution and follows it across worker handoffs. An unmanaged
callback uses its host thread's chain, even when it installs a separate
native stack context. On return or error the runtime restores the
enclosing collector frame before handling scheduler cleanup. A nested
collection that fails therefore leaves the outer collection active.

The protected outer entry can prepare a reusable C frame with the registered
function already on top. The provider starts marshalling on its own thread.
Calls that need a call hook, a larger stack or a suspended API scope use
the ordinary C call path. Nested returns unwind one native level at a time.
Only the outermost return clears the stack's preferred native thread.

On withdrawal into C, the runtime publishes the arguments and can encode
the managed slot in the registered stack's gate. Reentry can atomically
claim the stack and slot together. A competing native return, worker or
collector can claim the slot by clearing its code in the gate. Workers
check provider offers before sleeping, even on a single slot. The provider
keeps its callback admission and stack lease throughout. The slot identifies
the leased Lua thread so recall never needs to inspect a foreign C stack.
The final unlock returns capacity and the provider waits for any outstanding
recall to finish before releasing the lease.

After reclaiming the stack and slot, the caller joins outstanding stack
readers and checks the collector control word. It can reuse its current
participation record when the storage epoch is unchanged and no collector
work or request requires attention. Otherwise it enters through the
ordinary collector admission path.

When a registered provider makes a non-yieldable Lua call, the runtime
sets up the Lua frame and its arguments under managed admission. A
verified read can finish in that frame before interpreter dispatch.
The provider keeps its slot and cancellation scope. The reader samples
the current arguments and shared values on each call. If a lookup needs
a metamethod, a hook is due or a poll is pending, the interpreter starts
at the first instruction with the same arguments.

On a protected host call, the VM checks the callee and its arguments
before reserving scratch registers for a read. A Lua closure without
an eligible read, field access or scalar plan goes straight to managed
admission. The caller joins the usual stack queue and collector protocol
and reloads the function from the stack after entry.

For a small function with one parameter, the VM can fold a remainder
comparison that returns the original argument on one branch. The divisor
must be a constant power of two from 2 through 32768. On integer inputs,
masking the low bits gives Lua's remainder even for negative values.
The direct return charges the remainder, comparison and return against
the poll budget. The other branch resumes ordinary execution with the
original arguments. Noninteger operands retain the usual arithmetic
and metamethod behavior.

Inside C, a raw integer read of a private table can use a short stack
claim for an ordinary array slot or a small hash. The claim excludes
trace arming and marking. If the read pushes full userdata, the gate
can publish its payload address for a subsequent `lua_touserdata` query.
On Linux x86-64, Linux AArch64 and Apple Silicon, the native carrier
can publish the type and a fitting address in the same word that releases
the claim. Narrow gates and ordinary stack claims use the separate result
slots and recheck the marker on read. Both paths replace the observation
at `-1` and invalidate the old one at `-2`.
After a handoff, the next host thread reads the shifted value at `-2`
from the stack. The stack roots the userdata. The published address
does not keep an abandoned coroutine alive.

Changing layouts and larger hash searches use managed
access. Integer [registry references](#registry-references-and-binding-caches)
have their own shared read path.

A C method reached through `__index` can create another table, bind a
named metatable and store a field on the receiver. The metatable can
change between calls. Each bounded operation checks the current stack
and [private table](#allocation-and-garbage-collection) independently.
If a check fails, the API enters managed execution for that operation.

Compiled loops publish the callback frame and release their stack claim
before entering native code. A push takes the usual bounded stack claim.
The claim retires any top-relative observation before the top changes.
A competing owner joins an active claim before borrowing the stack.

### Callback admission and revocation

Each registration retains a first coroutine and records its owning VM.
The scheduler checks that identity on the registration so a provider
does not read the stack header another provider is updating. Higher
limits allow concurrent outer calls on additional stacks. A provider tries
its last stack first, using a non-reused registration identifier to reject
stale hints. An atomic lease grants exclusive use through task cleanup.
A recursive call finds the stack owned by its current execution and
shares the lease.

If no stack is free, the provider reserves growth against the entry limit
before scheduler admission. A private builder stack and its FIFO stack gate
protect initialization without borrowing any host's active stack. Failed
growth returns its reservation. At capacity, repeated scans of lease
generations detect exchanges during the scan. A full registration returns
`BUSY`. Revocation closes growth and new leases.

The SDK protects the registration before reading its scheduler or probing
for a lease. Each call increments one of 16 counters spaced 64 bytes apart
and decrements that same counter after its last access. A thread-local
index distributes writes across providers. Sharing a counter is safe and
does not limit concurrency. After [provider acknowledgment](embedding-policy.md),
free checks all counters, unpublished reservations and active leases before
dropping the registration's GC roots.

One atomic word records whether the scheduler accepts callbacks and how many
outer entries it has admitted. Nested calls retain the outer task. Each
registration distributes its stacks across consecutive preferred slots for
the initial probe. Callback roots use the corresponding task shard even
if execution moves to another slot.
Shutdown and collection lock all shards in order to see every active root.

### Completion notifications

The scheduler coalesces notifications through an `eventfd` on Linux and
a nonblocking pipe on macOS. A worker publishes the task outcome before
checking the pending bit. The first worker to set the bit writes the
descriptor. The host drains the descriptor, clears the bit and then
[polls all outstanding tasks](embedding-policy.md#task-completion-and-event-loops).

The completion flag and pending bit use sequentially consistent atomics.
If a worker observes the old pending bit during the drain, its completion
store precedes the reset and the subsequent task poll. If the poll still
sees a pending task, that task's later completion must set the bit or
share a new notification. Clearing the bit before reading could consume
the new notification while leaving the bit set.

## Allocation and garbage collection

Owner-local caches allocate from pages and batch remote returns. A page
stores the first and last block offsets, count and notification bit in
one atomic word. The owner can detach the list and splice it into its free
list without traversing it. The first return that claims the notification
stays outside that count and pins the page until the owner takes the notice.
The public allocator accounts for the backing storage, including pooled
pages.

When the first payload offset and the slot stride are multiples of 64
bytes, the built-in allocator tries to align new shared pages to 64 bytes.
This keeps adjacent records on separate cache lines on machines with
64-byte lines. Ordinary allocation remains the fallback. Custom allocators
keep their existing alignment contract.

The collector scans page marks for small tables in groups of eight.
When every slot in a group uses its own header for marking, the worker
skips the page mark update and checks each slot directly. The slot
check still excludes unpublished objects and births during this sweep.

A sweep worker checks whether a dead table still holds its array and hash
in the original allocation. This includes the first array cell reserved
elsewhere on the page for a bare table. On dedicated bare table pages,
both the whole-page and individual slot scans use the slot index to
locate that cell directly. An empty table or one still using just that
cell needs only the original allocation charge. If either part has moved, the
worker accounts for the original allocation and checks the current buffers
separately. It can free pooled buffers directly. Buffers that require the
host allocator go through deferred reclamation.

The worker can release a full, unowned page after checking every slot.
On a partially live page it batches dead table headers with other reclaimed
slots. Userdata carry their mark directly in the object header. The
worker reads it once to check age and liveness, then batches a dead
object with the charge for its payload and actual number of user values,
including zero. Live young userdata follow the ordinary aging rules.

The main thread owns a page directory. Other coroutines use the current
execution slot's cache or borrow the VM's host cache when available. They
allocate a private directory on the first pooled allocation that needs one.
Probing a cache or returning storage never creates a directory.

A bounded stack ticket gives access to the stack's private directory
or its current host loan. A long string can use an enrolled page there
when no task-private slot is available. Only a managed owner can select
a slot cache through the gate. While a bounded operation is still
running, the gate can already name the next thread waiting for it.

The allocating stack initializes a new object's mark before publishing
its slot or list link. The initial mark needs only an atomic store.
Updates to a published mark still synchronize with collector activity.

For a small table outside a scheduled task, the VM can take a free
slot directly from an enrolled page in the current allocation cache.
This uses the same reservation and publication steps as a bounded
host allocation. The stack charges the bytes and records the new table
in its nursery. The page stays enrolled and receives the next sweep
epoch. A managed stack also joins a publisher list. A cache miss or a
failed attempt to join the list returns to the ordinary allocator.
Task coroutines retain their private nursery allocation path. VM
initialization and collector-owned allocations use the ordinary allocator.

An eligible host coroutine can borrow the VM's allocation and string caches
again while preparing tables or userdata for another call. Each completed
resume returns the loan. A yield releases the allocation pages and leaves
the string cache with the suspended stack. Overlapping borrowers use private
storage when the VM cache is busy. When an unscheduled inline host
coroutine completes a managed resume successfully using private pages,
it relinquishes those pages at the outer return. The allocator can then
offer the free slots to other stacks while the host still holds the
results. A yield or error leaves the private pages with the coroutine.

For a native table created without capacity hints, the host cache or
task nursery reserves inline space and leaves the table empty. The first
eligible private store chooses the layout. A positive integer that fits
the initial array selects two array slots and one hash slot on a host
stack, or six array slots in a task. A short string or another integer
selects two hash slots. A nil store leaves the choice open. Explicit
capacity hints still determine the initial layout.

The stack claim protects raw integer reads and writes in a private
array or a flat hash of at most sixteen nodes. A task retains collectable
values before insertion. When a private host hash outgrows its initial
slots without an array resize, it reserves at least eight slots.

The host can grow a full inline hash under the stack claim while keeping
an existing array in place. The incoming key and all keys in the hash
must be interned short strings or integers outside the array range.
The borrower takes a block from its current allocation page and charges it
to the host loan. It rebuilds the hash in that block before publishing
the new layout. The old inline storage stays with the table. A refill,
pending collection work, a borrowed layout, a shared table or any other
resize takes the managed path.

During flat hash growth, only integer keys need to be checked against
the resized array. Other live entries move directly into the new hash,
using the ordinary collision rules. The first node stores the capacity
and backing flags. Other nodes use the same two bytes to retain the low
16 hash bits of an interned string key. When relocating an entry or
resizing a flat hash or an individual partition, these bits identify the
key's main position in a destination with up to 65,536 slots. A key in
the first node or a larger destination requires the full hash from the
string. Lookups and partition selection still use the full hash.

An insertion can split a private hash into partitions when its integer
entries fit the compact representation. The table still belongs to the
creating coroutine. Later writes can place references in ordinary hash
nodes, wide integer slots or array blocks. When the table becomes shared,
the runtime visits all three locations to promote its children.

When a hash splits, the runtime samples integer keys in each
range. If the keys share low bits, it can omit those bits and index
the remaining positions directly. For leaves of at most 256 slots it
allows up to 16 slots per sampled key across the ranges. Larger leaves
allow eight. This gives concurrent writers room to start several small
ranges at once. A later key with a different suffix converts only the
affected leaf to ordinary probing.

A managed task inserting a new interned key into a private table checks
the receiver's nursery state once for the key and value. Retaining the
key can add an outgoing root without changing that state. The value
still goes through the nursery's reference checks, including tracking
young objects reachable from older tables. If the nursery cannot retain
both references, ordinary write barriers handle the committed insertion.

A host coroutine borrows the VM's allocation cache under its stack
gate. The lease follows the coroutine across OS threads. A bounded
stack claim can take an unused slot or a local return from a page
already known to the collector. For tables and userdata the allocator
charges the stack's byte counters and publishes the slot with its
final page and sweep flags in one release store. The claim protects
initialization through the stack push. A page miss or pending GC work
sends the caller through managed admission. Only that path can drain
remote returns or refill the page during allocation.

The host loan identifies the stack to the stopped collector. A bounded
allocation from an enrolled host page therefore needs no separate
publisher entry. At a stop or before the stack returns its loan, the
VM settles that stack's unlisted charges and drops the nursery links for
tables under construction. An idle borrower with neither charges nor
construction links needs no action at a stop. A listed borrower
publishes with its shard.
The collector never follows the borrower's stack-pair link here. A
two-stack operation can still be reserving gates before admission, and
its owner settles both stacks on withdrawal. The objects remain visible
through their pages.
During reclamation the cache address reserves the loan without naming
a stack.

For small blocks the host cache remembers demand separately for each size
class. If no reusable page is available, the minimum refill request starts
at 1 KiB and doubles on each backing request. A full page can already
request twice its own size. Reusing a partially filled page leaves the
minimum unchanged. Reaching the configured page target or failing to
allocate a larger page resets the minimum for that class. On failure the
allocator retries with room for at least two blocks. An explicit full
collection resets the demand history for all host classes.

For userdata, the API checks the combined header and payload size before
claiming a slot. The bounded path accepts zero or one user value. Both
paths initialize every user value to nil. With no user values, the payload
starts where the larger header would store its sequence counter.

A task checks its nursery state and available space before allocating
userdata. An existing pool can use that check directly. Preparing a
missing pool can park the task, so the allocator rechecks admission
after setup and before taking a slot.

A task can retain a coroutine in a private userdata's single user value
through its root directory. A full nursery scan retains that reference
and the metatable until the finalizer has run. Other collectable user
values or a full directory cause the task to publish the cohort.

A coroutine driven directly by a host can also use a private nursery
when it has no host cache loan. The first eligible userdata allocation
under managed ownership requests the nursery. An explicit minor step
can also request one when the coroutine has accumulated at least 32
tables on its construction list. The VM checks that count before the
minor collection clears the list and opens the nursery only after the
step succeeds. Existing objects stay in the shared heap. New private
tables can then be reclaimed locally. A later zero-byte step can skip
shared collection when there are no shared young objects, remembered
edges or active cycles to finish.

If nursery allocation fails, the shared allocator remains available.
The collector tracks these coroutines separately from scheduled tasks,
so a nursery adds no scheduler admission or cancellation state.
A normal return can reclaim unreachable objects and run their finalizers
locally. Yield, error and escape transfer live storage to the shared heap.
Registration ends before the host regains control, even on a yield.

Up to 32 consecutive private userdata finalizers implemented as ordinary
light C functions can share one protected call and one native admission.
Between calls the drain acquires a storage ticket, checks the live stack
and reads the next object's current `__gc` binding. It resets the C frame
with that object as its sole argument and releases the ticket before
invoking the method. Finalizers remain non-yieldable.

The drain returns through normal call completion when a frame needs
cleanup, another task is waiting to reenter Lua, hooks or policy require
separate dispatch, or the next method cannot be validated. The next
object stays queued in finalization order. An error unwinds the current
call and emits the usual warning. The drain can then resume with the
remaining objects.

When a task holds finalizers and pushes a long string immediately after
a shared Lua closure, a managed refill can allocate the string directly
on the shared heap. Saving that argument in a shared capture then leaves
the task's native resources eligible for local collection. A weak cache
can return the same immutable bytes until the next sweep. Only a fresh
argument consumed without any surviving reference by a bounded callback
can provide writable storage for another string.

A stack with a pending object list or table retirement batch joins a
publisher list. The stack gate serializes producers on that stack.
Each producer prepares its own link and atomically prepends it to a
shard. A bounded caller makes one attempt and falls back to managed
admission on contention. A managed caller retries with the new head.
The stopped collector takes each list after joining the producers.

Removing one stack before the next collection takes the shard mutex.
Other stacks can still prepend during removal. If the stack has no
known predecessor, removal first tries to replace the head atomically.
On a mismatch the remover follows the observed chain, recording
predecessors for subsequent removals. New producers leave that chain
intact and never dereference a sampled head.

While a stack claim excludes tracing and nursery publication, a host
coroutine or active callback can fill a small private table in its nursery
without recording each field in the collector's write barrier. The receiver
must still be new, have a stable layout and belong to that stack. Native
writes carry the key type through to the store. Short field names use
the same hash probe as private Lua writes. Integer keys outside the array
use the integer hash path. `lua_setfield` checks the shared metatable for
`__newindex` before using the raw store. The first named metatable
binding checks for `__gc`. A task with a private heap retains its key and
value references separately before committing a write.

A private heap remembers the last shared metatable that registered a
userdata finalizer, provided the metatable has no metatable of its own.
The root directory keeps that table alive. Clearing or pruning the
directory discards the hint. A native carrier can reuse the decision
after validating the registry binding and the metatable layout. Each
registration still takes its own global order number and checks the
layout again before changing the receiver. An edit to `__gc` changes the
layout, so the next binding reads the method under a storage ticket.

An incoming reference from outside a stack's construction nursery pins
the target table. The stack records that a pin occurred until it publishes
the batch. If a host cache borrower has such a pin when a minor collection
is due, the VM lets the young collector trace the graph and sweep the
pages. This avoids repeated local scans that reclaim only tables and
postpone processing other young objects and weak references. A subsequent
batch without pins can use local collection again.

A host can retire a batch when a protected call or first resume finishes
under the stack ticket while the stack still owns the VM's host allocation
pages. In generational minor mode the VM checks batches of 8 to 64 objects
on the first loan, which ends at return. A reused stack can accumulate
objects across calls and checks batches of 32 to 64 in either collector,
including the incremental phase of a generational major collection.
Both paths require automatic GC and skip active marking.
During sweep, every slot must carry the current sweep's birth stamp. These
returns share the collector's limit of 16 nursery scans per cycle so further
allocations continue to pay for sweep work.

Once local retirement starts during an incremental sweep, the pacer counts
bytes reclaimed from the original heap snapshot when measuring allocation
progress. This keeps those returns from cancelling the next sweep assist.
The heap pressure check still uses net occupancy.

On a first loan, bounded userdata allocations can join the construction
list once the stack has built three tables. This keeps small calls from
paying to link payloads they rarely reclaim. Earlier userdata stays
with the shared collector. On a reused loan, userdata can join as soon
as the list exists. The list uses the allocation prefixes that
already link the tables. A managed entry can create new references
outside the batch, so it leaves the whole mixed list to shared GC
before executing the operation. Shared publication also ends the batch.

Every object must be private to this stack and entirely contained in
a slot on a page the host still owns. Tables must belong to the current
construction epoch. Userdata must have no user values, metatable or
finalizer. Any pin, table or full userdata on the live stack, open
upvalue, pending close or outstanding root that could retain an object
rules out local retirement.

The VM checks the whole batch before returning any slot. On success it
clears stale stack registers, removes the slots from shared sweep and
returns them to their original pages. The returned bytes settle with
the call's allocation charges. Between collections, a fraction of local
turnover advances the next shared collection so weak references
and finalizers still make progress. On a failed check the VM drops the
construction links and leaves every slot to the shared collector.

The local scan budget for a table-only construction nursery covers flat
tables and records. If a private table has a partition directory, the
collector leaves the batch to shared GC. Otherwise, while bounding the
work, the collector locates the first table pinned by an incoming reference.
Only that table and later entries in the list need a second check for
pins. The collector also traces stack slots and task roots. It detaches
dead tables from shared sweep and clears unused stack slots before
releasing storage. Consecutive tables whose storage fits in their slots
return to the same allocation page as a batch. A change of page or a
table with separate backing ends the batch. Freeing separate backing can
let another thread run a shared collection.

Tables cache the absence of `__index`, `__newindex`, `__gc`, `__mode`,
`__len` and `__eq`. During VM initialization each of these interned names
receives the bit for its method. The lexer distinguishes these names from
reserved words, so they remain valid Lua identifiers. When the managed
private writer adds an interned short string key to a flat hash without
string ranges, it clears only the matching absence bit. For example,
adding `__name` preserves the known absence of `__gc` and `__newindex`.
The bounded native writer still clears all cached absences. After
publication, the host fast path for either method can use an absence
bit only after validating a stable, unsplit flat hash layout.

An admitted callback can allocate from its private page reserve under a
stack claim. Replenishing the reserve requires a managed slot. A detached
page of the same size class keeps its layout. The next owner clears the
allocation cursors and the marks covering previously used slots. When a
task can discard its nursery and all its objects occupy private pages,
the allocator retires the objects and their byte charges by page. Tables
with separate backing still release it before the page returns.
With the built-in allocator, full-sized private pages return to the
same bounded reserve as swept pages. A refill rebuilds the page before
use. Custom allocators receive discarded private pages directly.

With the built-in allocator, each managed slot can also keep one
unpooled block released by a private task. The block must span 64 to
128 KiB including its header and fit within the VM's existing 16 MiB
resident reserve. This lets successive tasks reuse a large array
without repeatedly returning its storage to the system allocator.
A raw allocation can take the block only on an exact size match.
The VM charges the new allocation normally and the caller initializes
the contents. Releasing another eligible size evicts the previous
block. Emergency collection, allocator replacement and slot teardown
drain the reserve. Custom allocators bypass this cache.

When a registered callback first needs a native string cache, its stack
gets the same capacity for named registry bindings as a host stack.
Ordinary coroutines retain a smaller cache. The address of a C name
selects a candidate. On a name collision a registry read can probe up to
three adjacent entries. Reuse requires matching the name's current bytes,
the registry binding, the table layout and the partition revision.

Empty pages of inline host coroutines enter the reuse pool after the
last block returns and the allocator unlinks the page. The collector
finds these coroutines through the object list. A refill can therefore
leave unused slots untouched. The allocator initializes each block header
when it reserves the slot and gives every new coroutine its own identity.

Ordinary coroutines with default-sized initial stacks use the same
fixed-width slab in scheduled and unscheduled execution. The state record
and initial stack occupy corresponding slots in two arrays and retire as
one allocation. The current allocation lease owns one active slab for
this size class, capped at 64 KiB plus alignment padding. Empty slabs leave
the directory through normal reclamation and return to the allocator.
Oversized initial stacks and coroutines using custom allocator callbacks
use separate backing. The lease serves the same role as the local span
owner in the [Go allocator](https://go.dev/src/runtime/malloc.go).

With the built-in allocator and multiple scheduler slots, a full-sized
page in the sweep directory can enter its size class's reserve even
when individual block returns empty it over several cycles. The allocator
removes the empty page from both directories before offering it to other
workers. With one slot or no scheduler, these gradual returns go back
to the allocator. Pages used only for raw storage stay outside this policy.

With a custom allocator the VM can retain up to two full-sized empty
pages in total between automatic cycles. A finishing task can return
private pages to that reserve after a full trace and sweep finish.
Local sweeps during task execution release trimmed pages directly.
Pages retired
by the full collection itself cannot refill the reserve. The reserve
remains charged to the allocator. Full collection, emergency collection,
allocator replacement and shutdown release it through the allocator
that provided it.

### Nursery lifetime and allocation charges

Each stack batches changes to total and shared heap bytes. Reaching
64 KiB in either direction on either counter flushes the batch. A
bounded allocation checks pressure against shared usage including the
stack's pending charges. A stopped collector flushes the outstanding
batches from the host loan and publisher lists before processing their
objects.

On entry to an opaque C function, a scheduled task can leave a bounded
batch in a separate atomic word on its stack. Trace arming can collect
that batch even while the provider stays in C. When the owner flushes
first, it accounts for collector work on the combined shared charges
in the local and atomic batches. When trace arming takes the atomic
batch first, those bytes are already in the starting heap snapshot.
Trace arming and stack removal skip empty batches. If the atomic word
is nonzero, they claim the batch with an exchange so that only one
participant charges the bytes.

A bounded stack operation can allocate shared storage without entering
managed execution. It records those charges in the same atomic batch.
This covers host coroutine stacks, tables, userdata and long strings.
Before taking the heap snapshot, the collector waits for outstanding
stack tickets and collects the batch even if the host stays in C.
A field call that finishes under a ticket charges its gross allocation
to the assist budget and publishes the net heap change after local returns.
The loan return then sees an empty batch. A managed owner uses an atomic
exchange because the collector can take the batch first.

String pushes, table and userdata creation, and named metatable binding
keep their full locking paths in separate functions. This keeps the code
for bounded operations compact. When a claim fails or the operation needs
more work, the caller releases any temporary claim before the helper takes
the normal Lua lock. The helper owns stack updates and any required GC
check until it releases that lock.

The task root owns the private allocation nursery across suspension and
resumption, including its accounting, incremental trace, remembered list
and root index. The coroutine retains the root directory for shared
tracing. A task closes its nursery before running cleanup that can reenter
Lua. A later admission of the same coroutine starts with a new nursery.

The shared collector follows the task's outgoing root directory for
references from private tables. When a table grows, the owner checks
whether the directory still covers the table before tracing each resize
image. Allocating backing storage can transfer the nursery between these
checks. Compiled numeric field reads from records in a task array also
rely on that directory. After transfer, the ordinary read barrier and
resize scans apply again.

The first private allocation normally starts a 128 KiB interval. A host
nursery opened by a minor step starts with the default GC step size
(200 table headers). This bounds initial growth across concurrent host
resumes.

After an ordinary full nursery scan, the collector can trace all
survivors again at the next allocation threshold. It does this when
at most 256 KiB survives, or when less than 512 KiB survives and the
scan reclaimed at least half the charged bytes. While at most 32 KiB
is promoted, the next interval normally stays at 128 KiB. For a
nursery that started at 128 KiB, the collector checks how much page
storage remains after trimming. If more than 128 KiB of pages remain
for at most 16 KiB of survivors, the collector allows 64 KiB of new
allocations before scanning again. This lets the task reuse partially
occupied pages sooner. An empty nursery restarts at its initial
interval. A host using the smaller initial interval keeps it while
the survivors fit in that interval. Larger promoted sets
eligible for a retrace get 512 KiB of new allocation. This gives
temporary batches time to become unreachable and limits how long
prior batches can remain in the older generation. Larger live sets
retain the separate young collection budget.
Root pressure can trigger an earlier scan.

Publishing a task object to another owner transfers the nursery pages
without moving the objects. The nursery stays closed until a Lua poll
can reopen it. When Lua publishes at least 128 KiB of charged nursery
storage outside a native call, the VM requests a poll at the next
instruction. This lets the next graph's root and its children start in
the same private nursery. Otherwise a root allocated while the nursery
is closed can force repeated transfers as the task adds new children.
Smaller publications wait for the usual poll so frequent escapes share
its cost.

Private collection and task completion advance the shared collector so
weak references and finalizers can progress even with little shared
allocation. Each scheduler slot accumulates a charge for private turnover.
Userdata retained for finalization stays young until the next scan and
counts toward live storage throughout. Its allocation contributes to
turnover once. Later scans can still charge its reclamation. The collector
checks reachability again after finalizers have had a chance to resurrect it.
At each work quantum the slot contributes only the increase over the
largest adjusted charge already reported in this collection cycle.
An execution without a slot contributes its charge directly.

A serial initialization can leave the collector with a short interval
when many slots subsequently begin allocating. Each slot counts once
when it first reports a full quantum in the cycle. At the default or
longer interval, private turnover gets the same minimum window as a
collection observing that many mutators, capped at the live heap size.
Only the difference above the existing growth allowance is deducted
from each slot's cumulative charge. This cannot refund earlier charges
or postpone an already due collection. Shared
allocation, explicit steps and the hard heap threshold keep their own
accounting. A scheduled callback stack also polls marking or sweeping
every 1,024 outer provider calls, including when the provider never
executes Lua bytecode.

### Interned strings

Each VM embeds the empty string and all 256 one-byte strings. Each uses
the common string header, with its bytes in the space used for a long
string's content pointer. Inline long strings keep their hash seed
immediately before the bytes. Only external strings with a release
callback carry the callback and its context.

The weak native string cache defaults to 32 rows of two entries each.
For C strings, the cache multiplies the low 32 bits of the buffer address
by a golden ratio constant and scales the 32-bit result to the row count.
This uses the high bits of the product even for aligned buffers.
For short strings with an explicit length, the cache selects a row from
the length and sampled bytes. Both paths verify the full contents.
When a short C string first fills an empty row, the cache remembers it
as a candidate for other empty rows. A reader checks the cache epoch
and compares C strings through the terminating zero. Only a miss needs
a separate length scan.
A hit fills the new row. Long strings and strings with embedded zeros cannot become
candidates. Changing the contents of a fixed buffer leaves the candidate
alone.

Outside marking, the preferred native carrier can use a stack claim to
check both entries in a C string's address row, newest first. The cache
epoch must be current. Both comparisons share the same 1,024-byte
length budget. An entry that exceeds the remaining budget is skipped.
A match requires the whole C string. An embedded zero ends the input
even if the cache holds a longer binary key with the same prefix.

`lua_pushstring` can root a matching short or long string on the stack
before releasing the claim if its length is within the native work
limit. A private `lua_setfield` checks the cached name before looking
up the receiver. It needs an interned name and a table without a
metatable. When the maximum combined length of the row's interned names
fits in the budget, the caller can skip measuring each candidate while
still comparing its full contents. The claim covers the store and stack pop.
On a miss, both operations release the claim with the stack unchanged.
They can then use one storage ticket for the cache and intern table
before falling back to the managed API.

When a private task table takes an interned key, the writer checks the
first bucket of the nursery root directory. An exact match retains the
name across stores to different tables. A collision, a missing entry
or an active local trace requires the full root lookup. The writer
handles the value's reference independently, even on a key hit.

For a length-delimited `lua_pushlstring`, a stack claim
alone can serve a cache hit. On a miss outside marking, the caller can
upgrade to a storage ticket and probe up to eight entries in the intern
table, including after cache expiry. A match checks the hash, length and
all bytes, including embedded zeros. During sweep
it first tries to claim the bucket used by retirement and
revives a matching dead string before releasing the bucket. A push roots
the result on the stack before releasing the ticket. A private field
write keeps the ticket through the store and accepts only an interned
name. A C `__index` callback can pass its key back to `lua_setfield`.
Before probing the cache under a storage ticket, the runtime checks
whether the second stack slot still holds a short string with that exact
byte address and no embedded zero. If so, the frame already roots the
complete name. Otherwise the normal C string lookup uses the bytes up
to the first zero. If the lookup or private store fails, the ordinary API path
resolves the name and performs any required metamethod call.

Each string shard holds its bucket count alongside the current index
pointer. A probe computes its offset from that count and checks it against
the retained index before reading the bucket. Resizing publishes the new
index first. A mismatch sends readers and insertions through the ordinary
path and defers sweep retirement for a retry. A bucket owner can reserve a
local slot only from a page already enrolled for sweeping. Page refills and
enrollment take place outside the bucket claim.

### Collector pacing and sweep

The VM counts shared, task-private and retired bytes separately. The
collector compares shared usage with the pacing thresholds. Private
turnover can bring the next step forward as described above. Each stack
batches changes to total and shared bytes. Their difference gives the
change in private bytes, so publishing a batch of shared allocations
updates just one global counter.

The host cache and the task table cache both count unpublished shared
bytes on the stack, including any batch held across native calls.
Outside sweep, creating a host coroutine, table, userdata or shared
long string falls back to managed execution when usage reaches the
next step threshold. Reusing an existing string needs no allocation.
A task creating a table can still use its cache if a step is already
pending. Reaching the hard limit forces both paths back to managed
execution. During sweep, the VM checks whether the allocator owes
sweep work instead.

Promotion moves a charge from private to shared storage. Retirement
moves it from shared to retired storage. Neither changes the total,
which falls when the VM frees the storage. The GC profiler samples
shared and private bytes for its live memory peak. A running sample
can straddle a transfer between counters.

For `LUA_GCCOUNT` and `LUA_GCCOUNTB`, the VM stops the world and publishes
local batches before summing all three counters. Each API call takes its own
snapshot, so a concurrent allocation can change the total between calls.

During both young and major sweeps, a worker's page claim keeps the mark
stamp stable. The slot scan uses that stamp throughout the batch and checks
age and colour together after checking publication and the birth flags.
On shared pages, a task releases private ownership of an object before
publishing its slot. When a task transfers a whole page, it releases
private ownership before enrolling the page for sweeping. The worker
can therefore test the mark without looking up the task owner again.
Only bare table pages carry packed marks. The worker knows the type and
original allocation size of each published slot on those pages. It still
checks for separate array or hash storage before returning a dead table.
When a new allocation during sweep has already scheduled a full page
for the next epoch, the worker goes directly to the slot scan. Otherwise
it can check whether the entire page is dead and release it at once.
Both paths check each block's birth flags even if the page epoch changes
during publication. The whole-page check reads each object's mark once. In a
young sweep, an old object keeps the page live even if its minor mark
differs from the current stamp. The worker checks leading userdata
slots directly against the age and minor stamp, counting each payload
and its user values at their actual size. The first other object
resumes ordinary validation. No storage is released until the entire
page passes.
In a major sweep, a published slot with the current stamp and no birth
flags counts as live. The worker can skip its outgoing references and
leave its age unchanged. These survivors need no update to the page's
young epoch. Before minor collections resume, the collector visits every
enrolled page to age survivors. A lookup can still revive a short string, so the
worker rechecks the string under its intern bucket lock before reusing
the slot. A busy bucket defers reclamation until a later sweep attempt.

The collector uses concurrent mark-and-sweep in incremental and generational
modes. Pointer barriers publish gray objects to tracing queues. Bounded
marking and sweeping slices can run alongside application workers, with
allocation assists when pressure requires them. Safepoint handshakes
coordinate root snapshots, phase changes, weak processing, and safe
reclamation. Full and emergency collections drain outstanding collector work.

On schedulers with multiple slots, each slot has a private collector
thread for idle marking and sweeping. It participates in root snapshots
and uses the usual stack gate. These helpers never execute Lua or run
finalizers, so they need no Lua value stack. Builds with custom thread
lifecycle hooks still create a normal stack for each helper. The worker's
native stack is unchanged.

For a major sweep, a host outside the scheduler can take bounded
slices without waking idle workers. This applies when the collector
has seen at most one active mutator at a time during its stops. The
host still pays for sweeping as it allocates. A scheduled execution,
a request to finish the sweep, or evidence of parallel mutators lets
idle workers join. Once admitted, helpers can keep taking ordinary
ranges until those ranges run out or the host stops collection.
Restarting collection makes remaining ranges available again. A
single-slot scheduler already excludes helpers, so the collector skips
the execution check there. Young sweeps retain their usual parallelism.

When the collector has observed one active mutator and no local nursery
scans have spent the cycle's quota, a sole young-sweep worker can split
a page with more than three batches of slots. It normally takes half a
page. For pages larger than six batches it takes a third if the pacer's
extra sweep allowance is nonzero and fits below the hard heap limit.
When the pacer predicts a late minor sweep, pages larger than six
batches remain eligible for splitting even after local nursery scans.
This includes full pages already scheduled for the next epoch by a birth.
At the hard limit it finishes the page. Pages eligible for whole-page
reclamation stay intact.

Each split falls between packed mark words. The page stays pinned until
the last range finishes. The next worker resumes at the first unvisited
slot before advancing the page cursor. It checks pressure again and can
finish the remaining slots in one pass if another worker is active.
Every range respects the birth flags of allocations made during sweeping.

A bounded sweep slice counts the slots it scans, including unused ones.
The last range also accounts for page metadata and padding, so the total
is exactly the page size. For linked objects the slice counts the headers.
Workers publish this progress together with their batches. A driver
finishes the batch it claimed and checks the shared total before taking
another. This lets concurrent workers satisfy the same slice budget.
Only the driver's own object work pays down its local allocation debt.
The estimate used to schedule future cycles also uses object work, so
sparse pages do not inflate it.

During a young sweep, a worker registers as a reader of table storage
before measuring the first live table it promotes. It keeps that protection
until the batch ends. If a layout changes, the worker retries the table in
a later batch under fresh protection. A batch that only recycles detached
stacks never borrows table buffers, so it leaves private table writers free
to reclaim replaced buffers immediately when no other reader is active.

After a normal full collection, the collector can shrink idle coroutine
stacks. It reserves each stack before dropping the world mutex. The
cursor for the next stack stays under that mutex so a worker removing a
coroutine can advance the cursor before it frees the storage. The walk
ends if a newer tracing cycle starts. Running owners can shrink their
own stacks at a safepoint.

The marker can finish a shared table with a packed integer array without
queuing a scan when it has no hash part, metatable or weak mode. It reads
the capacity and rechecks the layout generation. The worker that wins the
mark counts the table and its separate array storage together, including
when it promotes a survivor. A writer must widen the array before storing
a reference. The normal write barriers protect that new edge.

The strong table scanner copies references from up to 32 hash slots at
a time. It checks the table layout and any partition version before
following those references. If a partition writer overlaps a snapshot,
the scanner can try that chunk up to eight times. A layout conflict,
a stop request or persistent contention returns the table to the work
queue. During a major trace the marker checks the leading references
of each validated batch in groups of eight. It skips a group only when
all eight object headers carry the current major stamp. A deferred page
mark or any other mismatch ends that check. The marker prefetches the
remaining object headers before marking them. Minor traces use the
ordinary age and minor stamp checks throughout.

A trace that repeatedly fails to take ownership of weak tables registers
for their existing layout release notices. After a soft allocation assist
that makes no progress, the allocating stack skips retry-only weak work
until an access release or fresh mark work appears. Regular safepoint polls
and hard-limit assists still drive the trace.

When the VM starts an automatic major trace through the barrier
handshake, it budgets at least one allocation assist (64 KiB of work)
for the first marking slice. This lets a small graph finish before
the next allocation assist comes due. Between batches the marker
checks for pending requests. It can return early if work is unavailable.
A step size or multiplier below its default disables this minimum.
Explicit steps and minor collections keep their own budgets.

During the first automatic major slice, a host outside the scheduler
can spend more time marking a small graph. This also applies to hosts
without a scheduler or with a single slot. Finishing the trace early
lets subsequent host calls use their ordinary stack and allocation paths.
If the previous live estimate exceeds the ordinary budget and is at
most 1 MiB, the host can continue to that estimate. It checks the
budget after each batch and takes no extra batches after the first 32.
The host delays its own notifications to idle markers until the slice
ends. Other publishers can still wake workers, and running workers can
claim work throughout the slice. Smaller step sizes or multipliers
disable this extension too.

Short-lived host coroutines can finish before they owe a marking
assist. During incremental marking, a top-level host creating a coroutine
on the main stack can help scan one batch before allocation. The VM uses
the same poll as a running Lua frame. It skips this extra poll when an
allocation assist is already due, collection is stopped, or the host has
set the step size or multiplier below its default.

After a cycle with multiple active mutators, the growth allowance normally
covers at least eight 64 KiB batches per additional mutator. If the cycle
reclaimed more bytes than it kept, the VM preserves this allowance for
the first four mutators and adds six batches for each further mutator.
A larger goal from the host's collector settings still takes precedence.

Until the next trace has settled all outstanding allocation batches,
the hard limit allows one eighth of the growth allowance beyond the
heap goal. This limits how much new allocation can inflate the next
live estimate while one worker is late to acknowledge the trace.
Once the trace starts,
marking and sweeping normally get the full growth allowance beyond the
goal. If the last sweep reclaimed more than half its starting bytes,
the VM caps this extra margin at the larger of one live heap and a
quarter of the growth allowance. This keeps short-lived allocations
from filling a second parallel window while tracing falls behind.
The trigger and soft goal stay the same.

With one active mutator, the default growth allowance covers at least
two assist batches. The VM's page budget limits the batch size. A shorter
explicit collection interval disables this minimum. When the last sweep
reclaimed more than one batch, the pacer can allow twice the reclaimed
bytes for growth. The live base and this larger allowance must fit within
both the allocator's empty-page reserve limit and eight batches. A custom
allocator has a two-page reserve, so it keeps the original minimum. The
pacer recalculates the allowance after each cycle.

Below the heap goal, an allocation that owes sweep work pays for one
batch and carries the remaining debt forward. When the larger minimum
raised the goal, the one-batch limit extends two batches past it.

A minor collection can also extend the limit by two full assist quotas
if a single mutator could cross the goal with its first quota. At the
end of tracing, the pacer estimates the remaining work by subtracting
this trace from the previous cycle's total. This second rule applies
only if the estimate exceeds the trace cost, the allocator's reserve
exceeds two quotas and the host has not shortened the minor interval.
During that sweep, bounded host coroutine creation publishes shared
allocation debt at 32 KiB. At the default 200% step multiplier this
corresponds to one 64 KiB assist quota. The next allocation can then
pay for a batch before more children accumulate. The configured step
multiplier still determines the work owed. The heap targets stay fixed.

With either extension the pacer measures allocation since the snapshot
by subtracting the snapshot's remaining live bytes from current heap
usage. A productive sweep batch therefore cannot postpone work on the
remaining pages.
A single mutator also uses this accounting during a minor sweep without
an extension if the reserve exceeds two assist quotas and the minor
interval is at least the default. Net occupancy still controls pressure
and the one-batch limit. Beyond the allowance an allocator with a full
quota pays its full share. At or above the goal
and within one assist batch of the hard limit, a short-lived coroutine
with little local debt can help with one batch after checking credit
from other workers. The hard limit requires completion.

When a sweep worker claims a batch under the world mutex and no other
batch is outstanding, it can unlink unreachable idle inline host stacks
with no open upvalues in the same pass. No other worker can be partway
through unlinking a capture from its owner. Remaining unreachable stacks
wait until the upvalue batches finish, then undergo the same eligibility
checks. In that thread phase, the same batch claim can also unlink an
idle ordinary coroutine with no open cells, borrowers or private
allocation cache. The worker queues its detached state and any separate
stack allocation for normal reclamation outside the world mutex.

The worker walks the allocation list once, preserving order in both
the detached and remaining lists. It reuses links within each run and
splices the runs together when their destinations change. The first
unclaimed object stays at the head of the next batch.
In every sweep, detaching an inline host stack limits the batch to at
most one allocator page's worth of these stacks. A smaller caller
budget still applies. This bounds the work under the world mutex when
many short-lived coroutines become unreachable together.

The worker can unlink an enrolled stack directly if neither the trim
nor the rendezvous cursor points to it and it has no host cache or
withdrawn allocation debt. Otherwise the normal removal path finishes
pending enrollment, returns cached storage, settles debt and advances
any affected cursors before releasing the mutex.

Workers return detached inline blocks outside the mutex. Inline host stacks
use the object list, so their block headers already contain untagged
page addresses. A worker only relinks the blocks on return. The collector holds
back the detached stacks from the final allocation batch until the
pooled pages have been swept. This keeps the credit from that batch
from delaying the remaining page work. Under the same conditions that
allow a young sweep to split pages, a worker that reaches the end of
the page directory without claiming a page can continue to the pending
work. It deducts the pages inspected and must have enough budget left
for a page of stacks. A worker with that much budget takes the list in
one operation and counts the stacks as it returns them outside the world
mutex. A smaller request splits the list under the mutex. The collector
reuses the pending list head's storage when it starts scanning remembered
objects.

A private allocation cache can lend its owner's gate independently of the
participant list. Stacks with such a cache, other auxiliary storage or
outstanding claims follow ordinary retirement under a stack reservation.

Major marking uses rotating stamps. Young marking has separate state and
uses remembered references from older objects. Sweep workers classify
disjoint batches. Finalizers enter protected execution after the relevant
collector boundary.

For objects that need deferred destruction, a sweep worker moves the
batch's bytes from shared usage to retired storage before it publishes
the queue under the world mutex. This gives the pacer credit immediately.
The host's memory count still includes retired storage until the runtime
accounts for its physical release. Helpers claim up to 64 objects at a
time and free them outside the mutex. Each claim keeps its queue owner
alive until the helper returns. An allocating helper can resume Lua when
all remaining work is already claimed, even if a callback is still busy.

The same write barrier can mark a new reference and remember its owner.
When an old owner gains a young reference during minor marking, the
collector remembers it for the next two minor scans even if the current
scan saw the write.

An old table in the `G_TOUCHED1` state is already scheduled for both
upcoming young scans. Outside marking, a partition writer can store
another collectable value without recording that table again. Table
values and writes from a stack with a task heap still go through the
barrier for nursery and task references. During marking, the writer
traces the old and new values and runs the normal barrier.

## VM and code generation

The interpreter and native read loops share a bounded lookup for short
string keys in shared flat tables. For a captured table such as `_ENV`,
the interpreter can use a hit after checking the key, value and layout
version. It falls back to ordinary lookup on a miss, while tracing or
when the table uses a different representation. This preserves the
original receiver for `__index`.

A shared proxy with no hash storage can still have array elements.
A string key cannot be in that array. The reader checks the empty hash,
reads `__index` from the current metatable and validates the receiver's
layout again. Inserting a string or replacing the metatable changes that
layout. A conflict sends the reader back through ordinary lookup.

If a layout writer prevents a read, a managed reader can wait for
the layout to reopen and repeat the lookup. For a private receiver
the reader can wait directly on its metatable, keeping it rooted
while parked. It rechecks the key and the current binding on each
attempt. After four retries, or when the coroutine still holds its
parent's stack, the ordered object scopes handle the lookup.

A detached loop keeps separate bucket hints for a light C function in
a captured table and a userdata `__index` method. For a shared flat table
with unsplit values, a guarded loop can also remember the function and
its call kind. Each lookup reloads the capture and checks the key, or
reloads the userdata metatable and checks its version. Reuse requires
the same table, weak cache epoch, table layout and writer revision.
Replacing a light C function in place advances the writer revision even
when its tag stays the same. Collection invalidates weak identities.
The cache retains no pointer into the table's storage. A changed binding
returns the loop to fresh reads under storage admission, including checks
for overriding compact cells.

A published C frame also records its depth and minimum stack reserve.
For a nonnegative index, `lua_settop` checks the published depth at API
entry and can return before claiming the stack if the depth matches.
For a positive index above the top and within
that reserve, `lua_type` can report `LUA_TNONE` without claiming the stack.
Stack writers retire the observation before changing the frame.

The interpreter executes the Lua 5.5.1 bytecode format. Internal dispatch
specializations combine operations or run guarded batches while preserving
their original instruction locations for hooks, errors, and fallback.

For eligible short patterns, each carrier can keep eight parsed pattern
plans. `string.match` and `string.find` scan the current subject and
compute positions and captures on every call. The four carrier-local
binary format plans likewise describe how to pack or unpack the current
arguments. Neither set of plans holds Lua objects.

The VM can build up to 128 bytes of output for integer formats and
string repetitions directly from the caller's arguments. It checks the
types and size before allocating a Lua string. When it cannot supply
the result from existing storage, it installs a C frame before allocating.
Hooks, argument coercions for repetition and larger results use the regular
library call. Long copies still poll for pending work.

When a Lua function calls the same closure recursively, the interpreter
can keep its bytecode, constants and dispatch table loaded. Each call
still gets a distinct frame and saved instruction position. The shortcut
requires room for the callee and checks for hooks and task stops. A
single-result return to the same closure can resume directly at the
caller's saved position.

During prototype preparation the VM identifies eligible sites and
records their original bytecode positions. For numeric `for` loops the
verifier checks register bounds, paired instructions and branch targets.
A branch cannot enter an arithmetic fallback or bypass the producer of
a variable argument list. The compiler uses the verified body’s reads,
writes and calls to choose the dispatch instruction and backend plan.
Unsupported loops keep their interpreter dispatch.

A cold site has a warmup threshold of 64 hits. The hit count is
approximate under contention.
One execution claims compilation while others can continue interpreting.
The compiler publishes the entry only after the code is ready to run.
An unavailable site can continue with a portable executor or VM dispatch.
The code belongs to the prototype and is shared by its closures.

The compiler keeps pending branch locations as offsets in its temporary
tables to limit worker stack use. x86-64 counts bytes and the ARM backends
count instructions. A location that cannot fit in the table prevents
publication. The generated code uses the target's normal branch encodings.

On Linux, each VM reserves at most 2 MiB for native code allocations.
The built-in allocator supplies page-aligned storage. With a custom
allocator, the VM includes up to one page minus one byte of padding in
the reservation. Only complete pages within the allocation switch to
read and execute permissions. When a body is estimated to need two
pages, the emitter tries one page first. It can retry at the estimated
size if emission fails. Allocation failure and denied execute permission
go directly to fallback. Code bytes retire with the site's array and
return to the allocator after write permission is restored. Apple
Silicon uses the shared arena described below.

### Reading a field directly from a call

When a fixed-argument call produces one result and the following field
read overwrites the same uncaptured register, both instructions can use
one dispatch operation. It checks whether the live callee can produce
the requested field from the current arguments. Replacing the callee or
enabling a hook that observes the call restores ordinary dispatch.
A native loop can hand a live provider back to the interpreter before
the call. Other callees can complete the field read in the native loop.

For `debug.getinfo(target, "f").func`, the VM can read the function
directly from the current stack or use a function supplied as the
target. Level zero still identifies `debug.getinfo` itself. An invalid
level falls back to the ordinary call and field read.

For `os.date("!*t", timestamp).year` and the other standard date fields,
the VM can use the same conversion as the full table for an integer
timestamp. This also works with `"*t"` for local time. The runtime
publishes a real C frame and releases managed capacity during the libc
call. If a hook or pending task stop requires ordinary dispatch on
return, the VM builds the table from the completed conversion and
resumes at the field read. It never repeats the time conversion.

### Compact table layouts

When preparing a prototype, the VM looks for up to four distinct short
string fields within 32 instructions of a small table constructor. An
empty constructor can qualify. The scan follows the fallthrough of
forward conditional branches and can pass calls that compute field
values in higher registers. It stops at other uses of the table register,
loops, unconditional jumps and returns.

Tables from that site share immutable field names and store their own
values inline. A single tag word marks all predicted fields absent
without reading or clearing recycled payloads. A skipped assignment
therefore leaves the key out of iteration and permits a metamethod on a
miss. Compiled constructors pass the field name and predicted position
together in one operand. Each store checks ownership and the live field
name at that position.
If the receiver changes, ordinary Lua assignment handles the miss.
Adding a key outside the layout can convert the same table to dictionary
storage. The hints are rebuilt when loading bytecode and do not change
the dumped function.

When a value outgrows its packed representation, the record can store it
in a separate field with a versioned tag. A shared writer uses the field
it located on its first lookup. The storage epoch keeps that memory live,
and conversion to dictionary storage freezes the tag before copying the
value. A writer that loses the race therefore retries against the current
layout.

### Instruction counts and hooks

The executing coroutine owns its remaining instruction count. A hook
installation publishes the interval and a reset request, even when the
mask and interval are unchanged. The interpreter checks for a reset before
decrementing the count. It enters the debugger when the count expires or
line tracking is enabled. With only a count hook active, each opcode can
charge an instruction and deliver a due event at its own dispatch site.
All sites share the VM poll routine. A due poll runs before the next
instruction can trigger its hook.
A guarded read may charge a batch only when
every instruction precedes the next hook event.

With only a count hook, the interpreter can finish an eligible built-in
call in its Lua caller's frame. The call instruction has already been
counted and the built-in executes no Lua instructions. The VM restores
the caller's line position on return. Call, return or line hooks require
ordinary dispatch, as do calls without a current Lua call instruction
when hooks are active.

With a count hook alone, short integer `for` bodies can run in batches of
up to 128 iterations. Each batch stops before the next count event or VM
poll. Only executed instructions count, including the loop backedge and
excluding skipped metamethods. The VM checks for hook changes at each
iteration and restores all written registers before returning to ordinary
dispatch. A hook can inspect or change the live locals before execution
continues. Captured frames, noninteger inputs and unsupported operations
use ordinary dispatch.

With only an instruction-count hook active, eligible stack-only loops
that call light C functions use the portable executor. It charges each
instruction before the next callback can observe the count. The VM
handles the instruction that triggers a hook. Between calls the executor
holds a short stack claim, so another task can reclaim the managed slot
while C runs. A change to line, call or return hooks ends this execution
path and restores ordinary dispatch.

The same executor handles straight-line sequences of at least four
fixed-arity calls separated only by register moves, constants and upvalue
reads. Lowering checks register bounds and result counts once, excluding
functions with captured locals. Each call checks its current target and
publishes a real C frame. A change to a Lua callee resumes ordinary
dispatch at that call, preserving the results of preceding calls.

For a field followed by a method call with no explicit arguments, such
as `request.headers:count()`, the VM first checks the field on a small
private table. If the field is present, the VM keeps the result on the
Lua stack. Method lookup runs under managed admission or the host's
storage ticket. Light C functions and unmanaged C closures can reuse
the reserved C frame. The function slot roots the actual closure so
the callback and its continuation see its live upvalues.

For `lua_touserdata` on a C upvalue outside marking, a bounded stack
claim protects the current frame while the VM reads the inline slot.
It checks the closure's sequence before and after the read and uses
the tag and payload only if the sequence stayed even and unchanged.
A contended read falls back to ordinary object ownership.

The stack's string cache can suggest a slot for each of the two `__index`
lookups and the forwarded method. The hint stores a hash and slot number.
It can come from an earlier borrower or a different table. On a flat table
with unsplit values, the VM checks the slot bounds and interned key, reads
the current value and validates the layout. A miss uses the ordinary bounded
probe. Replacing a method in place takes effect on the next lookup.

On the first resume of a coroutine, the VM can enter this sequence
directly after setting up the Lua frame. A host that reuses a coroutine
through `lua_call` or `lua_pcall` can enter the same sequence from the base
frame while it holds the host cache. These calls retain their usual
non-yieldable boundary and error handling. At load time the VM verifies that
the function has fixed parameters and starts with the field access or
a short series of upvalue reads followed by that access. The reads
use the current upvalues on each call. The VM takes this path only
when the reads and field access fit before the next poll or count hook.
Line, call and return hooks use ordinary dispatch. If the field needs
ordinary dispatch, the VM keeps the values it already read and charges
the field instruction only once.

An unscheduled host can keep the read probe's storage ticket while the
VM installs the Lua frame and protected error handler. For a first
resume, this optimization requires a fresh inline stack and either no
parent or a parent with zero C call depth. A top-level `lua_pcall`
without a message handler or continuation can also use an existing
stack. Both paths require the exact argument count, the host cache
lease and room for both Lua and C frames.

Each entry installs its own recovery point and saves the host's active
coroutine operations, file leases, warning handlers and collector frames.
When the other unwind scopes are empty, these calls can share a constant
description of that empty state. A host with native roots or a pending
stack overflow saves the full state. Only a completed return under the
ticket can remove the handler directly. Errors, yields and exits into
the interpreter use ordinary recovery.

On a direct hit both a protected call and a yieldable resume keep the
ticket through method lookup and publication of the native frame.
On a miss either path can publish a native `__index` frame under the
ticket. The VM releases the ticket before C code runs so another thread
can borrow the stack while the callback blocks. A contended upvalue
read, a pending hook or another failed guard returns to managed
execution at the first unfinished instruction. A resume keeps its usual
yield and error handling. A protected call raises an error on an
attempted yield and restores the original stack prefix and C call
depth on recovery.

If the field is absent and `__index` is a light C function, a managed
caller can withdraw once for both calls. Both managed callers and hosts
holding the initial storage ticket publish the table type and the short
string key directly. The key observation includes its byte length when
its address fits the packed representation. Both arguments stay on the
traced stack. If another thread borrows the stack and replaces an
argument, subsequent C API queries see the replacement.

After `__index` returns, a short storage claim protects the method lookup
on the returned table. When its metatable is its own `__index` dictionary,
the VM can check both slot hints against one flat layout. It reads both
keys and values again and verifies the layout before using the method.
A separate dictionary requires a separate lookup after validating the
`__index` value.

The receiver is the method's only argument, so the
VM publishes its table type directly and keeps it rooted in the new C
frame. The VM releases the claim before invoking the method.

Both paths check the current receiver, method and hook budget on each
call. If a check fails after the field access, the interpreter resumes
at the method lookup without repeating the access. The method can yield
or raise an error in the usual way.

When a native method or loop call accepts any number of results and
returns exactly one, the VM can move that value directly from the live
stack after reentry. It preserves the caller's line history and checks
for pending stops and execution limits. A return hook, a slot marked
for closing or a captured result slot requires ordinary return handling.

In a compiled loop, a call such as `assert(produce())` passes the
producer's actual results to the callee loaded before `produce` ran.
The result dispatcher checks that callee on the live stack. For the
builtin `assert`, it can forward or discard up to `LUA_MINSTACK`
arguments when the first is truthy and the capture, hook, task stop
and policy checks pass. When the caller discards the results, the
x86-64, AArch64 and ARMhf emitters check whether the live stack holds
exactly one argument. If so, a successful assertion can drop the
argument and callee in place. Otherwise the shared helper handles
the open list, including calls that request just the first result.
Other callees use the general result dispatcher. The assertion counts
against the poll budget. A failed check leaves the arguments in place
for ordinary dispatch without running the producer again.

When the method supplies the last arguments of a tail call, as in
`return lookup(request.headers:key())`, the VM can run the guarded
reader directly on the arguments left by the method. It checks the
callee on the current stack after the method returns. The tail call
and the entire read must fit before the next poll or count event.
On success the reader writes the results into the original frame's
return slots. On a miss the VM executes the tail call with the original
arguments, without repeating the method. Calls that need to close
upvalues or adjust a vararg frame use ordinary dispatch.

If the VM published the method under a host storage ticket, it can
finish the method and tail read under one new ticket. The VM requires
a single method result and rechecks the live frames, hook mask, host cache
lease and pending runtime work after the method returns. A successful
read publishes the host results and keeps the ticket until the protected
error handler has been removed. A resume returns the host cache. A
protected call adjusts the result count as requested by the caller
and returns the cache if the stack borrowed it before linking its
first call frames. This lets a second coroutine borrow the cache while
the first still holds its results. A stack that borrows again with
its frames already linked keeps that loan across successful protected
reads. If the read fails after the VM moves the method result,
managed execution resumes at the tail call.

### Native backends

Linux x86_64, Linux AArch64, Linux ARMhf and Apple Silicon compile hot
callback bodies, recursive functions, numeric and table loops, conditional
integer traces and loops that invoke Lua and C functions. They share the
bytecode verifier, table access and writer protocols, conditional trace
planner and argument analysis. The compiler tracks the instruction that
defined each register through moves and packs only values reaching observed
argument slots. A publisher can embed literals whose loads execute on
every path to the call. When a comparison writes
either `false` or `true` to the same register, the publisher reads the live
stack tag directly. That tag encodes the complete boolean value. When a
publisher leaves the first argument dynamic, the runtime checks for a
full userdata receiver and packs its current payload address directly.
Only the remaining dynamic slots need a scan of the argument mask. ARMhf
uses aligned 64-bit exclusive stores for these observations.

For repeated native calls without a generated argument publisher, the
runtime can pack a leading sequence of full userdata directly from the
live stack. It packs a single remaining argument individually or uses a
bit mask to publish the remaining observed slots together. It checks the
argument types again on every call, so a change of receiver or argument
type needs no cache invalidation.

When C calls a compiled Lua body, a guarded return with one value can
write directly to the function slot on the caller's stack. A caller
requesting zero results still sees the body's side effects. For a fixed
result count the VM fills missing slots with nil. With `LUA_MULTRET` it
keeps the actual count. A side exit restores the Lua frame at the first
unfinished instruction before ordinary dispatch resumes.

All four backends can batch a numeric loop that calls a Lua closure to
add integers to a private, open upvalue in the caller's frame. The VM
checks the current closure and cell on entry. The argument computation
must leave the captured slot alone. Hooks, tracing, a shared cell or a
noninteger input prevent batching. A batch performs at most 128
iterations within the poll budget. It commits the sum and loop counters
before ordinary dispatch runs the next iteration. If a check fails, the
regular loop still sees the original operands.

The ARM backends share control flow and emit native integer and
double-precision arithmetic. A call that can relocate the Lua stack saves
the instruction budget and reloads the stack base on return. Table hints
and writer claims survive only within nonparking code. A failed
compilation or denied executable mapping selects an available portable
executor or ordinary VM dispatch. On ARM, private capture increments and
eligible callback traces can also use bounded shortcuts.

For straight-line arithmetic the ARM backends can keep six Lua registers
and the loop index in machine registers for up to 128 iterations. The
executor reserves the whole batch against the current poll budget.
It validates input types and can retain one existing private integer
field or array cell when the receiver and key remain unchanged. No call,
allocation or safepoint separates the first update and the final stores.
A failed entry guard selects the general compiled loop. ARMhf checks that
an index fits signed 32-bit conversion throughout a floating-point batch.

In compiled function bodies, consecutive arithmetic operations can share
a machine register. After the first operation, each step must update the
same Lua register using an integer constant. A jump target starts a new
sequence. The first operand checks select integer or floating-point
arithmetic. Each step retains Lua's operation order, integer wraparound
and floating-point rounding. Only the final result and its tag go back
to the Lua stack. The reserved poll budget covers the whole sequence,
which consumes one tick per arithmetic operation. If an operand needs a
metamethod, the VM resumes at the first operation with its inputs intact.

### Recursive functions and record construction

A fixed-arity body of up to 32 bytecode words can qualify when it calls
a captured function with the same argument count and expects one result.
The compiler accepts forward branches, guarded arithmetic, field reads
and compact record constructors. Each call checks the actual closure,
including when several closures share the same prototype. Hooks, active
task stops, execution policies and collector tracing keep entry in the VM.

Recursion uses one native activation. Generated code reloads the current
upvalue cell at each capture read, including the recursive function
itself. Private reads follow the open stack slot or closed value. Shared
reads use the packed integer when present. For other values the reader
checks the writer bit, reads the payload and tag, then verifies that the
integer slot is still empty and the sequence has not changed. A failed
check resumes at `GETUPVAL` with its destination untouched.

Generated code checks the poll budget, hooks, task stops and collector
tracing on each recursive call and return. The compiler walks the forward
branches in reverse order to bound the number of instructions until the
next checked call or return. A call reserves its own tick and the longest
entry path. The shared return code reserves its tick and the longest
continuation across all call sites. Only executed instructions consume
ticks. If the bound does not fit, the VM resumes at the uncharged call
or return and polls at the normal instruction boundary.

A call also checks closure identity, available Lua stack space and the
next unused `CallInfo` before saving the continuation offset and advancing
the frame cursor. It initializes temporary registers in the new frame.
A child return copies the payload and tag into the caller's function slot.
With one call site it branches directly to the continuation. With several,
it selects among the compiled return sites using the saved offset. The
outermost return goes through the VM.

The VM sees the outer frame while these nonparking operations run. If
stack growth, a poll or a failed guard requires the interpreter inside
a child, the runtime walks the reserved entries in order. Each saved
offset identifies the call instruction, its function slot and the
parent's resume position. The runtime rebuilds the active frame chain
before the VM can collect, run hooks or suspend the coroutine.

When a later self call enters native code, it can also resume up to eight
waiting callers of the same closure. The bound limits repeated stack walks
when a guard keeps failing. Each ordinary one-result child must match the
caller's saved call instruction and function slot. Frames with captures
stay in the VM. The runtime converts each matching return site to a native
continuation and starts execution in the child. A second exit rebuilds the
remaining frames in the same way as an initial exit. Functions that build
records skip this optimization because a record allocated before a poll
may no longer be young or have its original layout.

Field reads using the first four constant slots can remember a private
record's layout and field position for the duration of this activation.
If the body starts by reading a parameter's field, the first private
record with matching names can supply slot predictions for later calls.
The compiled body shares one atomic word of one-based positions across
tasks. A zero byte means there is no prediction for that constant.
Each activation checks ownership, slot bounds and the interned name
against the incoming layout before using a prediction. All layout
pointers stay local to the activation.

An earlier field read or constructor can prove that a register holds
a table on every path to a later read. The compiler then omits the
second type check. A possible overwrite invalidates this proof, as does
a call. A resumed caller may have performed its earlier lookup through
an interpreter metamethod on a non-table value.

On a cache hit, generated code checks ownership, collector tracing and
layout before loading the live tag. It copies the inline payload only
for a present field. An absent field yields nil directly if the table
has no metatable. A miss leaves the receiver intact for the runtime
helper, even when the destination is the same register. The helper
can cache a different private layout or use general lookup.

Constructors draw from open task pages or the ordinary allocation cache
outside tasks. The allocator marks every field absent before exposing
the table. The native activation remembers the last layout retained by
the task's root directory. Reuse requires an open nursery and ends when
execution returns to the VM.

With a single record constructor, native entry can bind a batch before
the first allocation. It looks up the layout in the task's current root
directory and the page in the corresponding size class. Both must still
be present. This lookup adds no root and consumes no slot. Otherwise a
repeated layout can bind the page after ordinary allocation.

The batch takes the unused suffix of the page first. Once that suffix
is exhausted, a new batch can draw recycled slots in free-list order.
The batch limit also accounts for the next nursery poll. Only the last
record can reach or cross the poll threshold, and the entire record must
fit in the nursery. Active nursery scans disable batching.

On x86-64, AArch64 and ARMhf, generated code checks that the batch has
a private cursor into unused slots, the layout still matches, hooks are
off and GC is running. It leaves the last slot to the runtime so a poll
can be requested at the exact limit. For earlier slots it advances the
private cursor and initializes the record before writing the Lua stack
register. There is no side exit between taking a slot and publishing the
record. Each record has its own identity and can outlive the activation.

The runtime closes the batch at the limit, on a layout change, before a
store that can publish the heap, or when native execution ends. It sets
the allocation and young-object bits for the initialized range together,
advances the page cursor and charges the actual slot count and payload
bytes. Recycled slots have no contiguous range, so the runtime marks
each one when taken. A branch that skips a constructor consumes no space.

The compiler can resolve a field store when every path to it allocates
the same record in the receiver register and no intervening instruction
can replace that register. It checks the key and slot against the
constructor layout. A recursive call can overwrite its function slot
and all higher registers. Unproven stores check the live receiver and
layout at execution time.

While tracing is inactive, generated code can initialize a fresh
record from a numeric register or another fresh record. When an
immediate number load or native arithmetic instruction defines the
source on every path, the store copies the integer or floating-point
tag without checking the type again. Arithmetic that needs a metamethod
returns to the interpreter before the store.

For a reference, the compiler must prove that the source comes from
a constructor in the current activation or a guarded self call whose
single-value returns all come from local constructors. A branch past
the store cannot reach it again. A branch around the source definition
that reaches the store prevents this proof.

The reference store also requires a bound allocation batch. Both records
then belong to the same private task heap and the receiver cannot have
aged. Generated code marks the receiver as containing references before
storing the payload. It publishes the payload and then the updated tag
word with release ordering. ARMhf packs seven bits per field and uses
exclusive stores for the 64-bit collector state and payload.

Other references and constant operands use a runtime helper. A young
task-to-task link needs no remembered-set entry. The task barrier can
retain an external reference in the root directory without closing the
batch. A full directory, active nursery scans, nil stores and collector
tracing use the general store path.

A refill falls back at the constructor. A nursery poll after a successful
operation resumes at the following instruction. These bodies require Lua
stack space and cannot run as replayable metamethods. If executable
memory is unavailable the VM interprets the original bytecode on every
target.

### Computed fields in table construction loops

The native compiler can combine table construction with guarded integer
comparisons, floor division, bitwise operations and immediate shifts in
numeric `for` loops. These loops can have forward branches, contain no
explicit calls and span at most 64 bytecode words. A negative shift count
reverses the direction. Counts of magnitude 64 or greater produce zero.
An operand that fails an integer guard resumes at the original operation
so the VM can apply conversions or invoke a metamethod.

On x86-64, a compiled numeric `for` loop can compute the remainder for
a positive constant divisor up to 65535 with two integer multiplications.
The compiler rounds the reciprocal up at 64 bits of precision. An unsigned
comparison checks that the dividend is below this scaled reciprocal.
Negative and larger dividends use signed division with Lua's floor
correction. A standalone remainder by a power of two uses a mask for
every integer dividend.

On x86-64, a loop whose only update is `x = (x * m + y) % d` can
combine 32 iterations when `m` and `d` are integer constants and `y` is
the loop index or an invariant register. The compiler derives coefficients
from multipliers between 0 and 2³¹ − 1 and divisors between 2 and 65535.
Each block uses the live accumulator, addend and step. Guards exclude
signed overflow and limit both dividends to 48 bits. The final update
also restores the intermediate dividend.
The block checks the hook mask once per iteration and fits entirely
before the next poll. Partial blocks, the final iteration and inputs
outside these bounds use the ordinary compiled loop.

On x86-64, AArch64 and ARMhf, a compiled loop can initialize a compact
record in one step wherever it reaches the constructor. The field stores
must be consecutive and use constants or registers below the destination.
The VM checks the polling budget and snapshots the scalar inputs before
consuming a cached allocation. A hit resumes after the stores. A cache
miss or a collectable input leaves the ordinary constructor and stores
in place. A branch directly to a store still executes that store with
its own receiver and field checks.

When fields need further computation after `NEWTABLE`, a managed task
can allocate an empty compact record from its current nursery page. The
task retains the layout and roots the record in its Lua register before
computing the fields. Each store still checks its receiver and runs the
usual write barriers. A known shared destination, a page refill or a
missing layout root takes the regular allocation path. No page reservation
survives a polling point.

In loops that mix reads and writes, a named read from a shared record
can use the live shape and slot while the loop holds storage access.
The reader validates the layout before replacing the destination.
Active tracing, absent fields and unsuccessful reads use the ordinary
lookup. A write to a shared record skips the hash cell hint and uses
the shared setter, which checks the current layout again.

A shared record's field names already belong to the shared heap. A write
to a widened field can also establish that a replacement table is shared
before publishing it. For these edges the collector skips task-local
root and construction checks. Active tracing still shades the target.
Between traces, an old receiver already remembered for both upcoming
minor collections needs no further work on a repeated store.

### Shared reads in loops

Read-only numeric `for` loops can combine field, short string and array
lookups with comparisons, bitwise operations, remainder and floor division.
Ordering and immediate comparisons require integers. Equality between
registers also handles raw values and object identity. Distinct tables
or full userdata return to the VM at the comparison for possible `__eq`
dispatch, as do long string comparisons beyond the native work budget.
A read loop can span up to 127 bytecode words, including the
back edge. Its forward branches must land on instruction boundaries.
Loops that can claim storage for writes retain the 64-word limit.

The emitters and the portable executor reserve enough polling budget for
one iteration and charge the instructions actually executed. They read
the current binding and table contents at each lookup. Compact records
validate their layout after sampling the field. Dense integer arrays
validate the layout before loading the cell and reject frozen cells.
For ordinary shared arrays the reader samples the live tag and payload
and checks the layout before updating the destination.
Another task can replace a published table or update it in place. There
is no implicit freeze or atomic snapshot across separate Lua operations.
Outside GC tracing, a short string lookup can follow one table-valued
`__index` when the receiver's hash stays empty while sampling the method.
Calls and further links return to the VM at the original lookup.
A one-argument `assert` with no requested results can stay in the loop.
The compiler recognizes a direct lookup and can follow one local alias
loaded in the 127 bytecode words before the loop. This prediction only
selects loops for compilation. At every call the native code checks
the hook mask, the live builtin identity and the argument's truth value.
The portable executor performs the same checks. A failed
assertion, a replacement function or another call resumes at the original
call with its operands intact. A metamethod or failed lookup guard likewise
returns to the VM at the unexecuted instruction.

For a dynamic short string key, a read loop can probe up to four nodes
in a shared flat hash while tracing is inactive. A hit uses the live
value after a layout check. Reaching the end of the chain gives `nil`
only if the same layout has no metatable. Otherwise the VM can run
`__index` with the original operands. Longer chains, split storage and
other table layouts use the ordinary lookup path.

Array and short string probes reuse the loop's tracing check. If tracing
is active at entry, the VM handles the reads. Otherwise the loop cannot
park or call Lua before it exits, so a new trace must rendezvous with
this stack before scanning its roots.

When two consecutive `GETTABLE` instructions use the first result as the
second key, the loop can run both in one helper call. Each lookup checks
its own receiver and layout. The first result reaches its Lua register
before the second lookup starts. If either lookup needs the VM, the loop
charges only completed instructions and resumes at the unfinished one.
A branch directly to the second instruction still uses the key already
in its register.

Within a native read loop, consecutive additions, subtractions,
multiplications and bitwise operations can keep up to four destination
values in machine registers. The compiler checks all incoming integer
operands before the first operation. It writes the final value of each
destination back to the Lua stack and charges one tick per operation.
The sequence ends before a call, branch, division or other operation
that can exit to the VM. Noninteger inputs and jumps into the middle
use the ordinary compiled instructions, preserving floating-point
arithmetic and metamethod dispatch.

While a read loop holds uninterrupted access to storage, it can reuse up
to four record field positions, two named field positions in captured
tables and one dense integer array prefix. Record hints use the constant
field name. Captured field hints use both the upvalue index and the
constant name, so two tables can use the same name independently.
A loop can qualify even when every table read comes from a capture.
Additional fields use ordinary lookups.

On x86-64, AArch64 and ARMhf, native read loops and the first two captured
field reads in other bounded loops check the upvalue cell and binding
version directly. For a flat hash with ordinary nodes, the loop checks the
layout before and after reloading the node's tag and payload. For an inline
record, it reloads the payload at the saved index and validates the layout.

For a split hash, the same hint holds the node and the optional compact
cell address. Each read samples the live cell atomically. Generated code
can decode a signed 45-bit integer directly and checks the table version
before updating the destination. The checked reader handles other tags,
including a zero tag that directs the read back to the full-width node.
It also handles misses and deletions. It saves a new location only if the
binding stays stable across the lookup.
Split or separately backed records use the ordinary lookup. During GC
tracing, reads of collectable values go through the checked reader so
weak tables and marking barriers still apply.

These hints live on the executor stack. Records with the same immutable
field names in the same order can share a field position when they use
the same shape. Generated code checks the new receiver's shared status,
shape and inline tags before loading the payload. It checks that receiver's
version again before committing the result. On x86-64 a repeated read of
the original record can reuse the saved version directly. A packed cell
still supplies its own value tag. Split storage, a frozen cell or a
version change sends the lookup through the checked reader.
The executor discards all hints on exit, including a return to the VM
for a scheduler poll. No hint retains a Lua value across lookups.

After a C callback, a compiled x86-64 loop reacquires a stack claim
before reading another capture. It reloads the current binding because
the callback can join the upvalue to a different cell or move the stack.
The generated code reads private slots directly and validates shared
values before writing the destination. If a shared read still conflicts
after a nonblocking retry, the VM resumes at the read without repeating
the callback.

For shared reads the ARM emitters use the same validated table and
capture readers as the portable executor. AArch64 uses signed division
with a floor correction. ARMhf uses register pairs for 64-bit arithmetic
and calls the runtime for division after guarding the divisor.

### Executable memory on Apple Silicon

On Apple Silicon the runtime shares one 2 MiB `MAP_JIT` region across
states, with 128 slots. A write callback emits into a reserved slot.
Where macOS lacks per-thread JIT write protection, the runtime switches
only that slot's pages from writable to executable. It invalidates the
instruction cache before publishing the entry.
The last freed slot releases the mapping. Hardened applications need
[Apple's JIT entitlement](https://developer.apple.com/documentation/apple-silicon/porting-just-in-time-compilers-to-apple-silicon)
to use native code. Hosts enforcing a JIT callback allowlist must load
Luthr before the allowlist freezes. The host controls entitlements and
the freeze point.

### Conditional traces and guard exits

ARM conditional traces write the live Lua slots after each operation.
On x86_64 Linux a conditional loop with a single integer path can keep
up to eight destinations in machine registers. The compiler checks the
types of incoming stack values once and excludes slots that may be bound
by nested closures. Each read of an outer variable resolves the current
binding and validates its value. Shared integers use a single atomic word
from initial publication when representable.

The loop checks hooks and the remaining instruction budget before every
iteration. A failed guard restores the stack and resumes at the original
instruction. An already evaluated comparison resumes on its selected edge.
On x86_64, exits before the first back edge restore only assigned
destinations. Later exits restore every destination, including values carried
over from the preceding iteration.
