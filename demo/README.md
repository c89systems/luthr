# Luthr demos

## Concurrency benchmarks

Run the eleven headless workloads individually or together on native Linux.
Big, Thread Ring and Ping Pong adapt patterns from the
[Savina actor benchmark suite](https://soft.vub.ac.be/AGERE14/papers/ageresplash2014_submission_19.pdf).
Use the same inputs and runner for comparisons. The defaults and timing
boundaries below are specific to this suite.

| Command | Measured work | Primary question |
| --- | --- | --- |
| [`make benchmark-skynet`](skynet/README.md) | 1,111,111 individually scheduled tasks | How fast can a tree of tasks start, communicate and finish? |
| [`make benchmark-big`](big/README.md) | 100 actors, 2 million messages | How much traffic can concurrent mailboxes sustain? |
| [`make benchmark-thread-ring`](thread_ring/README.md) | 503 actors, 1 million hops | What does moving one token between tasks cost? |
| [`make benchmark-ping-pong`](ping_pong/README.md) | 2 actors, 500,000 round trips | How quickly can a pair exchange a request and reply? |
| [`make benchmark-bounded-buffer`](bounded_buffer/README.md) | 8 producers, 8 consumers, 524,288 items | How does a shared queue handle backpressure? |
| [`make benchmark-snapshot`](snapshot/README.md) | 8 readers, 32 publications, 4,194,304 lookups | What does reading a changing shared policy cost? |
| [`make benchmark-mandelbrot`](mandelbrot/README.md) | 512 rows, 262,144 pixels | How well does uneven computational work scale? |
| [`make benchmark-policy-engine`](policy_engine/README.md) | 8 readers, 32 policy replacements, 1,048,576 decisions | How fast can readers check string routes and permissions during updates? |
| [`make benchmark-fairness`](fairness/README.md) | 12 CPU workers, 256 echo probes | How long does a short request wait behind runnable work? |
| [`make benchmark-wakeup-storm`](wakeup_storm/README.md) | 2,048 workers, 100 bursts | How quickly can a coordinator release and collect a crowd of workers? |
| [`make benchmark-allocation-churn`](allocation_churn/README.md) | 8 workers, 1,015,808 tree nodes | How well does short-lived object allocation scale? |

Use [`make benchmark-embed`](../docs/embedding-benchmark.md) to measure C
host entry, transaction construction and shared policy refresh separately.

From a [prepared checkout](../docs/building.md), try a small Luthr run first.
Then select the installed comparison runtimes. Five samples give each runtime
one turn in each launch position.

```sh
make benchmark-suite BENCH_SAMPLES=1 BENCH_SLOTS=1 SKYNET_LEAVES=1000 \
    BIG_ACTORS=10 BIG_ROUNDS=100 THREAD_RING_HOPS=1000 PING_PONG_ROUNDS=1000 \
    BOUNDED_BUFFER_ITEMS=100 SNAPSHOT_UPDATES=2 MANDELBROT_SIZE=32 \
    POLICY_ENGINE_ROUNDS=3 FAIRNESS_ROUNDS=8 WAKEUP_STORM_ROUNDS=5 \
    ALLOCATION_CHURN_ROUNDS=3

make benchmark-suite BENCH_RUNTIMES='luthr go dotnet rust python3' \
    BENCH_SLOTS='1 2 4 8' BENCH_SAMPLES=5
```

All commands default to Release. The suite runs the workloads in table
order. A failed series leaves its evidence in place,
and the suite returns a failure after trying the remaining workloads.

| Setting | Default | Meaning |
| --- | --- | --- |
| `BENCH_RUNTIMES` | `luthr` | Space-separated list of runtimes |
| `BENCH_SLOTS` | Detected Luthr slots | Space-separated CPU budgets, each pinned to the first N allowed logical CPUs |
| `BENCH_SAMPLES` | 3 | Fresh processes per runtime and width, 1 to 9,999 |
| `BENCH_TIMEOUT` | 180 | Seconds per process, 1 to 99,999 |

A workload prefix overrides the shared setting. For example,
`BIG_SAMPLES=5` overrides `BENCH_SAMPLES` for Big alone. The prefixes are
`SKYNET_`, `BIG_`, `THREAD_RING_`, `PING_PONG_`, `BOUNDED_BUFFER_`,
`SNAPSHOT_`, `MANDELBROT_`, `POLICY_ENGINE_`, `FAIRNESS_`, `WAKEUP_STORM_`
and `ALLOCATION_CHURN_`.

## Implementations

The runner requires Bash, GNU time at `/usr/bin/time`, `timeout` and
`taskset`. It builds only the selected comparison programs. Cargo fetches
the locked dependencies on first use. The runtime entry points in
[`common/`](common/) share setup across ten workloads.
Skynet retains its own implementations and warmup.

The C# projects target `net10.0`. Verify both the SDK and the
`Microsoft.NETCore.App 10.x` runtime with `dotnet --list-sdks` and
`dotnet --list-runtimes`. A newer SDK can compile the programs even
when the runtime needed to launch them is missing.

| Runtime | Scheduled actor | Mailbox | Compute budget |
| --- | --- | --- | --- |
| Luthr | `coroutine.spawn` | `coroutine.channel` | Verify N managed slots with `--max-threads N+1` |
| Go 1.22+ | Goroutine | Channel | `GOMAXPROCS=N` |
| C# / .NET 10 | `Task.Run` | `Channel.CreateBounded<long>` | ThreadPool worker minimum and maximum N |
| Rust stable | Tokio task | Async Flume channel | N Tokio workers |
| Python 3.11+ | `asyncio.TaskGroup` task | `asyncio.Queue` for buffered transfers, explicit rendezvous for unbuffered transfers | One event loop at every width |

CPU affinity covers the entire process, including runtime helpers. The
runner takes logical CPUs in ascending order from the allowed set. Two
logical CPUs can share a physical core. A container quota can further
reduce the number of Lua slots. Each Lua demo checks the slot count after
warmup and fails the sample if it differs from the requested width.
Python uses one event loop even on a wider mask.

Each sample has one verified warmup and one timed run. Skynet and
Mandelbrot include task creation in the timed interval. The other workloads
wait for every actor to report ready before starting the monotonic clock.
Whole-process time also includes setup, shutdown and final checks.

## Output files and units

Each invocation prints a unique directory under
`build/release/benchmarks/<workload>/`. Copy it before cleaning.
`environment.txt` records versions, source hashes and build details.
`samples.tsv` records the runtime, workload parameters, requested slots,
CPU mask, sample number, status, verified answer, measured time in nanoseconds
and rate. Compare `work_ns` for the timed workload and `process_s` for the
whole command. The last three columns report user and system CPU seconds
and peak RSS in KiB. Each sample has raw `.out`, `.err` and `.time` files.
The first runtime rotates after each sample at a given width.

Each process must exit successfully and write exactly one line to stdout.
The line contains the expected answer, a tab, a positive integer duration
in nanoseconds and a final newline. The duration must fit within the
configured process timeout. Send diagnostics to stderr.

`summary.tsv` shows completion counts and median workload time. The messaging
summaries derive throughput and mean hop or round-trip cost from that median.
With at least 20 samples, `p95_ms` is the nearest-rank 95th percentile of
**whole timed runs**. A timeout,
nonzero exit, malformed answer or incorrect result suppresses the series
statistics. Skynet retains its original TSV columns.

## Round latency

Policy Engine, Fairness, Wakeup Storm and Allocation Churn also record one
duration per round. To compare all four with one command, adjust the widths
to the allowed CPU set and run

```sh
make benchmark-policy-engine benchmark-fairness benchmark-wakeup-storm benchmark-allocation-churn \
    BENCH_RUNTIMES='luthr go rust dotnet python3' BENCH_SLOTS='1 2 4 6 8 12' BENCH_SAMPLES=5 \
    POLICY_ENGINE_ROUNDS=128 FAIRNESS_ROUNDS=130 WAKEUP_STORM_ROUNDS=100 ALLOCATION_CHURN_ROUNDS=128
```

The coordinator waits for every worker to signal readiness before timing.
Each worker has a private one-slot release channel and replies to a shared
queue with room for one completion per worker. Each round starts just before
the first release. It ends when the coordinator collects all replies, except
for the [fairness probe](fairness/README.md). Every round waits for the full
barrier before the next release. Throughput includes these barriers.

The runner sets `BENCH_LATENCY_FILE` for each process. After the measured run
the coordinator writes one nanosecond value per line to `*.latency` in
round order. The runner checks the count and total against the run duration.
`latency.tsv` reports nearest-rank p50, p99 and maximum in nanoseconds for
each process. With fewer than 100 rounds p99 is the maximum. These are batch
or probe measurements. Dividing a batch percentile by its work count does
not give a request percentile. Process CPU and peak RSS in `samples.tsv`
include startup, warmup, measurement and output.

## Full-screen ANSI benchmark show

From the repository root after building Release, run:

```sh
build/release/luthr animated_demo.lua
```

Use a truecolor terminal with UTF-8 and at least **200 columns by 50
rows**. A larger terminal centers the viewport. The intro uses the moves
from [the cube solve](../logos/solve.js) and rasterizes the original logo
lettering into terminal half blocks. The show then runs the existing
Lua and demo benchmarks serially and animates the recorded results.
The benchmark processes run with the renderer idle.

The main view fits all 19 Lua workloads under both collector settings
beside all 11 concurrency demos. Each Lua row shows the ratio of
upstream and Luthr medians, with parity in the middle and faster Luthr
runs extending to the right. Each language row compares the same work
and CPU mask, with bars drawn relative to the best measured value in
that row. The displayed values are the medians of complete runs. Failed
series have no bar. CPU and RSS include setup and warmup. Round p99 is
the median of per-run p99 values and requires at least 100 rounds per run.

- Use **Left** and **Right** to select a recorded CPU budget.
- Press **M** to switch metrics, **Space** to pause, or **Q** to quit.
- Press **Tab** to view any saved host pool, scheduler, native, PSLog,
  GC, scale, CMS, application and embedding reports under
  `build/release/benchmarks/`. Saved reports include their source path
  and file date. Use `--reports DIRECTORY` to browse another directory.

To collect results without a terminal, or to replay a recording without
running benchmarks again, use the commands below. The capture prints its
directory under `build/release/benchmarks/show/`. Keep its
`recording.json`, raw samples, and runner logs together.

```sh
make benchmark-show-capture BENCH_SLOTS='1 3' BENCH_SAMPLES=3
build/release/luthr animated_demo.lua --replay path/to/recording
```

The show defaults to Luthr, Go, Rust, .NET and Python. Set
`BENCH_RUNTIMES` to select installed runtimes and use the same per-workload
overrides as `benchmark-suite`. Set `BENCH_SHOW_LUA_DIVISOR` for a shorter
Lua run where a workload supports reduced work. The view shows the
divisor and each demo's measured inputs. Luthr runs both capture and
playback on native Linux. Use `--no-intro` to skip the cube or
`--frame dashboard` for a single ANSI frame. The Python comparison still
uses Python 3.11 or later when selected.

## Interactive demo

[Stack Six](stack_six/README.md) runs four concurrent matches with live scheduler statistics.
