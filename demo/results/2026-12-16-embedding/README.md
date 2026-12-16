# Host calls, publication and scheduler benchmarks

**Luthr improved in all 20 serial embedding comparisons. Lua 5.5.1 still
won all 20.** The largest absolute saving was 19.67 µs per eager call on
the large incremental heap. With generational GC on that heap, an eager
call fell from 15.34 to 4.84 µs, versus 2.97 µs in Lua. With a direct path
argument the gap was 571 ns. Changing the host contract
is separate from the runtime improvements reported here.

These measurements reproduce costs identified in a separate integration
report. The embedding suite runs in a standalone C process. The host uses
one mutex for a shared VM and contains no HTTP server, network traffic,
proxy bindings or background job integration. Request rates, spin costs
and production freshness deadlines cannot be inferred from these numbers.

The final build also improved [concurrent callback throughput](#shared-vm-and-independent-hosts)
in 18 of 20 refresh pairs and kept eight-CPU [Skynet](#five-language-comparisons)
at 410 ms. The [release gates](#previously-established-performance)
passed. Bounded Buffer still slows down as the CPU budget increases.

## Serial calls

Here and in the concurrency results, before means cfa5674 and after
means ab4903c. The [host and method](../../../docs/embedding-benchmark.md) use the
same policy, C API sequence, seed, allocator and CPU mask for each
comparable pair. The host checks both generation and value. Each fresh
call includes creation, a registry root, a count hook, argument setup,
resume, result consumption and unref. Eager creates eight tables and eight
full userdata with a C path fetch. Lazy constructs only the accessed
parts. Reuse keeps one rooted coroutine for a protected lookup.

[Final measurements](verified/embed/summary.tsv) show **nanoseconds per call**.
Each value is the median of five process means, 30,000 checked calls per
reader after warmup and a full GC. Launch order rotates. Lower times are
better. Speedup divides the old branch time by the new time. The last
column divides the new time by Lua's time.

| Case | Routes | GC | Operation | Lua 5.5.1 | v0.0.4 | cfa5674 | ab4903c | Speedup | Time vs Lua |
| ---: | ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 64 | incremental | constant | 602 | 2647 | 1902 | 1277 | 1.49× | 2.12× |
| 2 | 64 | incremental | lookup | 623 | 3806 | 2948 | 1337 | 2.20× | 2.15× |
| 3 | 64 | incremental | eager | 3512 | 20567 | 17312 | 6121 | 2.83× | 1.74× |
| 4 | 64 | incremental | lazy | 1630 | 8511 | 8632 | 3569 | 2.42× | 2.19× |
| 5 | 64 | incremental | reuse | 201 | 523 | 527 | 280 | 1.88× | 1.39× |
| 6 | 16384 | incremental | constant | 698 | 4836 | 3548 | 2284 | 1.55× | 3.27× |
| 7 | 16384 | incremental | lookup | 772 | 5934 | 5309 | 2320 | 2.29× | 3.01× |
| 8 | 16384 | incremental | eager | 4071 | 30797 | 28508 | 8836 | 3.23× | 2.17× |
| 9 | 16384 | incremental | lazy | 1845 | 14529 | 11969 | 4637 | 2.58× | 2.51× |
| 10 | 16384 | incremental | reuse | 188 | 499 | 563 | 266 | 2.12× | 1.42× |
| 11 | 64 | generational | constant | 443 | 2833 | 1983 | 1450 | 1.37× | 3.27× |
| 12 | 64 | generational | lookup | 506 | 3833 | 2978 | 1523 | 1.95× | 3.01× |
| 13 | 64 | generational | eager | 2854 | 19787 | 19305 | 7430 | 2.60× | 2.60× |
| 14 | 64 | generational | lazy | 1238 | 9244 | 7839 | 4342 | 1.81× | 3.51× |
| 15 | 64 | generational | reuse | 235 | 603 | 535 | 366 | 1.46× | 1.56× |
| 16 | 16384 | generational | constant | 520 | 2584 | 1810 | 979 | 1.85× | 1.88× |
| 17 | 16384 | generational | lookup | 547 | 2835 | 2231 | 1118 | 2.00× | 2.04× |
| 18 | 16384 | generational | eager | 2966 | 15885 | 15343 | 4842 | 3.17× | 1.63× |
| 19 | 16384 | generational | lazy | 1489 | 7653 | 7288 | 3074 | 2.37× | 2.06× |
| 20 | 16384 | generational | reuse | 186 | 511 | 510 | 261 | 1.95× | 1.41× |

In cases 16–18, a constant return already accounts for 979 ns of the
1,118 ns lookup time. The difference between lookup and eager is 3,724 ns
in Luthr and 2,419 ns in Lua. Those differences include C entry,
argument construction, execution and any resulting collector work.
The reuse control eliminates most of the fresh lookup gap, yet costs
about 76 ns more than Lua. A general host cannot assume that a yielding
handler or one that exposes the running coroutine permits reuse.

### Latency and CPU

The first three measurements are p50 / p99 service times in ns, each a
median of per-process percentiles. The last three are **CPU seconds per
million reads** including validation and the final full GC. Service time
excludes the independent answer check. Timing a full collection separately
keeps deferred costs visible.

| Case | Lua | Before | After | Lua CPU | Before CPU | After CPU |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 7 | 360 / 6400 | 1849 / 72312 | 710 / 26280 | 1.027 | 5.651 | 2.603 |
| 8 | 1990 / 37761 | 12972 / 189532 | 4010 / 118082 | 4.388 | 29.009 | 9.210 |
| 16 | 411 / 640 | 1409 / 17390 | 680 / 10900 | 0.860 | 2.213 | 1.322 |
| 17 | 470 / 700 | 1829 / 24710 | 820 / 11629 | 0.855 | 2.605 | 1.467 |
| 18 | 2020 / 16749 | 11269 / 157732 | 3600 / 40810 | 3.258 | 15.767 | 5.170 |
| 19 | 1000 / 1971 | 4700 / 105191 | 2230 / 24490 | 1.797 | 7.695 | 3.414 |
| 20 | 180 / 260 | 440 / 730 | 230 / 389 | 0.420 | 0.811 | 0.510 |

The final collection alone cost a median 62 ns per read in case 17
and 51 ns in case 18 on the new build. The larger costs occur during
the loop. In case 17 p99 is still 16.6 times Lua's p99. The remaining
work needs to reduce both the common path and intermittent pauses.

### Allocation and collection

Cases 21–25 replace the default allocator with the same counting
allocator in each runtime. Values are backing requests / requested bytes
per call. A refill can serve many Lua objects. The last column is a
separate statically instrumented Luthr run counting sweep records per
read, including page records. Timing claims above exclude both probes.

| Operation | Lua | v0.0.4 | Before | After | Swept |
| --- | ---: | ---: | ---: | ---: | ---: |
| Constant | 3 / 1000 | 3 / 3648 | 2 / 2776 | 0.043 / 2790 | 2.061 |
| Lookup | 3 / 1000 | 4 / 5080 | 3 / 4208 | 0.043 / 2790 | 2.061 |
| Eager | 29 / 2264 | 10.954 / 14249 | 9.954 / 13377 | 0.155 / 4220 | 2.233 |
| Lazy | 11 / 1338 | 6.988 / 8140 | 5.988 / 7268 | 0.046 / 2704 | 2.110 |
| Reuse | 0 / 0 | 0 / 0 | 0 / 0 | 0 / 0 | 0 |

For fresh lookup the live Lua heap after collection was about 1,950 KiB
on the new build and 1,901 KiB upstream. The median change from warm
to final heap was zero bytes in each metered serial cell. Backing storage
traffic remains high even after the reduction in allocator calls.

### Which operations still cost more?

At the intermediate revision e89d358 a [separate probe](stages.tsv) placed monotonic timestamps between API
operations in the same host. Six runs per cell rotated all launch orders
on CPU 0 with 30,000 calls after 1,000 warmups. These figures include
timestamp overhead and the warmups. Values are medians of rounded
process means in ns. In the file, `p50_bucket` uses ns capped at 8191.

| Case and interval | Lua | cfa5674 | e89d358 |
| --- | ---: | ---: | ---: |
| Fresh lookup, new thread | 111.5 | 945 | 554.5 |
| Fresh lookup, argument | 148 | 431.5 | 62 |
| Fresh lookup, resume | 177 | 363.5 | 139 |
| Fresh lookup, new thread with incremental GC | 158.5 | 2600 | 1974 |
| Eager, new thread | 113 | 3351 | 991 |
| Eager, create table | 152.5 | 419 | 141.5 |
| Eager, userdata and path copy | 118.5 | 268.5 | 75 |
| Eager, install named metatable | 83 | 313.5 | 87 |
| Eager, set field | 79 | 479 | 131.5 |
| Eager, resume including C method | 406 | 1186.5 | 949.5 |

The default here is generational GC. Construction costs are per object
or field. The host timestamps the transaction table, each child, each
userdata and each store separately. On reuse, the final unref interval
measures just the branch and clock since the reference stays live.

For fresh lookup the new thread interval had a **200 ns p50** on Luthr,
far below the 555 ns mean. With incremental GC the corresponding values
were 315 and 1,974 ns. Entry can pay for earlier allocations, so those
numbers include debt service. The table and userdata measurements make
another round of allocator call elimination a lower priority. The most
useful next experiment is a compact host coroutine with lazily attached
task state, measuring bytes and retirement work through final GC. It
must preserve stack identity, hooks, error handling and admission if
that coroutine later yields or enters the scheduler.

### What would it take to pass?

At 16,384 routes with generational GC, matching Lua's mean requires a
further 51% reduction for fresh lookup, 39% for eager transactions and
29% for protected reuse. Even if every fresh lookup took exactly the
current median of 820 ns, it would exceed Lua's 547 ns mean. Eager has
the same problem at 3,600 versus 2,966 ns. Under incremental GC the
fresh lookup median of 710 ns is already below Lua's 772 ns mean, but
the mean is 2,320 ns. Those different distributions are why the next
experiment needs separate checks for thread creation, result handling
and how much collector work falls on an individual call.

The first useful test of a more compact coroutine is the constant case,
followed by fresh lookup. Recheck the eager and lazy variants separately
because both call C from Lua. Hold the allocator, CPU budget, GC settings
and API work fixed. Count final GC CPU and repeat the identity, reentry,
hook, cancellation and lifetime tests before judging an improvement.

## Shared VM and independent hosts

The tests on CPUs 0–2 use varied keys on 16,384 routes with generational GC,
except for the fixed-path eager control. Rates are **thousands of checked
reads per second**. The last three columns give the new build's p99
service time, mean reader mutex wait and CPU per read in µs. A zero
host wait leaves any internal SDK queueing inside service time.

| Case | Readers | Entry | Updates | Lua | v0.0.4 | Before | After | p99 | Wait | CPU |
| ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 26 | 1 | fresh | 0 | 1171 | 293 | 383 | 651 | 13.1 | 0.00 | 1.56 |
| 30 | 1 | registered | 0 | — | 482 | 562 | 582 | 2.4 | 0.00 | 1.76 |
| 31 | 1 | per-thread | 0 | — | 457 | 561 | 580 | 2.5 | 0.00 | 1.77 |
| 32 | 2 | fresh | 0 | 409 | 127 | 176 | 216 | 118.3 | 4.60 | 5.80 |
| 36 | 2 | registered | 0 | — | 172 | 191 | 203 | 90.7 | 0.00 | 6.40 |
| 37 | 2 | per-thread | 0 | — | 309 | 368 | 475 | 15.1 | 0.00 | 4.16 |
| 38 | 3 | fresh | 0 | 352 | 142 | 199 | 238 | 190.4 | 7.97 | 5.78 |
| 39 | 3 | reuse | 0 | 677 | 380 | 355 | 464 | 58.7 | 3.73 | 3.71 |
| 40 | 3 | separate | 0 | 2204 | 732 | 963 | 1405 | 13.7 | 0.00 | 2.02 |
| 41 | 3 | idle | 0 | — | 134 | 173 | 236 | 192.1 | 7.88 | 5.95 |
| 42 | 3 | registered | 0 | — | 112 | 125 | 128 | 211.2 | 0.00 | 11.81 |
| 43 | 3 | per-thread | 0 | — | 369 | 486 | 527 | 26.0 | 0.00 | 5.31 |
| 44 | 3 | fresh | 4 | 309 | 133 | 174 | 257 | 150.9 | 8.19 | 5.21 |
| 45 | 3 | reuse | 4 | 350 | 259 | 267 | 336 | 70.8 | 6.31 | 4.49 |
| 46 | 3 | idle | 4 | — | 109 | 157 | 189 | 192.4 | 10.72 | 7.58 |
| 47 | 3 | registered | 4 | — | 112 | 119 | 125 | 218.4 | 0.00 | 12.95 |
| 48 | 3 | per-thread | 4 | — | 316 | 324 | 452 | 49.6 | 0.00 | 6.20 |
| 49 | 3 | eager fresh | 0 | 166 | 41 | 40 | 111 | 560.1 | 17.65 | 10.99 |
| 50 | 3 | eager separate | 0 | 723 | 167 | 169 | 516 | 42.2 | 0.00 | 5.70 |

* **Host serialization amplifies the cost.** With three readers, eager
  throughput rose from 40k to 111k. A reader still waited 18 µs on
  average. Separate VMs reached 516k but give up shared publication.
  Merely adding an idle scheduler had little effect on fresh lookup.
* **Shared callbacks depend on registration.** A single registration
  serializes outer calls. Separate registrations on the same VM achieved
  527k versus 128k with three readers. Even with three readers, the rate
  fell short of the one-reader SDK rate. These two SDK modes omit the fresh thread and
  host hook, so comparison with a hooked Lua call cannot establish parity.
* **Refresh adds variability.** A writer replaces the whole policy
  four times on reader signals. All final checks saw generation four.
  No sample reported busy retries. This validates the tested publication
  behavior, with no bound on time from signal to the first updated read.

The [20-pair follow-up](updates/embed/summary.tsv) alternated the two
branch builds. The first two controls share one registration. The others
use one registration per reader. Rates are thousands per second.

| Scenario | Before | After | New wins | Before / after p99 µs |
| --- | ---: | ---: | ---: | ---: |
| 1 reader | 543 | 572 | 11/20 | 2.59 / 2.51 |
| 2 readers | 205 | 208 | 13/20 | 90.78 / 95.08 |
| 3 readers, steady | 404 | 543 | 19/20 | 30.31 / 26.53 |
| 3 readers, refresh | 329 | 412 | 18/20 | 57.28 / 53.27 |

Under refresh the middle half of rates spanned 316–367k before and
368–426k after. The median slowest publication per run fell from 34.9
to 32.3 ms, including admission and construction. Both builds varied
substantially across runs. In the [earlier series](refresh/embed/summary.tsv)
using e89d358, steady throughput also improved, but during refresh the
median fell from 476k to 461k and p99 rose from 37 to 42 µs. These are
within-series comparisons. The baseline itself moved between series.

## Where the time went

[Flat CPU samples](profiles.tsv) include the whole host process using
gperftools at a requested 990 Hz. They assign the program counter to a
Luthr symbol or a library. A libc sample can include formatting, copying,
allocation or synchronization. These profiles guide experiments and
cannot attribute inclusive time or elapsed wait to a specific lock.

* In the original eager run, entry, unlock, pooled allocation, debt
  flushing and sweep work all appeared ahead of interpreter dispatch.
  The original path-only run still spent time creating threads, handling
  strings, installing hooks and operating on the registry.
* The runtime now pools a top-level host coroutine with its initial stack,
  borrows allocation pages under exclusive ownership and validates
  registry lookups. Storage reuse follows GC retirement. New threads
  retain distinct identities. Shared, complex or contended operations
  fall back to normal admission. Bounded reads check code and dynamic
  guards, preserve hooks and polls and discard uncommitted results on
  a miss. No script changes are needed.
* At the intermediate pooled-stack revision, named registry lookup was
  the largest Luthr symbol in the eager profile (6.2%). Versioned registry
  hints and bounded metatable checks followed. During incremental lookup,
  marking, sweep batching and sweeping individual objects took 23.2%,
  11.8% and 6.3% of samples before the immutable string tracing change.
* The intermediate fixed-key callback run placed 11.7% in managed entry
  and 7.7% in slot release. Distinct registrations now start their slot
  searches at different positions and a release wakes one waiting caller.
  The three-reader publication case remains sensitive to scheduling.

The embedding profiles cover 16,384 routes. `initial` and `lookup1` are the original
eager and lookup paths. `fuse-eager` and `fuse-cb` use the pooled-stack
runtime through 1a475df, with three readers for the callback. The next
two, `fuse-reuse` and `fuse-inc`, cover protected reuse and incremental
fresh lookup after the registry changes. The incremental profile in this group is `fuse-inc`.
The follow-up profiles `native-old` and `native-new` compare the
incremental native callback workload, `snap-old` and `snap-new` use the
one-CPU Snapshot workload, and `stream-new` uses incremental streaming.
Old and new in these profile names refer to cfa5674 and e89d358.
The timed comparisons use unprofiled binaries.

## Previously established performance

At e89d358 both unchanged release gates passed. In the [serial gate](intermediate/gates/lua/summary.csv)
Luthr was faster in 29 of 38 comparisons. Serial Skynet wall medians were
404 and 406 ms against 641 and 563 ms for Lua, incremental and generational
respectively. The paired wall ratios were 0.643 and 0.735. The remaining
nine misses were module loading, allocation and GC, native callbacks and
streaming under both collectors, plus generational calendar. The
[application gate](intermediate/gates/apps/summary.csv) includes cleanup and final GC.

For a closer look at these misses, [12 rounds](close.csv) rotated all six
orders of Lua, cfa5674 and e89d358 twice on CPU 0. The comparison reused
the gate's work counts, two warmups and checksums, and included incremental
calendar as a control. Each cell below is the median paired ratio of e89d358
to cfa5674 wall time. The calendar difference was small in both directions.

| Workload | Incremental | Generational |
| --- | ---: | ---: |
| Module loading | 0.965 | 0.959 |
| Calendar | 0.979 | 1.008 |
| Allocation and GC | 0.949 | 1.004 |
| Native callbacks | 1.057 | 1.053 |
| Streaming | 1.071 | 0.996 |

The release gates alone would have hidden regressions in native callbacks
and incremental streaming. A [10-pair one-CPU check](resnap.csv) with the
same Luthr host and alternating libraries also showed Snapshot slowing
by 6.2%. Big, Ping Pong and Thread Ring had paired ratios of 0.966, 0.981
and 0.953 respectively.

The recheck at ab4903c used the same [12-round design](recheck.csv) and
the same work counts. Linux x86-64 now uses the existing carrier storage
claim and result observation when reentering Lua. Compact record reads
validate the layout and reuse the ordinary decoder. Mutation, wide values
and missing keys retain the general path.

| Workload | New / cfa5674 incremental | New / cfa5674 generational | New / Lua incremental | New / Lua generational |
| --- | ---: | ---: | ---: | ---: |
| Module loading | 0.982 | 0.917 | 1.103 | 1.000 |
| Calendar | 0.991 | 1.040 | 1.014 | 0.960 |
| Allocation and GC | 0.936 | 0.996 | 1.096 | 1.174 |
| Native callbacks | 0.906 | 0.927 | 0.988 | 1.010 |
| Streaming | 0.961 | 0.964 | 1.072 | 1.064 |

Native callbacks beat the branch in 11 of 12 pairs under each collector.
Streaming won 7 and 8 pairs. Generational calendar was 4% slower than the
branch, with wins in 5 pairs. Each column takes its own median of paired
ratios. Multiplying two medians need not recover a third one.

On the final ab4903c build, the [serial gate](gates/lua/summary.csv)
again had 29 wins in 38 comparisons. Serial Skynet medians were 465 ms
versus Lua's 705 ms under incremental GC and 443 ms versus 570 ms under
generational GC. The median paired ratios were 0.655 and 0.764. Module
loading, allocation and GC, native callbacks and streaming trailed Lua
under both collectors. Calendar switched to a small loss under incremental
GC and a small win under generational GC. Native callback results near
parity in the pinned follow-up did not carry over to the standard gate.

Both the [application gate](gates/apps/summary.csv) and serial gate passed
with unchanged thresholds. The separate embedding suite still has no
outright serial win. The embedding results are diagnostic and have no pass threshold.

Verification on this host also included 2,775 debug tests, 2,772 release
tests, 2,097 ThreadSanitizer tests, one Helgrind test and 15 targeted
Valgrind memory checks. The build emitted GCC's existing warnings about
ThreadSanitizer's limited support for atomic fences. The 391 exported
symbol names and types matched the pre-work set. That check covers the
export surface only. No public header changed.

## Five-language comparisons

Five-language comparison at e89d358. Median timed work in ms, using the [shared harness](../../README.md)
and defaults. Every process received the same CPU mask at its width.
Raw samples include whole-process time and peak resident memory.
The Python implementation uses one asyncio event loop. The Snapshot
implementations use different synchronization mechanisms, including
a read lock per lookup in Rust.

| Workload | CPUs | Luthr | Go | C# | Rust | Python 3 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Skynet | 1 | 1906.2 | 1294.3 | 4817.4 | 1161.8 | 12323.8 |
| Skynet | 8 | 429.9 | 585.7 | 2451.8 | 610.9 | 12816.9 |
| Big | 1 | 1198.6 | 463.1 | 1030.1 | 317.8 | 5320.2 |
| Big | 8 | 388.1 | 216.6 | 495.3 | 210.9 | 5182.4 |
| Thread Ring | 1 | 420.8 | 277.6 | 717.6 | 196.2 | 3932.4 |
| Thread Ring | 8 | 431.8 | 280.3 | 1524.8 | 526.2 | 3957.8 |
| Ping Pong | 1 | 435.0 | 272.1 | 744.6 | 191.9 | 3864.9 |
| Ping Pong | 8 | 403.9 | 274.8 | 1572.0 | 358.2 | 3865.0 |
| Bounded Buffer | 1 | 150.6 | 30.8 | 107.5 | 27.0 | 632.2 |
| Bounded Buffer | 8 | 904.0 | 58.5 | 369.3 | 243.5 | 651.1 |
| Snapshot | 1 | 785.7 | 13.7 | 21.0 | 50.2 | 1055.1 |
| Snapshot | 8 | 158.1 | 9.8 | 14.0 | 215.4 | 1097.6 |
| Mandelbrot | 1 | 786.0 | 30.0 | 31.9 | 32.3 | 3312.8 |
| Mandelbrot | 8 | 113.8 | 4.3 | 7.8 | 4.6 | 3334.7 |

All five eight-CPU Skynet samples were under 500 ms. Big, Thread Ring
and Ping Pong also stayed under 500 ms at eight CPUs. Compare the
[earlier handoff runs](../2026-12-16-handoffs/README.md) for variability.

The three new workloads separate three costs. Snapshot visits shared
data from inside the runtime and omits host entry. Mandelbrot speeds
up 6.9× from one to eight CPUs, but absolute compute time still trails
the compiled implementations. Bounded Buffer gets **six times slower**
at eight CPUs, even falling behind single-loop Python. The original
one, two, four and eight CPU series already showed 148, 183, 454 and
934 ms. A shared queue under many competing producers and consumers
needs separate work from one-to-one handoff.

The [ten-pair recheck](recheck-demo.csv) at ab4903c reversed the one-CPU
Snapshot slowdown. The median fell from 724 to 620 ms against cfa5674,
with wins in all ten pairs. Big, Ping Pong and Thread Ring improved in
9, 8 and 8 pairs, with median time ratios of 0.950, 0.961 and 0.930.

At ab4903c the [three-language confirmation](confirm/) used the same
parameters, 210 fresh processes and one / eight CPUs. Values are ms.

| Workload | Luthr | Go | Rust |
| --- | ---: | ---: | ---: |
| Skynet | 1907.2 / 409.7 | 1333.7 / 573.3 | 1197.6 / 623.2 |
| Big | 1133.3 / 421.2 | 447.1 / 226.1 | 311.7 / 192.7 |
| Thread Ring | 427.2 / 424.8 | 272.5 / 276.7 | 200.6 / 513.7 |
| Ping Pong | 438.9 / 399.9 | 262.0 / 270.8 | 202.3 / 353.8 |
| Bounded Buffer | 146.0 / 915.0 | 31.9 / 59.8 | 27.9 / 233.0 |
| Snapshot | 601.7 / 140.4 | 14.6 / 8.8 | 49.8 / 233.7 |
| Mandelbrot | 765.2 / 106.2 | 29.3 / 4.1 | 32.9 / 4.4 |

At eight CPUs the Skynet median was 34% below Rust's. Four of five
Luthr samples finished below 500 ms and one took 516 ms. All three
messaging medians remained below 500 ms at eight CPUs. Big ran slower
than the prior five-language series. Snapshot beat Rust at eight CPUs
and trailed Go by a wide margin. Bounded Buffer still slowed down with
additional CPUs.

## Reproduction and data

Native Linux x86-64 on an AMD EPYC-Rome-v5, GNU 15.3.0 Release.
[Run manifest](runs.tsv) records build and sample hashes. Follow the
[embedding build guide](../../../docs/embedding-benchmark.md) for the
v0.0.4 library. For cfa5674 use the same release settings and save the
shared library before rebuilding the candidate. At ab4903c run the
following in a prepared checkout.

```sh
EMBED_RELEASE="$PWD/build/embed/v004/build/release/libluthr.so.0" \
EMBED_BASELINE="$PWD/build/embed/cfa5674/libluthr.so.0" \
EMBED_CALLS=30000 EMBED_SAMPLES=5 make benchmark-embed
make benchmark-suite BENCH_RUNTIMES="luthr go rust" \
    BENCH_SLOTS="1 8" BENCH_SAMPLES=5
make test CONFIG=release JOBS=1
```

* [First replay](first/embed/samples.tsv) contains 715 processes and
  33.6 million reads. The new host was still uncommitted at cfa5674.
  Its `luthr` column is the original branch. The host subsequently
  changed how an incorrect library selection fails.
* [Intermediate replay](intermediate/embed/samples.tsv) contains 965 processes and
  45.9 million reads. Here `release` is v0.0.4, `baseline` is cfa5674
  and `luthr` is e89d358. The same host binary loads each Luthr library
  and checks its identity. Each series includes metadata and summaries.
* [Refresh follow-up](refresh/embed/samples.tsv) contains 160 processes
  and 10.8 million reads. It selected only the two registered controls
  with one and two readers and the two three-reader per-thread cases
  from the concurrent suite, with just baseline and candidate enabled.
  Case numbering restarts at one. Use `EMBED_SUITE=concurrent` and
  `EMBED_SAMPLES=20` without `EMBED_RELEASE` to include these controls
  in the full concurrent suite.
* [Final matched replay](verified/embed/samples.tsv) and
  [final refresh follow-up](updates/embed/samples.tsv) repeat these
  designs with ab4903c in the `luthr` column. Both reference libraries
  and the upstream library retain their original hashes.
* The [initial demo runs](three/) at b28399e used the cfa5674 library,
  with one, two, four and eight CPUs. The [full demo runs](after/) used
  e89d358. Add `dotnet` before `rust` and `python3` after it in the command
  above to repeat those five-language runs. The [confirmation](confirm/)
  at ab4903c reran all seven workloads with Luthr, Go and Rust.
  Every cell has five fresh processes. Environment files use
  repository-relative paths.
* The archived embedding samples use `-` for the empty final sweep field.
  Manifest hashes refer to the original sample files. Replace the final
  tab and dash with a tab on those rows to recover the original bytes.
