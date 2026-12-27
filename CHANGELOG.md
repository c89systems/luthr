# Changelog

## Unreleased

### Added

- Linux AArch64, Linux ARMhf and Apple Silicon now generate native code for
  eligible callback bodies, numeric and table loops, conditional traces
  and calls. Portable execution remains available when the host restricts
  executable memory.
- Installed C and C++ hosts exercise both embedding APIs under memory
  and instruction limits with static and shared libraries.
- A Linux host checks concurrent synchronous callbacks with per-stream CPU
  limits and recovery from errors, timeouts and attempted yields.
- Standalone C embedding benchmarks for policy lookup, transaction
  construction, concurrent callbacks and snapshot publication.
- Headless Skynet, Big, Thread Ring, Ping Pong, Bounded Buffer, Snapshot
  and Mandelbrot comparisons across Luthr, Go, Rust, C# and Python.
- Policy Engine, Fairness, Wakeup Storm and Allocation Churn demos report
  round or probe latency. `make benchmark-suite` runs all eleven headless
  workloads.

### Changed

- Linux now uses the same integer remainder optimization as Apple Silicon
  for verified functions that return their argument after a power-of-two
  remainder check.
- Small table constructors outside scheduled tasks can use the same
  cached allocation path as host callbacks. Both reuse pages already
  enrolled for collection.
- Automatic scheduler sizing now admits up to two outer callbacks per
  managed slot. Native code can overlap even with one slot. Set
  `callback_limit` to one to serialize outer calls across registrations.
  Explicit limits and managed parallelism are unchanged.
- A callback registration with an entry limit above one now runs overlapping
  calls on separate reusable coroutines in the same VM. Hosts that rely on
  serialization must use zero or one and handle `BUSY`. Nested owner calls
  retain their coroutine and admission.
- Concurrent providers validate VM identity on the registration, avoiding
  contention with the first coroutine's stack updates.
- A light C `__index` followed by a light C method on its result can
  share one withdrawal from Lua execution. Both callbacks retain their
  own frames, hook boundaries and yield behavior.
- Registered callbacks reuse available native call frames when entering
  C on the provider thread, including nested calls from Lua.
- Shared collection pacing accounts for slots that start recycling private
  objects after serial initialization, without raising the shared heap limit.
- Registered callbacks can fill new private tables and bind a named
  metatable without reacquiring a managed slot for each field.
- Scheduled callbacks now allocate temporary objects in a private part of
  the shared heap and reclaim them together on return. Scheduler slots
  reuse empty pages with the built-in allocator.
- Shared collection now follows the busiest slot's private allocation
  turnover. C-only callback loops help finish active collections, and
  registered stacks cache more named registry bindings.
- Short string interning reads the bucket count directly from its shard
  and charges cached allocations on the calling stack. The collector
  prefetches upcoming object headers when marking batches of references.
- New coroutines initialize their stack gate once. Host entries share
  one constructor for cached and newly allocated stacks.
- Scheduled tasks can reclaim an idle stack directly after a wait.
  Channel calls use the userdata gate directly for single-slot storage.
- Minor collections can spread expensive sweeps across allocations
  when a single mutator would reach the heap goal before its first assist.
- Fresh host coroutines defer initializing unused stack slots and spare
  call frames until their first managed entry.
- Host coroutines can use a shared metatable's cached absence of `__gc`
  and `__newindex` when constructing private tables. Writes to unrelated
  interned keys preserve these entries under layout ownership.
- Short concatenations of integers and strings build the result directly
  without interning intermediate decimal strings.
- Registered callbacks reuse native stack bounds on each provider and
  give queued callers an ordered handoff with bounded bypass.
- Buffered channels with multiple slots can transfer scalar values under
  the userdata version counter when no call has released the gate to wait.
- On x86_64 Linux, hot integer `while` loops can run in native registers
  with guarded reads of captured variables and Lua floor division.
- Single-mutator VMs can space out collections when a small heap repeatedly
  frees short-lived objects. The pacer accounts for allocator reserve limits
  and spreads sweep work across allocations.
- Coroutines register pending allocation and table retirement batches
  with an atomic list insertion. Only individual removals lock the shard.
- Host coroutines allocate tables and userdata from local page slots
  and publish their collector headers in a single step.
- Native string pushes reuse short strings across changes of buffer address
  and can recover an interned string during concurrent sweep.
- Detached tasks register interruptible waits in an atomic slot. A
  channel peer can claim delivery without taking a second mutex.
- The collector can reclaim idle host coroutine stacks during the first
  sweep pass when they have no open captures and no other batch is active.
- Repeated host calls to short read-only Lua functions can reuse results
  after checking the arguments, captures and table entries against live
  values. The checks follow the coroutine across host thread handoffs.
- The VM can execute verified read-only functions in nested and tail calls
  under the caller's existing admission. Successful coroutine resumes can
  publish the top two results for direct C API queries.
- Bounded main-stack registry operations use one claim for the stack
  and its reference partition. Siblings can still release those references.
- Buffered channels can complete under the existing object gate when
  no waiter has released it. The VM dispatches managed light C functions
  directly through the C call path.
- Host coroutines initialize their inline stacks directly. Short-lived
  allocators help sweep near the heap limit, and workers return pooled
  table headers in batches that the owner can reclaim in constant time.
- Coroutines share package registry hints within a VM. Private nursery
  bookkeeping lives with the scheduled task, and the allocator can reuse
  empty host coroutine pages within its existing reserve.
- Guarded Lua calls from C validate adjacent array reads from the same
  table together, retaining individual slot checks and hook accounting.
- New objects initialize their GC marks before publication with a single
  store. Writes to small private host tables reuse the stack's ownership
  and age checks while the nursery remains private.
- Repeated host reads of an integer registry reference can reuse its
  validated slot location while observing the current Lua value.
- Instruction hooks keep their countdown on the executing coroutine.
  Other threads and signal handlers can request a new interval without
  modifying the live countdown.
- The main stack publishes inline host coroutines without locking the
  participant list. Scanners enroll pending coroutines in batches.
- Fresh host coroutines record the storage epoch at publication, avoiding
  a redundant update on first managed entry when the epoch is unchanged.
- Sweep workers detach idle, unreachable host stacks during the batch
  claim and use the page's stable mark stamp to identify major-GC survivors.
- `make test` defaults to Release and runs smoke tests and basic native
  performance checks. Full Linux suites and extended performance gates
  run in `make prerelease-hardening`. Demo benchmarks run separately.
- The scheduler uses local task queues, steals work from peers and gives
  tasks contending on one channel or table cell a temporary preference
  for the same worker.
- Concurrent callback registrations share an atomic admission limit and
  distribute their active roots across the VM's task shards.
- Native string pushes can reuse interned short strings when a host fills
  the same buffer with different keys.
- Host coroutines can reuse allocation caches across successive resumes and
  run guarded reads when the supplied parent has zero C call depth.
- Host tables created without size hints can store both array and hash keys
  inline and grow the hash in larger steps during private construction.
- Reused host stacks can reclaim private temporary tables and userdata
  together when a protected call returns during generational collection.
- Serial hosts can perform bounded major sweep work without waking idle
  scheduler threads. Marking and full collections still use available workers.
- Channels can transfer scalar values directly to queued receivers and
  refill a full buffer from a queued sender as the receiver drains it.
- The runtime keeps private allocation buffers on scheduled tasks, pools
  host coroutine storage and sweeps interned short strings by page.
- Coroutines allocate private page directories on demand. The collector
  returns dead inline stacks in batches and paces sweep work against
  the remaining heap allowance.
- Custom allocators can reuse two swept object pages between automatic
  collections. Full collections and allocator changes release the reserve.

### Fixed

- The scheduler clears an early wake notification before another carrier
  can resume the queued task. A completed task can no longer leave a stale
  wake count visible to other tasks polling for work.
- Callback registrations stay live while a provider is attempting admission,
  including the interval before it acquires a coroutine stack.
- Compiled loops now pass the correct boolean to C callbacks when a Lua
  comparison evaluates to false.
- Automatic parallelism counts available logical CPUs, including SMT
  siblings, subject to CPU quotas and worker limits.
