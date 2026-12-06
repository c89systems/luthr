# On-demand native workers

Luthr keeps one shared VM, a fixed number of managed execution slots, and a
bounded pool of OS workers. Workers can be added as native calls tie up existing
ones. A worker in an opaque C call stays on its OS thread, and another worker can
use the managed slot it left. The CLI and embedded SDK use the same scheduler.

## Evidence and scope

At `d44b799`, 16 CPU-bound coroutines occupied eight Lua slots with eight more
queued. Eight opaque LuaSocket calls filled the native budget, and independent
Lua still ran. A ninth opaque call waited. That limit comes from sizing native
admission to CPU parallelism and provisioning the entire worker pool at startup.
The two existing x86_64 GNU Release upstream gates passed on that revision.
The largest one-worker wall-time ratios were 1.222× for the standalone suite
and 1.148× for the application suite.

Go separates execution rights (`P`) from OS workers (`M`). It reuses an idle
worker and starts one on demand when a blocked or locked worker leaves an
execution right available. The Linux concurrency-managed workqueue uses the same
principle of maintaining enough active workers to cover sleeping ones. Luthr
already has a boundary where it identifies an opaque call before entering it.
That boundary can provision enough workers to keep the managed lanes usable.

Worker compensation applies to sockets, files, pipes, subprocess waits and
other opaque calls at the native boundary. Existing modules such as LuaSocket
use the same ABI and blocking calls. Their descriptor and continuation remain
inside the module. Go's readiness poller is a separate technique for libraries
that supply that state to the runtime.

## Capacity and admission

- Keep `parallelism` and callback admission unchanged. Automatic managed width
  still follows detected CPU capacity and caps at eight. Queued CPU work shares
  the configured slots through the current dispatch and preemption paths.
- The automatic native limit is `max(64, parallelism)`. When the carrier limit
  is explicit and the native limit is automatic, cap the result at
  `carrier_limit - parallelism`. Preserve a nonzero native limit and reject
  configurations with no space for a native worker, insufficient space for an
  explicit native limit, or integer overflow. An automatic carrier limit is
  `parallelism + native_limit`. Zero-valued fields still accept the current
  configuration when a compatible VM-owned scheduler transfers to an embedder.
- Allocate stable carrier records under the configured ceiling. Start one worker
  per managed slot and one spare. Launch more workers only when native admission
  would exceed the already provisioned spare capacity, or when carrier pins
  leave a pending native call without an eligible worker. Retain the started
  workers for reuse until scheduler shutdown. CPU-only scheduling uses the
  existing fast paths and adds no workers.
- Use `min(native_limit, started_workers - parallelism)` for fresh grants and
  waiter notices. A direct handoff transfers an already-counted grant, and a
  cached grant remains backed across reentry, collection and reuse. A pending
  native task needs an eligible route before entering C. A new standby worker
  can serve that route when the active native count is zero. A queued task can
  resume on an available managed slot to resolve a lost route, return an
  unused grant and retry routing. If every route is reserved at the hard
  worker ceiling, queue the admission without holding a native grant. A pin
  owner can then enter C and finish or release its reservation. An unentered
  admission that is safe to cancel can resume on a managed slot to unwind.
  When a route exists but every permit is held, wait on the existing cancellable
  native FIFO. Explicit affinity applies throughout.

## Worker publication and shutdown

Reserve the next stable carrier record under the scheduler mutex and permit one
creation in flight. Withdraw VM participation and release the managed slot
before starting a worker or waiting for publication. Drop the scheduler and
native queue mutexes before `pthread_create`. Restore execution capacity and VM
participation after releasing bookkeeping locks. The new carrier waits for
publication before dispatch. Publish a successful start to the contiguous
prefix, release the reservation, and wake contenders. Admissions recheck
capacity and routing after publication. The existing native wait and handoff
protocol governs already-backed permits.

A failed expansion produces a protected `LUA_ERRMEM` for the request that
attempted creation, which maps to the SDK allocation error. Restore its execution
scope and clear its admission state before raising. A deliverable cancellation
takes precedence. A failed creation contributes no grant or worker, and the next
request can retry. Initialization failure joins the started prefix and frees its
records.

SDK shutdown closes worker growth, requests stops, and can report `PENDING`
while work or callbacks retire. A creation reserved before close can publish a
successful thread for joining during destruction. The cutoff for ordinary work
is the existing per-task stop transition. A caller that was waiting on growth
or native admission checks for a deliverable stop before entering C and returns
any unused grant on unwind. Already-admitted fast-path calls retain their
existing stop boundaries. Cancellation cleanup can use backed capacity,
including for opaque close methods. The engine is destroyed after live task and
callback records retire and every started worker is joined. Opaque foreign code
may require its provider or OS operation to return before cleanup finishes.

## Compatibility and diagnostics

Existing coroutine semantics, the single shared heap, stack affinity for opaque
frames, callback nesting, and explicit resource pins retain their behavior. The
C89 configuration and statistics layouts stay intact. The SDK's `carrier_limit`
continues to describe the configured ceiling. Lua `tasks.snapshot()` reports the
started worker count in `workers` and the ceiling in `worker_limit`.
`tasks.workers()` continues to return managed slots. `native_active` includes
outstanding cached grants. Worker routing inspects the live prefix.

## Verification

- Hold multiple native calls in an SDK fixture. Verify the initial count,
  absence of growth during managed-only work, simultaneous managed progress
  while native workers are occupied, growth past the initial spare, and reuse
  after release. Exercise the same native growth path through the CLI and SDK
  with one Lua program and an actual blocking operation.
- Check the cap with one extra call, cancellation before entry and safe shutdown
  with pending work. Cover native affinity, pins, callbacks, spawn lifetime and
  allocation errors with the existing tests. Use the existing pthread creation
  fault-injection fixture to test expansion failure and retry on the same VM.
  Hold creation across competing admission and shutdown to check publication,
  permit accounting, foreign entry and final destruction.
- Run the existing upstream benchmark gates with their current inputs, collectors,
  sampling rules, 1.30× one-worker limit and multi-worker speedup requirement.
  Compare the scheduler's native mix at matched explicit limits. Measure the
  first expansion separately from warm reuse and report latency and high-water
  thread count. Cold expansion and memory observations inform tuning. The
  existing upstream and scaling thresholds govern acceptance. Use supported
  local target lanes and record the actual runners.

## References

- [Go runtime scheduler structures](https://go.dev/src/runtime/HACKING)
- [Go thread startup and blocking-call handoff](https://go.dev/src/runtime/proc.go#L3033)
- [Go network poller](https://go.dev/src/runtime/netpoll.go)
- [Linux concurrency-managed workqueues](https://docs.kernel.org/core-api/workqueue.html)
