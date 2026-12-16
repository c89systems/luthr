# Native Linux runtime comparison

This series runs the existing [C embedding host](../../../docs/embedding-benchmark.md)
and [seven demos](../../README.md) unchanged. It measures standalone policy
calls and local computation. It provides no HTTP, proxy or network results.

The starting branch was `6077974`, with the same runtime as `ab4903c`.
The candidate is `d0d0d94`. Development trials used worktree builds. Use the
recorded executable and library hashes to distinguish them from their Git
parent. Keep the [guest results](../2026-12-16-embedding/README.md) separate.

## Runtime decisions

* Automatic parallelism starts with visible logical CPUs and applies the
  rounded-up quota and worker ceiling, including space for a spare. A tested
  pair of SMT siblings gets two slots. A worker ceiling of four on twelve
  CPUs leaves three slots. Explicit parallelism still takes precedence.
  [Go's sizing inputs](https://pkg.go.dev/runtime#GOMAXPROCS) include the
  same hardware and operating system signals. Luthr retains its startup
  sizing contract.
* Scheduled channel senders and receivers have separate FIFO queues.
  For scalars the runtime can complete a waiting receive directly or use a
  freed ring slot for a blocked sender under the same lock, as in
  [Go channels](https://go.dev/src/runtime/chan.go). A stop observer
  prevents this transfer. Collectable messages stay on the rooted path.
  A completed handoff retires the wait before scheduling the peer.
* A saturated ring still has a single serialization point. On repeated
  conflicts the scheduler uses the existing temporary carrier preference
  for writers. The preference expires and leaves native calls, pins, stops
  and resource wakeups eligible. This uses the contention principle in
  [Avoiding Scalability Collapse by Restricting Concurrency](https://arxiv.org/abs/1905.10818).
  There is no global reduction of the CPU budget. Throughput on a single
  busy channel can flatten while unrelated work continues to use other slots.
* Unscheduled coroutines no longer carry a private nursery's inline roots,
  index and page directory. The admitted task owns them through suspension.
  Finishing a task closes its nursery before a close handler can run more Lua.
  Ordinary reachable coroutines keep their own stacks and identity.
* After bootstrap, pooled interned strings participate in the allocator's
  page sweep. A minor collection can skip mature pages. A dead short string
  must leave its weak bucket before its slot can return to the allocator.
  A busy bucket uses the page retry path. This extends the existing page
  design, with [Go's span sweeping](https://go.dev/src/runtime/mgcsweep.go)
  as a reference.
* Small mixed tables can place both parts beside the header. The host can
  enroll its first allocation batch under a bounded claim if the shard is
  immediately available. Contention, page refills and collection assistance
  use full admission. A committed, guarded read call publishes up to two
  top-relative result observations. The traced stack remains authoritative.
  A stack claim invalidates the observations before mutation, including append.


## Embedding results

[Six interleaved rounds](embed/summary.tsv), each with 30,000 checked calls
per reader, compared Lua 5.5.1, the starting build and the candidate. Each
number below is the median across process means, in ns per call, lower is
better. The candidate improved all 20 serial medians by 4.1–32.5% and
**lost all 20 to upstream**. The protected lookup control reuses a coroutine
and cannot replace the fresh lifecycle.

| Operation · GC · routes | Start | Candidate | Lua |
| --- | ---: | ---: | ---: |
| constant fresh · incremental · 64 | 499.5 | 414.5 | 246.4 |
| lookup fresh · incremental · 64 | 441.9 | 380.7 | 206.2 |
| eager fresh · incremental · 64 | 1887.4 | 1703.4 | 1094.7 |
| lazy fresh · incremental · 64 | 1165.1 | 1098.5 | 579.7 |
| lookup reuse · incremental · 64 | 82.0 | 77.9 | 62.3 |
| constant fresh · incremental · 16384 | 836.2 | 564.5 | 261.9 |
| lookup fresh · incremental · 16384 | 834.9 | 603.3 | 273.9 |
| eager fresh · incremental · 16384 | 2376.7 | 1980.5 | 1231.3 |
| lazy fresh · incremental · 16384 | 1493.6 | 1233.6 | 611.5 |
| lookup reuse · incremental · 16384 | 80.5 | 75.1 | 62.1 |
| constant fresh · generational · 64 | 484.4 | 416.6 | 128.1 |
| lookup fresh · generational · 64 | 513.5 | 461.8 | 144.2 |
| eager fresh · generational · 64 | 2238.7 | 2104.8 | 874.9 |
| lazy fresh · generational · 64 | 1386.3 | 1264.4 | 379.9 |
| lookup reuse · generational · 64 | 81.8 | 78.5 | 62.1 |
| constant fresh · generational · 16384 | 277.7 | 249.4 | 127.8 |
| lookup fresh · generational · 16384 | 311.2 | 284.7 | 142.8 |
| eager fresh · generational · 16384 | 1546.6 | 1421.6 | 925.8 |
| lazy fresh · generational · 16384 | 990.3 | 933.4 | 428.1 |
| lookup reuse · generational · 16384 | 80.7 | 75.5 | 63.1 |

The [memory runs](embed/samples.tsv) with the allocator meter enabled
showed a reduction in requested bytes per call from 2,790 to 2,274 for
fresh lookup and 4,220 to 3,448 for eager construction. These counts
measure allocation traffic. Retained heap and final GC CPU are separate
fields. Some pauses got worse. On the large generational heap, the median
of process p99s rose from 2,866 to 2,991 ns for fresh lookup and from
15,244 to 15,990 ns for eager. Upstream recorded 191 and 1,363 ns.

The [historical run](trials/historic/summary.tsv) used four rounds and
the same candidate library. In that run only, `release` is v0.0.4 and
`baseline` is cfa5674.

| Operation · GC · routes | v0.0.4 | cfa5674 | Candidate | Lua |
| --- | ---: | ---: | ---: | ---: |
| lookup fresh · incremental · 16384 | 1927.3 | 1833.0 | 601.1 | 276.2 |
| eager fresh · incremental · 16384 | 7176.3 | 6557.7 | 1971.9 | 1214.0 |
| lookup fresh · generational · 16384 | 924.5 | 634.1 | 289.6 | 143.5 |
| eager fresh · generational · 16384 | 5151.5 | 4753.4 | 1417.6 | 921.7 |

### Shared state and independent VMs

Throughput rose against the starting build in 24 of 25 concurrent-suite
cells, including the one-reader controls. A single registration with two
readers fell 2.1%. Per-reader registrations on a shared VM improved from
2.049 to 2.167 million reads/s with three readers and from 1.310 to 1.449
million with four publications. The shared eager host improved from 431k
to 474k calls/s, but p99 increased from 59.9 to 103.3 µs. Upstream reached
578k calls/s and 65.4 µs. The shared fresh host locks around the whole
call. The SDK controls use different semantics and omit hooks.

The [wider run](wide/summary.tsv) used the same host and libraries as
the six-round run. The standard runner caps its mask at three. Here each
process used CPUs 0 through N−1 for N readers. Invoke the host with
`tests/e2e/embed.lua lookup MODE N 15000 16384 1 UPDATES 0 generational`.
Launch order rotated through three rounds for the common cases and four
for SDK cases. Values are median million reads/s, higher is better.
[Samples](wide/samples.tsv) include each mask and status.

| Readers and CPUs | 1 | 2 | 4 | 6 | 8 | 12 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| separate · baseline | 1.74 | 2.87 | 7.24 | 10.48 | 8.76 | 11.40 |
| separate · luthr | 1.83 | 2.92 | 6.73 | 10.09 | 9.12 | 12.01 |
| separate · upstream | 3.22 | 4.81 | 11.26 | 15.60 | 12.13 | 17.74 |
| fresh · baseline | 1.74 | 1.11 | 0.97 | 1.05 | 0.86 | 0.87 |
| fresh · luthr | 1.84 | 1.05 | 1.04 | 1.10 | 0.91 | 0.90 |
| fresh · upstream | 3.17 | 1.64 | 1.78 | 1.68 | 1.52 | 1.36 |
| per-thread · baseline | 1.75 | 1.33 | 2.29 | 2.60 | 2.59 | 2.94 |
| per-thread · luthr | 1.80 | 1.39 | 2.50 | 2.68 | 2.73 | 3.13 |
| per-thread + refresh · baseline | 0.38 | 0.72 | 1.34 | 1.95 | 2.16 | 2.70 |
| per-thread + refresh · luthr | 0.38 | 0.79 | 1.56 | 2.16 | 2.56 | 2.94 |

Independent VMs scaled 6.6× from one to twelve. Separate registrations
on one VM scaled only 1.75× in steady state, with a dip at two. The
candidate trailed the starting build at four and six readers on separate
VMs and at two readers on the shared fresh host. The
serialized fresh host lost throughput with multiple readers on both
runtimes. Refresh builds four snapshots regardless of reader count, so
the cost per read falls as readers increase.

### Hardware counters

[User-space counts](pmu.tsv) per checked call, given as
**start / candidate / upstream**. Medians of three whole-process
`perf stat` runs on CPU 0 with the large heap. Counter sets ran at
least 99.5% of the enabled time. The memory events ran separately once.
The process totals include setup, warmup, timers, formatting, checks,
sorting and final GC. The host's service time covers a smaller interval.
Use the operation, mode, calls and GC columns to repeat with the
[direct host commands](../../../docs/embedding-handover.md#verify-the-pmu-before-interpreting-counters).
All these runs used one reader, fixed key, no refresh and no meter.

| Case | Cycles | Instructions | Branch misses |
| --- | ---: | ---: | ---: |
| eager fresh · generational | 8,706 / 8,110 / 5,395 | 27,172 / 25,638 / 21,943 | 6 / 6 / 4 |
| eager fresh · incremental | 13,424 / 10,793 / 7,170 | 37,290 / 34,219 / 24,584 | 6 / 6 / 8 |
| eager reuse · generational | 7,482 / 6,824 / 4,736 | 25,074 / 23,213 / 19,750 | 5 / 5 / 4 |
| lazy fresh · generational | 5,872 / 5,665 / 2,892 | 15,099 / 14,498 / 10,632 | 4 / 4 / 4 |
| lookup fresh · generational | 2,238 / 2,080 / 1,356 | 6,469 / 6,317 / 5,006 | 3 / 3 / 2 |
| lookup fresh · incremental | 4,701 / 3,252 / 1,982 | 10,962 / 9,740 / 6,198 | 4 / 3 / 2 |
| lookup reuse · generational | 1,019 / 997 / 933 | 3,674 / 3,563 / 3,214 | 1 / 1 / 1 |

[Service samples](service.tsv) use `cycles:u` at 3,999 Hz with user DWARF
call chains (8 KiB), four million fresh lookups or 1.1 million eager calls.
Only stacks with `execute`, `lookup` and `call` count. Attribute the
period to the first recognized GC step or assist from the leaf, otherwise
to the direct child of `call`. These shares have sampling and unwind error.

* Incremental fresh lookup spent 44.9% of sampled service cycles under
  sweep assistance before and 24.0% after. Eager fell from 26.8% to 13.4%.
* Generational fresh lookup still spent 32.5% under `lua_newthread`,
  19.0% in sweep assistance and 23.1% across reference and unreference.
  A prototype that revoked a biased stack claim on first foreign entry
  left fresh lookup flat and slowed eager construction. It was dropped.
* Generational eager spent 49.2% under argument construction. Inspect
  publication of the short-lived table and userdata graph alongside thread
  creation. The [Lua thread lifecycle](https://www.lua.org/source/5.5/lstate.c.html#lua_newthread)
  and [registry operations](https://www.lua.org/source/5.5/lauxlib.c.html#luaL_ref)
  provide comparison points. Neither a registry release nor a completed
  resume establishes that the coroutine is unreachable.

## Demos

The [native suite](demo/) rotated Luthr, Go and Rust through three
launch positions. Work time in ms, lower is better. Each cell gives
**Luthr / Go / Rust**, with equal CPU masks.

| Slots | 1 | 2 | 4 | 6 | 8 | 12 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Skynet | 682.6 / 515.5 / 549.5 | 399.8 / 341.3 / 461.4 | 215.9 / 225.7 / 268.1 | 130.8 / 176.8 / 194.6 | 123.0 / 176.2 / 169.2 | 121.5 / 163.1 / 141.2 |
| Big | 367.3 / 149.6 / 119.3 | 293.2 / 139.6 / 115.2 | 160.7 / 95.4 / 67.3 | 102.9 / 62.4 / 49.1 | 91.2 / 52.0 / 42.4 | 80.0 / 40.1 / 38.5 |
| Thread Ring | 154.8 / 90.8 / 69.8 | 167.1 / 85.5 / 140.7 | 159.2 / 84.2 / 148.1 | 160.9 / 84.4 / 149.7 | 159.3 / 86.5 / 149.2 | 160.7 / 85.3 / 155.9 |
| Ping Pong | 121.0 / 82.9 / 67.4 | 119.4 / 81.9 / 125.3 | 138.2 / 87.3 / 120.7 | 135.3 / 87.5 / 122.3 | 119.5 / 84.4 / 131.1 | 137.0 / 85.9 / 135.6 |
| Bounded Buffer | 46.6 / 11.5 / 10.0 | 48.5 / 18.6 / 55.8 | 48.9 / 13.4 / 76.6 | 48.5 / 22.0 / 78.8 | 50.3 / 24.3 / 73.9 | 50.3 / 23.6 / 83.6 |
| Snapshot | 254.7 / 6.2 / 18.7 | 148.3 / 6.2 / 60.3 | 79.2 / 3.0 / 73.3 | 60.9 / 3.1 / 78.2 | 55.9 / 2.9 / 84.7 | 52.1 / 3.0 / 102.9 |
| Mandelbrot | 348.9 / 15.5 / 16.5 | 182.0 / 8.1 / 7.1 | 86.3 / 4.0 / 4.2 | 68.0 / 3.1 / 3.6 | 61.3 / 3.1 / 3.0 | 48.7 / 2.1 / 1.8 |

* Skynet beat both from four slots onward. Big improved 4.6× from one to
  twelve, still about twice the cost of Go and Rust at twelve. Thread
  Ring and Ping Pong carry one token. Adding CPUs does little for them.
* [Bounded Buffer](demo/bounded_buffer/summary.tsv) at six slots took
  157.2 ms [before the channel changes](trials/demos/bounded_buffer/summary.tsv),
  139.4 ms with [FIFO transfers](trials/fifo/bounded_buffer/summary.tsv),
  53.5 ms with [locality alone](trials/cohort/bounded_buffer/summary.tsv)
  and 48.5 ms in the final suite. Most of the gain came from reducing
  cross-core contention. At twelve it beat Rust and took 2.1× Go's time.
  One slot was still fastest for Luthr on this queue.
  A separate [six-slot profile](channel.tsv) with 131,072 items per
  producer saw the self share of `luaA_tryscan` drop from 18.3% to 3.8%.
  This is a short `cycles:u` sample at 1,999 Hz with symbols above 0.5%,
  using twice the normal work.
* Snapshot improved 4.9× and Mandelbrot 7.2× from one to twelve. At one
  slot their respective times were 41× and 22× Go's. The scheduler cannot
  close those single-thread gaps. Profile the repeated shared table reads
  and the integer loop with early exit separately. Any faster execution
  must still observe concurrent publication, hooks and preemption.

The [five-runtime check](trials/five/) ran one round at one and twelve
slots. The machine lacked the .NET 10 runtime. After the
[first launch failed](trials/dotnet10/skynet/samples.tsv), the rerun used
`DOTNET_ROLL_FORWARD=Major` with .NET 11.0.1.
Treat these 70 checks as functional coverage only.

## Verification and reproduction

Release Linux x86-64 on a Ryzen 5 7600, six cores with two hardware threads
each. CPUs 0–5 are distinct cores, 6–11 their siblings. No CPU quota.
See [build hashes](embed/metadata.json) and each demo's environment file.
Paths are repository relative or home abbreviated. An empty trailing
sweep count is shown as a dash. Small differences between process medians
can reflect noise. There are no confidence intervals.

The release [Lua gate](gates/lua/summary.csv) won 35 of 38 wall-time
comparisons. Serial Skynet took 134/130 ms versus 260/215 ms. Incremental
strings and both module loading cases trailed. The [application gate](gates/apps/summary.csv)
passed too. The gates ran on the final source before the three commits.
Format, 2,776 debug tests, 2,773 release tests, 2,098 ThreadSanitizer
tests, one Helgrind fallback and 55 targeted Valgrind checks passed.
Export names and types matched all 391 from v0.0.4 with SONAME
`libluthr.so.0`.

Build the [historical libraries](../../../docs/embedding-handover.md#first-session-on-physical-linux)
and save the starting Release library as `build/handoff/ab4903c.so` before
building the candidate. Run each command separately.

```sh
EMBED_BASELINE="$PWD/build/handoff/ab4903c.so" EMBED_CALLS=30000 EMBED_SAMPLES=6 make benchmark-embed JOBS=1
EMBED_RELEASE="$PWD/build/handoff/v0.0.4/build/release/libluthr.so.0" \
  EMBED_BASELINE="$PWD/build/handoff/cfa5674/build/release/libluthr.so.0" \
  EMBED_CALLS=30000 EMBED_SAMPLES=4 make benchmark-embed JOBS=1
make benchmark-suite JOBS=1 BENCH_RUNTIMES='luthr go rust' BENCH_SLOTS='1 2 4 6 8 12' BENCH_SAMPLES=3
DOTNET_ROLL_FORWARD=Major make benchmark-suite JOBS=1 BENCH_RUNTIMES='luthr go dotnet rust python3' BENCH_SLOTS='1 12' BENCH_SAMPLES=1
```

[Development trials](trials/) include the initial serial run, a rejected
stack ownership experiment (`tickets`), page sweep (`pages`), weak unlink
batching (`sweep`), host result reads (`views`, `verified`), mixed tables
and publisher enrollment (`mixed`), then smaller coroutines (`nursery`).
The early `demos` trial retains the failed eight- and twelve-slot checks
under the physical core cap. `detached` tried skipping a second lock
without active waits. `locality` and `localdemos` combine FIFO and
placement before final verification. The final comparisons above use
clean candidate builds.
