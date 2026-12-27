# On-demand native workers

A scheduled Lua task needs a managed execution slot to run bytecode.
A worker thread can release that slot while it waits inside a native
binding. For example, a LuaSocket call keeps the socket and its C
continuation on the original thread. Another worker can run Lua using
the released slot.

## Limits and progress

| Resource | What consumes it | What releases it |
| --- | --- | --- |
| Managed slot | A task or callback executing Lua | Parking, a scheduling handoff or withdrawal into native code |
| Carrier | A Luthr worker thread | Worker retirement and join return capacity to the process |
| Native permit | A worker's admission to an opaque native call, including a retained grant | Return to the pool or handoff to a waiter |
| Callback admission | An outer call from a host provider | Return to the provider after the protected call unwinds |

The [scheduler configuration](embedding-policy.md#scheduler-configuration)
sets the limits. The VM starts one worker per slot and a spare. Its slot
count remains fixed. Additional workers let other tasks progress when
native calls or explicit pins occupy existing threads. A provider enters
on its own thread and counts against callback admission even while
marshalling arguments outside Lua. The provider keeps its own thread
when a binding calls into C. It can offer the managed slot to other
work without starting a worker for the provider's C activation.

The scheduler admits up to `callback_limit` outer calls across all
registrations. Zero selects twice the number of managed slots. Each
registration also has an `entry_limit` where zero selects one. A nested
call on the owning execution shares its outer admission.

A permit needs both available capacity and an eligible worker. The
scheduler tracks backed permits and outstanding grants in one atomic
word. A direct handoff transfers a counted grant while it remains within
the limit. A task waiting for a permit joins a cancellable FIFO. When
every eligible worker is reserved at the ceiling, a task can wait for
a route without holding a grant. This lets a pin owner enter C and
release its reservation. An unentered task can return an unused grant
and retry routing after a handoff.

With one managed slot, time-based scheduling normally gives new tasks
250 microseconds before checking for a handoff. A task that holds
private finalizers and keeps using its native permit can finish the
ordinary 10 ms slice. The scheduler checks both conditions at each
poll. A native return waiting for the slot takes priority. FIFO peers
ahead of a continuation still get their short turn.

With overlapping native permits on one slot, preempting every task
in turn can keep many native resources live at once. If an unpinned
task with private finalizers still has a cached permit and another
permit is active, the scheduler can resume it ahead of a fresh queue
head. The task returns its permit and publishes its saved context
before the slot becomes available. The normal local dispatch limit
and the skipped head's 20 ms deadline bound this preference. The
deadline limits bypass decisions and cannot interrupt a running call.
Native returns still take priority. Explicit instruction quanta and
the FIFO for tasks waiting on native permits are unchanged.

With multiple managed slots, a burst of short calls can repeatedly
pass slots between workers waiting to reenter Lua. Under time-based
scheduling, a worker that joined the reentry queue requests a poll
when its outer native call returns. By then the worker has left the
queue and can safely give up its permit. A worker that never queued
requests a poll after eight consecutive outer returns that find a
waiter. A Lua poll or an uncontested return breaks the streak.
The poll checks for competing work before yielding and returns the
cached permit if the task parks. Pinned tasks, host providers and
explicit instruction quanta keep their existing scheduling rules.

Large private heaps can shorten the first turn on one slot. If the
last two tasks in the ordinary queue each hold at least 128 KiB, a
new FIFO task can hand off early when its first large group of
survivors reaches 128 KiB. The scheduler checks the queue once at
that threshold. This limits the memory held by suspended tasks and
lets waiting peers start sooner. The rule applies to timed turns
without a cached native permit when the page reuse budget exceeds
128 KiB.

For heaps that exhaust the reuse budget, the scheduler can instead
give the task more time to finish. If the last task in
the ordinary queue holds at least 128 KiB, a new FIFO task that reaches
128 KiB and fills or exceeds the page reuse budget can finish a 2 ms
turn. This limits the number of suspended heaps when the allocator
cannot reuse enough pages. A permit cached by the running task, a
pending handoff or an external yield prevents this extension. A peer
blocked in C can still request immediate reentry. Queue order stays
the same.

When work is waiting, one idle worker samples each slot's offer counter
and checks for stalled offers after 100 microseconds. If a native call
was already blocked when a peer arrived, one interval without a new
offer is enough to reclaim the slot. With multiple slots the worker
reuses the samples from each check for the next interval. With one
slot it samples again at the start of each wait.

With one managed slot and one native permit, two or more offers
during a wait indicate a burst of calls. The worker
then waits up to 2 ms between checks while the burst continues. Each
new watch period starts with a short check. A call that stalls during
a burst can delay another task's first turn. Explicit instruction quanta
keep the short check interval and their configured poll count.

Set limits with the expected blocking dependencies in mind. If every
native permit is held by a call waiting for another native call, adding
Lua slots alone cannot make that call run. Pins preserve affinity across
calls. Bindings still need to coordinate access to shared native resources.

## Growth and retirement

The scheduler allocates worker records in groups of eight for the first
32 workers and groups of 32 thereafter. The directory covers the configured
limit, but only groups needed for startup or expansion get storage. Existing
records keep their addresses as the pool grows.

The scheduler reserves one stable carrier record under its mutex and
allows one creation in flight. Before starting a worker or waiting for
publication, the task releases its managed slot and withdraws from VM
participation. The scheduler and native queue mutexes are released before
`pthread_create`. The new worker waits until its record is published.
Contenders then check capacity and routing again. Workers inherit the
process's default pthread stack size and guard settings. Luthr does not
raise the 128 KiB default on musl. Each separately mapped task stack
has 128 KiB of usable space and a guard page at each end. Native bindings
must leave room for Lua callbacks and error recovery on the stack they run on.

A failed expansion returns its reservation without granting a permit.
An OS or process-budget failure raises a protected `LUA_ERRMEM` for the
request that attempted expansion, unless cancellation takes precedence.
The SDK reports an allocation error. Later requests can retry. If startup
fails, the scheduler joins workers it already started.

Lowering the VM worker limit restricts new grants immediately. Active
calls and pins can keep workers above the new target until they finish.
The scheduler retires idle workers from the end of the live set and
joins each before reusing its record.

## Shutdown and observation

Shutdown closes admission and requests cancellation. A worker reserved
before shutdown can still start and must be joined. Unentered calls
check for cancellation before entering C. Cleanup can use existing
capacity, including for close methods. A native call already in progress
can delay shutdown until the provider or OS operation returns.

Use `luthr_lua_scheduler_snapshot()` for limits and activity counters.
In Lua, [`tasks.snapshot()`](cli.md#explicit-task-groups) distinguishes
`slots` from live `workers` and the current `worker_limit`.
`native_active` includes cached grants. The SDK's `callbacks_active`
counts admitted outer calls, including providers outside Lua. The
CLI's `tasks.workers()` reports group slots and occupied slots.

The [equipment monitor](embedding-example.md) shows one slot shared by
three tasks. The [runtime architecture](parallel-state-design.md#scheduling-and-native-execution)
describes the scheduling and ownership protocols.

## Related designs

- [Go runtime scheduler structures](https://go.dev/src/runtime/HACKING)
- [Go worker startup and blocking calls](https://go.dev/src/runtime/proc.go)
- [Linux concurrency-managed workqueues](https://docs.kernel.org/core-api/workqueue.html)
