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
```

Set `EMBED_RELEASE` and/or `EMBED_BASELINE` to **absolute paths** to locally
built, ABI-compatible Luthr shared libraries to include those revisions.
Use the same toolchain, configuration and compiler options. The runner
loads each library into the same Luthr host binary and checks where
`lua_resume` resolved. See the [build guide](building.md) for prerequisites.

The runner rotates launch order across fresh processes and pins the
entire process to a common mask for each case. `EMBED_SAMPLES` accepts
1 to 999 samples (default 5) and `EMBED_CALLS` accepts 4 to 10,000,000
calls per reader (default 50,000). `EMBED_SUITE` selects `all` (default),
`serial`, `concurrent` or `memory`. Each reader performs 1,000 untimed
warmups before a full collection. Both runtimes use seed zero,
`luaL_alloc` and the selected collector. Each VM preloads its own policy.

## Work

Serial runs pin to one CPU. They use /42 on heaps of 64 or 16,384 routes
under both incremental and generational collection. Each fresh call
creates a coroutine, anchors it with a registry reference, installs a
10,000-instruction count hook, loads the function, prepares arguments,
resumes, validates and copies the result, pops it and releases the reference.
The hook models installation and instruction counting. The lookup normally
finishes before the hook fires.

| Operation | Measured input |
| --- | --- |
| constant | No argument, fixed generation and answer |
| lookup | Path string passed by the host |
| eager | Transaction plus seven fields, each a table with full userdata and a named metatable |
| lazy | Transaction and on-demand creation of the accessed fetch field |

Both transaction forms call a C method to retrieve the path. Only the
synthetic fetch field has behavior. The **reuse** control runs only the
lookup operation. It keeps a rooted coroutine, reinstalls the hook and
uses `lua_pcall` in place of `lua_resume`.
These handlers never expose the executing coroutine. This control does
not establish that arbitrary yielding or stateful handlers can be reused.

## Host concurrency

The runner takes the first three CPUs in the allowed affinity set, or
all available CPUs if fewer. It varies the reader count from one up to
that CPU count. All varied-key lookups use this whole mask, including
the one-reader case. The refresh and fixed-key eager controls run only
at the maximum reader count. The eager control uses `/42`.

The shared host holds a mutex across the call whenever multiple readers
or a writer use the VM. The separate control creates a fresh coroutine
per call in an independent VM per reader. The Luthr idle control creates
a scheduler and follows the shared host's locking rules.

Two Luthr-only SDK cases register the lookup function once
for all readers or once per reader on one shared VM. These calls use the
SDK's protected callback boundary and copy out plain data. They exclude
transaction objects and host hooks. The single registration admits up to
the reader count and grows its set of coroutine stacks on demand. The
per-reader case measures the same shared-heap work with separate registrations.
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

## Output files and units

Each run creates a directory under `build/release/benchmarks/embed/`.
`metadata.json` records hashes, compiler, config, sample count and affinity.
`samples.tsv` contains raw nanoseconds, counts and heap bytes, plus each
attempt's status. Individual output files use case number, runtime and
sample number. A failed sample suppresses the entire cell's summary.

* Service time includes admission, host lock waits and result copying.
  Path formatting and independent answer checks are outside that timer.
  Percentiles pool all readers within one process. `summary.tsv` reports
  medians across processes, including the median of process p99s.
* Throughput divides checked reads by elapsed time from release through
  all joins, including any outstanding builds. CPU per read includes
  all process threads and a final full collection. Heap counts come from
  Lua after full collections and exclude memory used only by the C harness.
* Host wait counts timed mutex acquisition on reads. SDK queueing is
  included in latency, with admission retries counted separately. The
  latest generation observed during the loop can lag the final check.
  Publication time starts when the writer begins a call and includes
  admission, build and publication. It excludes time awaiting the signal.
* Memory runs substitute the same counting realloc allocator in both
  hosts. Counts are backing allocator requests, including reallocations,
  with the full requested sizes. The separate `sweep` diagnostic wraps
  Luthr's static sweep scanner and counts records during the timed window.
  Neither instrumented timing is a production comparison.
