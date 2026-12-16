# Luthr demos

## Concurrency benchmarks

Run the seven headless workloads individually or together on native Linux.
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

The [native Linux comparison](results/2026-12-16-native/README.md)
covers automatic sizing from one to twelve slots, channel contention,
shared embedding workloads and hardware counters.

Compare the [one- and eight-CPU baseline](results/2026-12-16/README.md)
with the [channel handoff results](results/2026-12-16-handoffs/README.md).
Both include raw samples for all five runtimes.

The [embedding and scheduler results](results/2026-12-16-embedding/README.md)
cover all seven workloads, including Snapshot, Bounded Buffer and Mandelbrot.
Use [`make benchmark-embed`](../docs/embedding-benchmark.md) to measure C
host entry, transaction construction and shared policy refresh separately.

From a [prepared checkout](../docs/building.md), try a small Luthr run first.
Then select the installed comparison runtimes. Five samples give each runtime
one turn in each launch position.

```sh
make benchmark-suite BENCH_SAMPLES=1 BENCH_SLOTS=1 SKYNET_LEAVES=1000 \
    BIG_ACTORS=10 BIG_ROUNDS=100 THREAD_RING_HOPS=1000 PING_PONG_ROUNDS=1000 \
    BOUNDED_BUFFER_ITEMS=100 SNAPSHOT_UPDATES=2 MANDELBROT_SIZE=32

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
`SNAPSHOT_` and `MANDELBROT_`.

## Implementations

The runner requires Bash, GNU time at `/usr/bin/time`, `timeout` and
`taskset`. It builds only the selected comparison programs. Cargo fetches
the locked dependencies on first use. The runtime entry points in
[`common/`](common/) share setup across six workloads.
Skynet retains its own implementations and warmup.

| Runtime | Scheduled actor | Mailbox | Compute budget |
| --- | --- | --- | --- |
| Luthr | `coroutine.spawn` | `coroutine.channel` | Verify N managed slots with `--max-threads N+1` |
| Go 1.22+ | Goroutine | Channel | `GOMAXPROCS=N` |
| C# / .NET 10 | `Task.Run` | `Channel.CreateBounded<long>` | ThreadPool worker minimum and maximum N |
| Rust stable | Tokio task | Async Flume channel | N Tokio workers |
| Python 3.11+ | `asyncio.TaskGroup` task | `asyncio.Queue` for buffered transfers, explicit rendezvous for unbuffered transfers | One event loop at every width |

CPU affinity covers the entire process, including runtime helpers. A wider mask
does not make the Python event loop parallel. Each sample has one verified
warmup and one timed run. Skynet and Mandelbrot include task creation in
the timed interval. The other workloads wait for every actor to report
ready before starting the monotonic clock. Setup, shutdown and final
checks also appear in whole-process time.

## Evidence

Each invocation prints a unique directory under
`build/release/benchmarks/<workload>/`. Copy it before cleaning.
`environment.txt` records versions, source hashes and build details.
`samples.tsv` records the workload, CPU mask, sample number, exit status,
verified answer, elapsed nanoseconds, rate, process wall time, user and system
CPU seconds, and peak RSS in KiB. Each sample has raw `.out`, `.err` and
`.time` files. The first runtime rotates after each round.

`summary.tsv` shows completion counts and median workload time. The messaging
summaries derive throughput and mean hop or round-trip cost from that median.
With at least 20 samples, `p95_ms` is the nearest-rank 95th percentile of
**whole timed runs**. There is no per-message clock instrumentation. A timeout,
nonzero exit, malformed answer or incorrect result suppresses the series
statistics. Skynet retains its original TSV columns.

## Interactive demo

[Stack Six](stack_six/README.md) runs four concurrent matches with live scheduler statistics.
