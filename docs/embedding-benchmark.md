# Embedding a policy lookup

`make benchmark-embed` builds a C host on native Linux and compares the
pinned Lua 5.5.1 reference library with Luthr. This is a standalone model
of synchronous policy evaluation. It does not contain a proxy, network,
request parser, TLS, or a production binding. Its throughput measures a
closed loop of checked lookups.

## Run

```sh
make benchmark-embed
EMBED_SUITE=serial EMBED_SAMPLES=5 EMBED_CALLS=50000 make benchmark-embed
EMBED_SUITE=contention make benchmark-embed
```

Set `EMBED_RELEASE` or `EMBED_BASELINE`, or both, to the paths of locally
built, ABI-compatible Luthr shared libraries to include those revisions.
Use absolute paths because the runner starts in the build tree.
Keep the toolchain, configuration and compiler options the same. All Luthr
revisions use the same host binary. Upstream Lua uses its own host.
See the [build guide](building.md) for prerequisites.

### Standalone serial executor

On native x86-64 GNU/Linux, the experimental standalone executor exposes
the Lua C ABI from a single-thread-only library built from the pinned Lua
sources and a serial runtime overlay. It classifies eligible straight-line
functions at load time. The ordinary interpreter handles hooks, metamethods,
and calls whose arguments require the general path.

A verified single-operation integer function can return directly through
the Lua call ABI, including when a host supplies the allocator. Larger
straight-line functions can evaluate supported integer operations and table
reads in call-local registers when executable pages are unavailable. Each
call reads the live arguments. Noninteger operands, metamethods and Lua
errors use the VM. These paths allocate no executable pages.

For states using `luaL_alloc`, the standalone compiler lowers eligible
integer expressions and short callbacks directly to x86-64 instructions,
following the guarded execution used by the
[loop compiler](../src/runtime/ljit_x86_64.c). Each call reads its current
arguments and captures. Callback writes are staged within the call and
committed with the normal GC barriers after its guards pass. Hooks and
aliased captures use the interpreter for these callbacks. The compiled
function owns one read-execute page until collection.
`LUTHR_SERIAL_NATIVE_PAGES` sets the per-state limit at configure time. It
defaults to 32 pages, accepts up to 256, and accepts zero to disable
machine-code generation. When a host supplies an allocator, the state
reaches its limit, or executable mappings are unavailable, a prototype
uses the portable execution paths where eligible and the interpreter for
the remaining cases.

Verified straight-line table reads can share the same executable-page
budget. The generated code probes live hash storage and in-bounds array
slots, then transfers its fixed set of results from call-local registers.
Missing keys, type changes, and hook boundaries use the portable read
executor or the Lua interpreter.

The standalone compiler can also lower an integer `for` loop with a
straight-line body, including fixed-argument calls. The loop shares the
same executable-page budget and keeps its live values on the Lua stack.
Native calls use the usual C frame and return path. A hook, unsupported
call target, or failed type guard transfers execution to the exact next
Lua instruction. Float loops use the interpreter.

Straight-line integer arithmetic loops can also use a C execution path
with custom allocators and with native code generation disabled. This path
uses the original stack slots and integer arithmetic rules. With a count
hook installed, it accounts for each executed Lua instruction and returns
to the interpreter before the next hook is due. Hooks can yield or change
live locals before execution continues.

When a loop updates one integer value by an affine expression followed
by a positive constant modulus of at most `INT_MAX`, the executor can
compose the update in logarithmic time. It checks every intermediate
range for Lua integer overflow before folding a batch and runs the final
iteration's arithmetic to restore its live slots. The active hook budget
bounds the batch. Each fold uses the current values and loop bounds.

An integer-controlled loop with independent floating-point expressions
feeding one accumulator can evaluate eight iterations at a time with SSE2.
It applies accumulator updates in the original order and publishes the
last completed iteration's values before resuming the interpreter.
The plan and intermediate values live in the active C frame. Leftover
iterations, installed hooks, enabled floating-point traps, and unsupported
operands use the interpreter.

A short integer-controlled loop can use a plan for existing table fields
and arithmetic. The executor reads live fields and can inline a Lua
`__index` handler whose effects are limited to computing a result.
Failed guards and calls with observable effects resume Lua at the
corresponding operation. Installed hooks use the interpreter.
An integer array lookup followed by a short-string field read can share
one guarded step. Both reads use the current table contents.
[Field-loop plan bounds](runtime-contract.md#standalone-field-loop-plans)

A numeric loop that fills array slots with records of up to eight distinct
short-string keys can build a temporary hash layout and reuse it during
that run. Each row is a fresh table with its values computed from the
current index. The layout uses Lua's normal insertion and collision rules
and lives only in the executing C frame. Array growth returns to the
ordinary store path. When an allocation needs a collection, the
interpreter resumes with the new empty table and runs the original field stores.
[Parallel runtime record fills](../src/runtime/ltable.c)

A numeric `for` loop can inline a fixed-argument closure call that only
updates an integer upvalue. The executor verifies the live closure and
aliasing before running a batch of calls. It keeps the upvalue and the
argument in registers and writes back the caller's stack at the batch
boundary. Addition and subtraction can reduce an affine batch directly
using Lua's wrapping integer arithmetic. This also works for states with
custom allocators. Debug hooks, noninteger operands, and observable aliases
use the regular call path.

Protected calls can return directly from a verified forward bytecode path
that only computes results in temporary registers. A path that needs a
call, metamethod, error handler, or debug hook enters Lua's protected
interpreter with the original arguments.

Short callbacks invoked through the Lua C API can use a portable plan
for forward branches, raw field reads, integer arithmetic, and guarded
`assert` calls. Capture writes apply when the callback completes. A
failed guard uses the ordinary Lua call to preserve any errors, yields,
or other effects. [Callback plan bounds](runtime-contract.md#standalone-callback-plans)

Unaligned integer and string binary records use a bounded encoder and
decoder for `string.pack` and `string.unpack`. Each call reads its current
format and arguments. Alignment, numeric coercion, and format errors use
the general Lua codecs.

Each call to `os.date` with a table format converts its timestamp and
fills a fresh table with inline hash storage. The standalone runtime can
reuse the field positions and collision chains for that table shape.
The table keeps its initial inline hash storage through resizes until
collection. Table mutations and growth use the regular Lua table
operations. [Date table layout policy](runtime-contract.md#standalone-date-table-layout)

Unsized tables created through the Lua C API start with one inline hash
slot. The first keyed entry can share the original table allocation.

Lua patterns select the byte predicate once per greedy repetition. A
single excluded byte uses a bounded delimiter scan. When that run is the
entire `string.gmatch` pattern, the iterator skips delimiters and scans
directly to the end of the next match. Other patterns retain Lua's capture,
backtracking, and recursion-limit behavior.

Integer-to-string conversion, integer writes, and plain decimal
`string.format` conversions use direct decimal encoding. `tonumber`
parses short signed decimal strings from their current bytes. On glibc,
short writes that fit in a regular file's fully buffered byte output
area append under a single stdio lock. Writes that require a flush or
an argument check use the ordinary per-argument path. Line reads consume
the locked stdio buffer in chunks. Refills use stdio, and line reads share
the stream position with numeric reads, byte reads, and seeks.
[glibc buffered byte writes](https://codebrowser.dev/glibc/glibc/libio/fileops.c.html#1197)

The standalone C API reads argument types and values directly from the
current frame. Named userdata checks and metatable assignment use the
live registry entry. Registry misses still resolve through Lua's normal
lookup, including any `__index` metamethod.
For synchronous protected calls to C functions without a message handler,
the jump boundary enters the C frame directly. Errors use the same stack
recovery as other protected calls. This preserves the thread-local native
stack budget through nested C and Lua calls.

The package loader uses the live module-name string as the table key
when it matches the C API name. Each `require` reads the current registry
and runs the configured searchers and loader when the loaded entry is nil
or false.
Debug info queries decode the requested fields once and use that selection
to assemble the Lua result table.
Count-only tracing saves the instruction's program counter and decrements
the remaining count directly. The hook dispatcher runs when the count
expires or another hook mode is active.

Source and binary loads use temporary roots for the unfinished closure
and the first eight strings. Larger loads use a table for overflow.
The collector sees active loads during reader reentry and emergency
collection. A small source function can search its own constant vector
before it needs a hash index. Both loaders consume the current reader's
bytes, and each load produces its own closure and prototype.

Fixed-argument math functions read numeric values and write results directly
in the active C frame. String coercion and invalid arguments use the regular
Lua library checks.

The standalone coroutine library reserves stack space and transfers
arguments or results together when both stack sizes suffice. A coroutine
suspended at an ordinary Lua call can deliver its resume values and
continue directly in the caller's frame. For an unhooked call or tail call
to the builtin `coroutine.yield` in the coroutine's outermost Lua frame,
the interpreter leaves the usual suspended C frame and returns to
`lua_resume` directly. Hooks, native continuations, deeper calls, and
interrupted metamethod or close operations use the full resume path.

The standalone runtime uses the state's allocator by default.
`LUTHR_SERIAL_ARENA_KIB` and `LUTHR_SERIAL_HOST_HEAP_KIB` both default to
zero. Set a positive value when configuring the build to enable that
allocation layout. Set both options to zero to use the state's allocator
in a build directory that previously enabled either arena.

With `LUTHR_SERIAL_ARENA_KIB` enabled, states using `luaL_alloc` can
allocate short strings, small tables, userdata and coroutine objects
from a bounded arena. It uses size classes, as in the
[parallel runtime's page allocator](../src/runtime/lmem.c). A freed slot
becomes available to its size class after collection. Live objects keep
their addresses, and allocations outside the arena use the normal Lua
allocator. The arena reserves storage on demand and belongs to the state,
including all its coroutines. Switching to a custom allocator routes new
allocations through it. The state releases its arena at close.
`LUTHR_SERIAL_ARENA_KIB` accepts multiples of 4 up to 256 KiB per state.
The allocation directory is separate. Lua's live-byte count includes occupied
objects. Process memory measurements include the arena's unused space.

With `LUTHR_SERIAL_HOST_HEAP_KIB` enabled, states created with a custom
allocator can group small objects and buffers in 4 KiB pages obtained
through that allocator. Each allocation tag uses
one active page. An object keeps its address, and each page returns to the
host when its last block is freed. The state starts provisioning pages when
its logical heap reaches 32 KiB. If the allocator denies a page or the
state reaches its page budget, requests use individual host allocations.
String objects share the same page budget as other objects. External string
contents still use their supplied allocator. The state chooses its
allocation layout at creation. Replacing the host allocator preserves that
layout and forwards future backing allocations and frees to the new callback.

`LUTHR_SERIAL_HOST_HEAP_KIB` accepts multiples of 4 up to 2048 KiB per state.
The budget covers page storage. Each state also has a page directory with
one pointer per Lua allocation tag. Individual blocks from the page
allocator carry a 16-byte prefix on this target. Lua reports logical
allocation sizes.
The host allocator accounts for physical pages, metadata, and individual
blocks.

The collector shares a protected entry across finalizers within the
current GC work budget. Each finalizer is looked up at the time of its
call. An error unwinds and reports its warning before the collector
resumes finalization. C reference allocation and release update the
reference table's live links directly when they are array entries.

```sh
cmake --build build/release --target check_serial_machine --parallel 1
EMBED_SAMPLES=7 EMBED_CALLS=120000 cmake --build build/release --target benchmark_serial_machine --parallel 1
```

The check runs the official Lua suite, exercises compiled loops, count
hooks, the native call boundary and named metatable lookup, and verifies
allocator accounting through coroutine and table growth, collection,
allocator replacement, and backing-page refusal. The benchmark uses the
same C host source for both libraries, keeps every case on one CPU and adds
varied-key cases for lookup, eager and lazy calls. Raw results go under
`build/release/benchmarks/serial-machine/`.

The runner reads each shared library once. Within a sample it writes each
image in turn to the same temporary file, verifies its SHA-256 digest and
starts the host. The host checks that `lua_resume` came from that file.
This reduces timing differences caused by each library occupying its own
set of file-backed pages. Samples cycle through up to five files in the
results directory, starting with the first file for each case. The runner
removes them on exit. Staging is outside the timers. The statically linked
`sweep` diagnostic skips staging.

The runner rotates launch order across fresh processes and pins the
entire process to a common mask for each case. `EMBED_SAMPLES` accepts
1 to 999 samples (default 5) and `EMBED_CALLS` accepts 4 to 10,000,000
calls per reader (default 50,000). `EMBED_SUITE` selects `all` (default),
`serial`, `concurrent`, `memory` or the separate `contention` diagnostic.
`all` runs the first three suites. Each reader performs 1,000 untimed
warmups before a full collection. The host warms the readers one at a
time before starting any provider threads. Both runtimes use seed zero
and the selected collector. Timing runs use `luaL_alloc`. Each VM preloads
its own policy.

## Work

Serial runs pin to the lowest numbered CPU in the allowed affinity set.
To repeat the serial suite on a different core, select an allowed logical
CPU with `taskset`, for example `EMBED_SUITE=serial taskset -c 4 make benchmark-embed`.
Pinning controls placement. Frequency scaling and work on a sibling hardware
thread can still change absolute timings.

Serial cases use `/42` on heaps of 64 or 16,384 routes
under both incremental and generational collection. Each fresh call
creates a coroutine, anchors it with a registry reference, installs a
10,000-instruction count hook, loads the function, prepares arguments,
resumes, validates and copies the result, pops it and releases the reference.
The hook models installation and instruction counting. The lookup normally
finishes before the hook fires.

For a single reader without a writer, the host runs the loop on the
calling thread. With multiple readers or a writer, the host starts a
thread per reader and one for the writer if present. Warmup still runs on the
calling thread. The timed loop starts after all workers are ready.

| Operation | Measured input |
| --- | --- |
| constant | No argument, fixed generation and answer |
| lookup | Path string passed by the host |
| eager | Transaction plus seven fields, each a table with full userdata and a named metatable |
| lazy | Transaction and on-demand creation of the accessed fetch field |

Both transaction forms evaluate `lookup(txn.sf:path())`. Each object
stores its path in a full userdata at index 1. In the eager case the host
builds the whole transaction before entering Lua. In the lazy case a C
`__index` method builds and stores `sf` on first access. Both cases then
call the same C method to read the path. Only `sf` has a fetch method.

The serial **reuse** control runs lookup, eager and lazy with the same
route counts and collectors as their fresh counterparts. It keeps one
coroutine rooted across calls, reinstalls the hook and uses `lua_pcall`.
Each eager or lazy call still builds a new transaction. The timing
difference includes the cost of switching from `lua_resume` to
`lua_pcall` as well as coroutine creation and registry bookkeeping.
These handlers never expose the executing coroutine. Reuse requires
separate consideration for yielding or stateful handlers.

### Comparing with HAProxy

The HAProxy HTTP sample-fetch binding can reuse a Lua context within a
stream. It calls `lua_resume` with the parent state even on reuse. Its
`hlua_txn_new` builds an unsized table, stores native userdata at key
zero and adds the transaction fields with raw stores. The route fetch
also calls the proxy's `txn.sf:path()` binding. The shared-state lock
covers execution, including any immediate resumes after forced hook
yields. Preparation and result handling have their own lock scopes.

Use the eager case to study transaction construction and the reuse case
to estimate the cost of the coroutine lifecycle. Measure HTTP throughput
and latency in the proxy itself. See
[concurrent stream callbacks](embedding-policy.md#concurrent-stream-callbacks)
for the host ownership and error-handling requirements.

## Host concurrency

Concurrent cases use 16,384 routes and generational collection.
The runner takes up to three logical CPUs in ascending order from the
allowed affinity set. It varies the reader count from one up to that CPU
count. All varied-key lookups use this whole mask, including the one-reader
case. The refresh and fixed-key eager controls run only at the maximum
reader count. The eager control uses `/42`.

All threads in a process share its mask. The OS can schedule two readers
on sibling hardware threads of one core. For repeatable comparisons,
check the `cpus` column in `samples.tsv` and the core mapping from
`lscpu -e=CPU,CORE,SOCKET`. Restricting affinity to one CPU also reduces
the maximum reader count to one.

| Mode in `summary.tsv` | VM and call boundary | Upstream comparison |
| --- | --- | --- |
| `fresh` | Shared VM, fresh coroutine and `lua_resume` | Yes |
| `reuse` | Shared VM, one rooted coroutine and `lua_pcall` | Yes |
| `separate` | Independent VM per reader, fresh coroutine and `lua_resume` | Yes |
| `idle` | Shared VM with a scheduler, same calls as `fresh` | Luthr only |
| `registered` | One shared VM and one lookup registration for all readers | Luthr only |
| `per-thread` | One shared VM and a lookup registration per reader | Luthr only |

In `fresh`, `reuse` and `idle`, the host holds a mutex across the call
whenever multiple readers or a writer use the VM. This includes preparing
arguments, consuming results and releasing any registry reference.
The concurrent fixed-key eager control runs in `fresh` and `separate` only.

The `registered` and `per-thread` cases use the SDK's protected callback
boundary and copy out plain data. They exclude transaction objects and
host hooks. The shared registration grows its set of coroutine stacks
on demand.
The host sets scheduler parallelism and each registration's entry limit
to the reader count. It allows one more outer callback than readers.
These cases measure explicit limits. See the [embedding guide](embedding-policy.md)
for automatic sizing.

In refresh cases, one additional provider thread builds four new immutable
snapshots. The first reader signals it every quarter of its workload,
beginning at call zero. The serialized host uses the same mutex for writes.
The SDK uses a dedicated writer registration. A single assignment publishes
the generation and all routes. Each lookup checks the generation encoded
in its result, the requested key and monotonicity on that reader. A final
lookup per reader must see generation four. Independent VMs have no
shared publication and are omitted here.

### Diagnosing host mutex contention

`EMBED_SUITE=contention` repeats the concurrent cases where readers
take the host mutex. This includes a single reader with a writer when
affinity allows only one CPU. Separate host binaries record the mutex
wait for each read using the existing clock samples. Storing these
measurements between reads can change scheduling. Compare runtimes
within this suite and use the ordinary concurrent runs for performance
decisions.

The diagnostic adds three columns to `summary.tsv`. Each reports the
median of the process samples.

| Column | Computation within one process |
| --- | --- |
| `wait_p99_ns` | 99th percentile of reader mutex acquisition times |
| `outside_wait_p99_ns` | 99th percentile after subtracting each read's own wait from its elapsed time |
| `tail_wait_pct` | Percentage of total elapsed read time spent acquiring the mutex among reads at or above the process's end-to-end p99, including ties |

Time outside acquisition includes host work, unlocking and any scheduling
delays. The two component percentiles can come from different reads and
need not add up to the end-to-end p99. The raw sample includes both
percentiles and the sums `tail_wait_ns` and `tail_service_ns` used for
the percentage. Writer waits are excluded.

## Output files and units

Each run creates a directory under `build/release/benchmarks/embed/`.
`metadata.json` records the compiler, config, sample count, affinity
and number of temporary library files (`library_slots`). The `revision`
field identifies the checkout's HEAD at run time. Use `sha256` to identify
the exact libraries, hosts, policy and runner, including local builds
made before a commit.

`samples.tsv` contains raw nanoseconds, counts and heap bytes, plus each
attempt's status. Individual output files use case number, runtime and
sample number. Case numbers follow the selected suite's iteration order.
Match runs by workload columns and CPU mask when comparing different
suites or revisions. A failed sample suppresses the entire cell's summary.

* Each reader times the entire call, including admission, host lock waits
  and result copying. Path formatting and independent answer checks are
  outside that timer. The host sums elapsed times across readers in
  `service_ns`, so overlapping calls can make this exceed `wall_ns`.
  It pools individual read latencies to compute `p50_ns` and `p99_ns`.
  In `summary.tsv`, `mean_ns` is the median of `service_ns / completed`
  across processes. The percentile columns report the median of each
  process percentile.
* `requests_s` is `1e9 * completed / wall_ns`. The wall clock covers
  the entire reader loop, including path formatting and answer checks.
  With multiple threads it runs from release through all joins, including
  any outstanding snapshot builds. `cpu_ns_per_call` is
  `(cpu_ns + final_gc_cpu_ns) / completed`. It includes all process
  threads and the final full collection and heap measurement.
  `heap_before` and `heap_after` sum Lua's byte counts across all VMs
  after full collections. They exclude memory used only by the C harness.
* `host_wait_ns` sums time spent acquiring the host mutex on reads.
  `wait_ns_per_call` summarizes the average wait per read. For each raw
  sample, `(service_ns - host_wait_ns) / completed` gives the mean time
  outside mutex acquisition, including host work and unlocking. Only the
  contention diagnostic pairs each read with its own wait. Compare
  end-to-end p99 alongside throughput when readers share a VM.
* SDK queueing is included in latency. The raw `busy` column sums reader
  admission retries.
  The writer retries a busy call inside its publication timer. Its retries
  do not contribute to `busy`. The raw `latest_read` column reports the
  highest generation seen by any reader during the loop. The per-reader
  generation checks after the final collection are outside the timers.
  The raw `publish_ns` sums writer call times and `max_publish_ns` gives
  the longest writer call. Each includes admission, building and publishing
  the snapshot and consuming the result. Time awaiting the signal is
  outside the writer timer.
* Memory runs cover all four fresh operations and reused lookup with
  16,384 routes and generational collection. Both hosts use the same
  counting allocator. It counts successful nonzero allocations, including
  reallocations, at their full requested sizes. The host resets these
  counters after warmup and reads them before the final collection.
  The separate `sweep` diagnostic sums the work counts passed to Luthr's
  static sweep scanner during the timed window. A page claim counts
  pages inspected.
  A deferred list of detached stacks counts as one at entry when the
  scanner takes the entire list as a unit. The scanner determines
  the actual number of slots or stacks later, so `sweep_records` cannot
  tell you how many objects the collector freed.
  Neither instrumented timing is a production comparison.

## Reading a CPU profile

A whole-process profile includes VM setup, warmup, collections, shutdown
and sorting the latency samples. The host sorts after both the reader
loop and the final collection. Sorting costs can appear prominently in
`perf report` even though they contribute to neither `wall_ns` nor
`cpu_ns_per_call`.

The two runtimes can also pay for earlier allocations at different
points in a read. For example, Luthr can assist the collector while
[creating a coroutine](parallel-state-design.md#host-coroutines-and-guarded-reads).
In a lazy read, the host creates the transaction before entering Lua,
but the C callback creates the fetch object inside `lua_resume` or
`lua_pcall`. Compare the complete read when assessing a change to
either phase.

## Comparing close results

For an uninstrumented comparison, use `metered=0` from the ordinary
serial or concurrent suite. Within one run, pair rows in `samples.tsv`
by `case` and `sample`. Check that both runtimes succeeded on the same
CPU mask and completed the same number of reads. Keep failures visible
and rerun incomplete cases before drawing a conclusion.

For each pair, divide Luthr's `service_ns / completed` by the reference
runtime's value. A ratio below one means lower mean read latency.
Report the median paired ratio and how many pairs favored each runtime
for that workload. Dividing two medians in `summary.tsv` loses the pairing.
Check throughput and end-to-end p99 separately. A faster mean can coincide
with longer waits for the host mutex. Use the
[contention diagnostic](#diagnosing-host-mutex-contention) to investigate
that tradeoff.

### Reproduce a paired comparison

From the checkout that produced the samples, pass the results directory
printed by the runner to `tools/compare-embedding.py`. For example, with
`RESULTS` set to that directory, run

```sh
python3 tools/compare-embedding.py "$RESULTS"
python3 tools/compare-embedding.py --reference baseline "$RESULTS"
```

The default reference is upstream Lua. Use `baseline` or `release` only if
the run included that library. These comparisons also cover Luthr-only
modes. The tool accepts ordinary `all`, `serial` and `concurrent` runs and
excludes metered cases. It checks the expected pairs against the runner's
case list and rejects missing, failed or mismatched samples.

Each TSV row reports the median paired ratios of mean read latency, p99
and elapsed time for equal work. Lower is better for all three.
`mean_wins` counts pairs in which Luthr had lower mean latency. Ties
remain in `pairs`. Pass several directories to pool pairs within each
workload. Each pair stays within its original run. The suite, affinity,
calls per reader, platform, build settings and file hashes must match.
