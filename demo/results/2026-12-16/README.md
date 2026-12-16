# Messaging and task creation baseline

Measured on 2026-12-16 at commit `1b45852` on an eight-CPU Linux x86_64
guest (AMD EPYC-Rome-v5, kernel 7.0.0-31-generic). The Release build used
Luthr's Lua 5.5.1 runtime. The other programs used Go 1.27.2, .NET SDK
10.0.116 with runtime 10.0.16, rustc 1.100.1 with Tokio 1.54.2 and Flume
0.12.0, and CPython 3.14.4 on a single asyncio event loop.

```sh
make benchmark-suite BENCH_RUNTIMES='luthr go dotnet rust python3' \
    BENCH_SLOTS='1 8' BENCH_SAMPLES=5
```

All 200 processes completed with verified answers. The [runner](../../README.md)
rotated launch order and pinned each process to CPU 0 or CPUs 0 through 7.
Each cell below is the median of five fresh processes. Workload names link to
the raw sample tables, including whole-process wall time, CPU time and peak RSS.

## Timed workload in milliseconds

| Workload | CPUs | Luthr | Go | C# / .NET | Rust / Tokio | Python 3 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| [Skynet](skynet.tsv) | 1 | 2,221.2 | 1,266.4 | 4,991.8 | 1,190.6 | 13,084.3 |
| [Skynet](skynet.tsv) | 8 | 489.0 | 539.7 | 2,151.0 | 655.9 | 13,332.8 |
| [Big](big.tsv) | 1 | 1,783.6 | 436.1 | 941.9 | 299.2 | 4,974.1 |
| [Big](big.tsv) | 8 | 1,208.1 | 198.9 | 461.0 | 179.5 | 4,995.7 |
| [Thread Ring](thread_ring.tsv) | 1 | 5,384.6 | 276.1 | 708.7 | 189.5 | 3,951.9 |
| [Thread Ring](thread_ring.tsv) | 8 | 13,086.2 | 271.7 | 1,525.6 | 517.6 | 3,917.3 |
| [Ping Pong](ping_pong.tsv) | 1 | 5,440.8 | 257.0 | 737.0 | 184.5 | 3,700.1 |
| [Ping Pong](ping_pong.tsv) | 8 | 12,570.1 | 271.3 | 1,497.6 | 348.3 | 3,704.8 |

## Peak resident memory in MiB

| Workload | CPUs | Luthr | Go | C# / .NET | Rust / Tokio | Python 3 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| [Skynet](skynet.tsv) | 1 | 32.7 | 226.3 | 554.4 | 139.5 | 1,767.9 |
| [Skynet](skynet.tsv) | 8 | 68.7 | 188.8 | 141.5 | 126.8 | 1,767.8 |
| [Big](big.tsv) | 1 | 7.8 | 7.8 | 34.1 | 7.7 | 20.5 |
| [Big](big.tsv) | 8 | 7.7 | 7.7 | 34.4 | 7.8 | 20.5 |
| [Thread Ring](thread_ring.tsv) | 1 | 8.7 | 7.7 | 31.7 | 7.7 | 21.2 |
| [Thread Ring](thread_ring.tsv) | 8 | 8.4 | 7.7 | 34.4 | 7.7 | 21.2 |
| [Ping Pong](ping_pong.tsv) | 1 | 7.8 | 7.7 | 30.7 | 7.7 | 20.3 |
| [Ping Pong](ping_pong.tsv) | 8 | 7.8 | 7.7 | 33.1 | 7.7 | 20.3 |

## Reading the results

Skynet scheduled 1,111,111 tasks. Luthr had the shortest timed workload at
eight CPUs. Including startup, warmup and shutdown, Go had the shortest median
process time at 570 ms, followed by Luthr at 650 ms.

Big used 100 actors with 10,000 round trips each. At eight CPUs, Rust
sustained 11.14 million messages per second, Go 10.06 million and Luthr
1.66 million. Big permits many outstanding exchanges across actors.

Thread Ring and Ping Pong each move one million data messages in a single
chain of dependencies. Luthr's time per ring hop rose from 5.38 µs to
13.09 µs as the budget grew from one to eight CPUs. Ping Pong rose from
10.88 µs to 25.14 µs per round trip. These are averages derived from median
run times. Both workloads show the slowdown even though one uses 503 tasks
and the other uses two. Profiling is needed to attribute the cost.
