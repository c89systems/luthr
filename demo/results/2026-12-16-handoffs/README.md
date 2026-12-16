# Channel handoffs and task creation

On 2026-12-16, Luthr `ab762e2` recorded medians below 500 ms for all three
messaging workloads at eight CPUs in each of four Release series. Ping Pong
and Thread Ring also met that target on one CPU. One-CPU Big took 1.09–1.16 s,
down from 1.78 s in the [baseline](../2026-12-16/README.md).

## Matched series A and B

Times are **median milliseconds of timed work**. Each pair shows A / B,
with five fresh processes per value. The baseline column shows the earlier
measurement at `1b45852`. The [runner](../../README.md) rotated runtime order
within each CPU budget. All 240 processes in A and B returned verified answers.

| Workload | CPUs | Baseline Luthr | Luthr | Go | Rust / Tokio |
| --- | ---: | ---: | ---: | ---: | ---: |
| Ping Pong | 1 | 5,440.8 | 443.0 / 418.7 | 262.1 / 264.6 | 194.3 / 184.1 |
| Ping Pong | 8 | 12,570.1 | 401.2 / 402.9 | 271.6 / 276.4 | 342.3 / 339.6 |
| Thread Ring | 1 | 5,384.6 | 430.5 / 419.7 | 269.4 / 271.9 | 197.1 / 192.3 |
| Thread Ring | 8 | 13,086.2 | 420.6 / 435.7 | 275.3 / 270.2 | 526.8 / 531.8 |
| Big | 1 | 1,783.6 | 1,124.7 / 1,117.3 | 440.2 / 422.0 | 294.8 / 303.3 |
| Big | 8 | 1,208.1 | 371.9 / 375.4 | 217.1 / 207.1 | 180.5 / 176.1 |
| Skynet | 1 | 2,221.2 | 1,938.5 / 1,931.2 | 1,281.9 / 1,227.0 | 1,163.5 / 1,138.7 |
| Skynet | 8 | 489.0 | 415.3 / 442.1 | 565.6 / 578.7 | 587.5 / 653.2 |

At eight CPUs, Ping Pong and Thread Ring ran about **30× faster** than in
the baseline. Go still led on both, and Rust led on Big. Luthr beat Rust
on Thread Ring and both on Skynet. At one CPU, both Go and Rust were faster
on all four workloads.

## Five languages in series C and D

Each pair shows C / D, again in milliseconds. C was the first five-language
comparison. D repeated the entire suite after CPU contention during C.
All 400 processes completed successfully. No samples were excluded.

| Workload | CPUs | Luthr | Go | C# / .NET | Rust / Tokio | Python 3 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Ping Pong | 1 | 445.0 / 415.0 | 253.5 / 259.2 | 753.0 / 745.3 | 187.0 / 192.6 | 3,827.3 / 3,703.5 |
| Ping Pong | 8 | 417.6 / 387.2 | 267.4 / 272.7 | 1,441.6 / 1,475.0 | 342.2 / 338.2 | 3,694.8 / 3,716.7 |
| Thread Ring | 1 | 427.2 / 414.8 | 277.3 / 268.8 | 709.8 / 703.3 | 198.2 / 196.7 | 3,913.7 / 3,831.8 |
| Thread Ring | 8 | 434.2 / 438.0 | 279.4 / 270.0 | 1,381.1 / 1,452.8 | 503.8 / 495.1 | 3,921.1 / 3,834.5 |
| Big | 1 | 1,160.4 / 1,094.8 | 438.9 / 447.0 | 1,001.1 / 962.9 | 305.9 / 303.5 | 5,227.4 / 5,055.4 |
| Big | 8 | 456.7 / 384.6 | 255.7 / 221.8 | 529.5 / 487.3 | 212.3 / 192.1 | 5,165.1 / 5,144.1 |
| Skynet | 1 | 1,919.2 / 1,918.3 | 1,327.5 / 1,279.4 | 4,990.2 / 4,836.4 | 1,160.6 / 1,142.1 | 14,137.0 / 13,096.3 |
| Skynet | 8 | 1,224.4 / 442.2 | 1,178.7 / 585.0 | 4,060.2 / 2,444.2 | 1,135.1 / 641.5 | 14,500.9 / 12,829.9 |

**Skynet missed its target in C.** The eight-CPU goal was at most 500 ms
or at least 15% faster than Rust by elapsed time. With the same affinity, the
median ratio of whole-process CPU seconds to elapsed seconds was 1.88 for
Luthr, 1.53 for Go and 2.11 for Rust. In D those ratios were 5.30, 5.10 and
6.56. The difference is consistent with the observed CPU contention.
The measurements cannot isolate its exact contribution.

Timing boundaries matter. In D, eight-CPU Big completed 2 million messages
in 385 ms for Luthr, 222 ms for Go and 192 ms for Rust. Whole-process medians
including startup, warmup, setup and shutdown were 580, 240 and 210 ms.
For Thread Ring, Luthr beat Rust on timed work but took 540 ms end to end
against Rust's 500 ms.

### Median peak resident memory in MiB, C / D

| Workload | CPUs | Luthr | Go | C# / .NET | Rust / Tokio | Python 3 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Ping Pong | 1 | 7.9 / 7.7 | 7.7 / 7.7 | 30.7 / 30.7 | 7.9 / 7.8 | 20.4 / 20.4 |
| Ping Pong | 8 | 7.7 / 7.7 | 7.8 / 7.9 | 33.2 / 33.1 | 7.8 / 7.7 | 20.3 / 20.3 |
| Thread Ring | 1 | 8.7 / 8.8 | 7.7 / 7.7 | 31.7 / 31.8 | 7.7 / 7.8 | 21.4 / 21.3 |
| Thread Ring | 8 | 8.7 / 8.4 | 7.9 / 7.8 | 34.4 / 34.1 | 7.8 / 7.8 | 21.3 / 21.2 |
| Big | 1 | 7.7 / 7.9 | 7.9 / 7.8 | 34.3 / 34.2 | 7.7 / 7.8 | 20.6 / 20.8 |
| Big | 8 | 7.8 / 7.7 | 7.9 / 7.7 | 35.2 / 34.4 | 7.7 / 7.7 | 20.7 / 20.6 |
| Skynet | 1 | 39.5 / 40.0 | 224.8 / 224.8 | 552.4 / 557.6 | 138.7 / 138.3 | 1,768.1 / 1,768.1 |
| Skynet | 8 | 77.4 / 63.3 | 109.9 / 202.9 | 239.5 / 219.0 | 131.3 / 128.4 | 1,767.9 / 1,768.0 |

## What changed

A diagnostic run of 50,000 Ping Pong round trips on CPU 0 showed 99,312
voluntary OS context switches and 537 ms of timed work before the changes.
Repeating the same command after the changes gave 46 switches and 42 ms.
These are single observations at one tenth of the official workload.

[Go channels](https://go.dev/src/runtime/chan.go) can deliver to a waiting
receiver directly. [Go's scheduler](https://go.dev/src/runtime/proc.go)
and [Tokio's scheduler](https://tokio.rs/blog/2019-10-scheduler) give a
recently awakened peer a chance to run locally. In Luthr an execution slot
can reserve one runnable peer. When the current detached task parks, it
can switch directly to that peer. The receiving task publishes the saved
context before continuing. When other work is ready, the slot returns to
ordinary selection after at most seven preferential dispatches. Big took
487 ms with the first reserved peer and 491 ms with the newest peer in an
alternating experiment, so Luthr keeps the first.

[Block-based work stealing](https://www.usenix.org/conference/osdi23/presentation/wang-jiawei)
reduces contention between a queue owner and workers stealing from it.
Ping Pong and Thread Ring each have a single token in flight. Keeping one
peer local avoids queue traffic for that dependency while leaving additional
work available to other processors.

A channel with a waiting receiver can transfer a scalar under the channel
mutex. A freed position wakes one queued scheduler sender. Closure still
wakes everyone. Detached tasks synchronize stop registration independently
of unrelated tasks admitted on the same processor. The benchmark programs,
runners, public headers and workload checks are unchanged.

The first revision, `c62520d`, had already removed most of the wakeups.
Its eight-CPU Thread Ring medians were 482 and **526 ms**, so the second
series missed 500 ms. The two earlier series are retained separately below.

## Reproduction and evidence

The host was an eight-CPU AMD EPYC-Rome-v5 Linux x86_64 guest running
kernel 7.0.0-31-generic. Processes used CPU 0 or CPUs 0 through 7.
Luthr used Lua 5.5.1. The comparison used Go 1.27.2, .NET SDK 10.0.116
and runtime 10.0.16, rustc 1.100.1 with Tokio 1.54.2 and Flume 0.12.0,
and CPython 3.14.4 with one asyncio event loop at both widths.

Run each command twice from the repository root on a prepared checkout.

```sh
make benchmark-suite BENCH_RUNTIMES="luthr go rust" BENCH_SLOTS="1 8" BENCH_SAMPLES=5
make benchmark-suite BENCH_RUNTIMES="luthr go dotnet rust python3" BENCH_SLOTS="1 8" BENCH_SAMPLES=5
```

The [run manifest](runs.tsv) records revision, library hash, run ID and
sample file hash. Each TSV preserves the launch order, CPU mask, status,
answer, timed work, throughput, process times and peak RSS.

| Series | Raw samples |
| --- | --- |
| A | [Ping Pong](a/ping_pong.tsv), [Thread Ring](a/thread_ring.tsv), [Big](a/big.tsv), [Skynet](a/skynet.tsv) |
| B | [Ping Pong](b/ping_pong.tsv), [Thread Ring](b/thread_ring.tsv), [Big](b/big.tsv), [Skynet](b/skynet.tsv) |
| C | [Ping Pong](c/ping_pong.tsv), [Thread Ring](c/thread_ring.tsv), [Big](c/big.tsv), [Skynet](c/skynet.tsv) |
| D | [Ping Pong](d/ping_pong.tsv), [Thread Ring](d/thread_ring.tsv), [Big](d/big.tsv), [Skynet](d/skynet.tsv) |
| First revision A | [Ping Pong](first-a/ping_pong.tsv), [Thread Ring](first-a/thread_ring.tsv), [Big](first-a/big.tsv), [Skynet](first-a/skynet.tsv) |
| First revision B | [Ping Pong](first-b/ping_pong.tsv), [Thread Ring](first-b/thread_ring.tsv), [Big](first-b/big.tsv), [Skynet](first-b/skynet.tsv) |
