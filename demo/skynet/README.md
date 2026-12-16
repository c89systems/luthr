# Skynet

See the [shared comparison settings](../README.md) for suite-wide options.
Run from the checkout on native Linux. Start with a small tree and compare
one and two CPUs on the same host.

```sh
make benchmark-skynet SKYNET_LEAVES=10000 SKYNET_SLOTS='1 2'
make benchmark-skynet SKYNET_RUNTIMES='luthr go dotnet rust python3'
```

The first command needs Luthr's build prerequisites, Bash, GNU time at
`/usr/bin/time`, GNU timeout and taskset. The second runs the full million
leaves with optional Go (1.22+), .NET 10 SDK, stable Rust/Cargo and
Python 3.11+ (standard library only). Cargo fetches the locked Tokio and
Flume dependencies on the first run. Only selected runtimes build.

| Make variable | Default | Meaning |
| --- | --- | --- |
| `SKYNET_RUNTIMES` | `luthr` | Space-separated selection from `luthr go dotnet rust python3` |
| `SKYNET_SLOTS` | Luthr startup slots | Space-separated CPU budgets, each pinned to the first N allowed logical CPUs |
| `SKYNET_LEAVES` | `1000000` | Power of ten from 1 through 1,000,000 |
| `SKYNET_BATCH` | `10` | Children launched together at the root, one of 1, 2, 5 or 10 |
| `SKYNET_SAMPLES` | `3` | Fresh processes per runtime and width |
| `SKYNET_TIMEOUT` | `180` | Wall time limit in seconds per process |

## Workload

The [reference Go benchmark](https://github.com/atemerev/skynet/blob/master/go/skynet.go)
launches a root task. Each internal node creates one zero-capacity reply
channel, schedules ten children with disjoint ranges, then receives and
sums ten replies. Every leaf is scheduled individually and sends its index.
The root also sends through a rendezvous channel. For N leaves this gives
(10N − 1) / 9 scheduled tasks and an expected sum of N(N − 1) / 2.
At one million leaves the values are 1,111,111 and 499,999,500,000.

| Runtime | Scheduled work | Rendezvous | Width control |
| --- | --- | --- | --- |
| Luthr | `coroutine.spawn` | `coroutine.channel(0)` | `--max-threads N+1`, check actual Lua slots |
| Go | goroutines | unbuffered channel | `GOMAXPROCS` |
| .NET 10 | `Task.Run` | `Channel.CreateBounded<long>(0)` | ThreadPool min/max worker threads |
| Rust | Tokio multi-thread runtime | `flume::bounded(0)` with async send/receive | Tokio worker threads |
| Python 3 | `asyncio.TaskGroup.create_task` | Single-receiver channel with a future per blocked sender | One event loop at every CPU budget |

A width sets the compute budget. Runtime helper threads, GC and scheduling
policies can differ. The CPU mask applies to the whole process. On hosts
with SMT or CPU quotas Luthr may expose fewer slots. The sample fails if
the requested count cannot be verified.

Python checks the process CPU mask. Increasing the mask leaves the event
loop single-threaded. A sender hands its value directly to a waiting
receiver or waits for the receiver to acknowledge it. Python's
`asyncio.Queue(0)` would allow unbounded buffering.

## Memory pressure

Standard Skynet uses `SKYNET_BATCH=10`. A wide queue can require hundreds
of thousands of simultaneous guarded stacks. On Linux, check both available
memory and `/proc/sys/vm/max_map_count`. This runner never changes host limits.

For a separate pressure experiment, launch two root children, collect both
replies, then repeat five times. Lower levels retain full fan-out. This
schedules the same number of tasks and checks the same sum, but changes
peak concurrency. Compare only rows with matching root batch sizes.

```sh
make benchmark-skynet SKYNET_RUNTIMES='luthr go dotnet rust python3' SKYNET_BATCH=2 SKYNET_SLOTS='1 2'
```

## Timing and results

Each sample starts a new process and first verifies a 1,000-leaf warmup.
The measured interval starts immediately before scheduling the root and
ends when the caller receives its sum. All clocks are monotonic. Luthr
loads the existing benchmark clock from `compat_fixture`. Startup, warmup,
validation, shutdown and output are outside this interval. A small warmup
does not guarantee steady-state JIT performance. Each sample runs alone.
The runner rotates runtime order across samples.

The runner prints the run directory under `build/release/benchmarks/skynet/`.
Save it before cleaning. It contains environment and build information,
per-process stdout, stderr and GNU time output, and `samples.tsv`.
`summary.tsv` reports completion counts for every runtime and width,
and a median workload time only when all samples passed.

- `tasks` is the tree size derived from the workload. It excludes warmup
  and harness work. It does not measure simultaneous tasks.
- `work_ns` and `tasks_per_s` cover only the measured interval.
- `process_s`, `user_s`, `system_s` and `peak_kib` cover the entire invocation,
  including the warmup. GNU time reports seconds at centisecond precision.
- `status` is zero only for a successful exit and verified sum. An invalid
  reply, nonzero exit or timeout fails the benchmark after the remaining
  samples finish. Failed rows have no workload timing or throughput.

## Python 3 comparison

```sh
make benchmark-skynet SKYNET_RUNTIMES='luthr python3' SKYNET_SLOTS='1 8'
```

[Paired samples](python3/samples.tsv) from 2026-12-15 on an eight-CPU Linux
AMD EPYC-Rome-v5 guest used Luthr Release at `098b7f6` and CPython 3.14.4 with the
GIL enabled. All 12 standard Skynet 1M runs returned 499,999,500,000.
Each row reports medians over three fresh processes.

| CPUs allowed | Runtime | Workload seconds | Peak RSS (MiB) |
| ---: | --- | ---: | ---: |
| 1 | Luthr | 11.176 | 269 |
| 1 | Python 3 | 11.235 | 1,768 |
| 8 | Luthr | 19.813 | 946 |
| 8 | Python 3 | 10.962 | 1,768 |

The one-CPU times overlapped. With eight CPUs available, Python's single
event loop finished sooner in every pair. Luthr used less peak memory in
every pair. These runs used a later Luthr runtime than the first measurements
below.

## First measurements

[Raw samples](samples.tsv) from 2026-12-15 on a Linux x86_64 AMD EPYC-Rome-v5
guest with eight logical CPUs. These used a Release build from the Luthr
runtime at `ae4723a`, Go 1.27.2, .NET SDK 10.0.116 (runtime 10.0.16) and
rustc 1.100.1 with Tokio 1.54.2 and Flume 0.12.0. The first column identifies
the original invocation. Sample numbering restarts in each invocation.

Standard Skynet 1M on CPUs 0–7 included one trial from `wide` and two from
`repeat`. Each process had a 120-second timeout. Times exclude warmup.

| Runtime | Completed | Median seconds over all three trials |
| --- | ---: | ---: |
| Luthr | 1/3 | — |
| Go | 3/3 | 0.280 |
| .NET | 3/3 | 1.287 |
| Rust | 3/3 | 0.419 |

Luthr's successful eight-slot trial took 46.42 seconds. One repeat failed to
allocate a coroutine and the other timed out. At one and two slots the
standard run failed allocation, and at four it timed out. A separate
one-slot diagnostic reached 1,048,578 memory mappings on a host with
`vm.max_map_count=1048576`. The timeouts have no confirmed cause.

With root batches of two, all four runtimes completed a million leaves
at both one and two slots. These are single trials. The 10,000-leaf sweep
used three samples per width at full fan-out. The `full` invocation used
a 75-second timeout, `wide` and `repeat` used 120 seconds, and `batch2`
and `sweep` used 180 seconds.
