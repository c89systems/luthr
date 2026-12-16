# Snapshot

```sh
make benchmark-snapshot BENCH_RUNTIMES="luthr go dotnet rust python3" BENCH_SLOTS="1 2 4 8"
```

A single writer builds a replacement array of 16,384 integer routes per
round and publishes its generation and routes as one immutable view.
Each of `SNAPSHOT_READERS` readers (2–1,024, default 8) visits every key
once per round, using stride 4,051 and a reader-specific offset. Every
lookup acquires the current view. The default `SNAPSHOT_UPDATES` is 32
(1–4,096). At most one billion lookups may be requested.

Generation g stores key k as `g * 16384 + ((k + 137 * g) % 16384)`.
Readers reject mixed generations, regressions, values outside the current
or previous generation and incorrect decoded keys. The coordinator waits
for all readers and the writer after each round, checks publication and
verifies the sum of decoded one-based keys at the end. Scheduling can make
a reader see just one generation in a round.

Luthr loads a shared table field, Go uses an atomic pointer, .NET uses a
volatile reference, Rust holds a standard library read lock for each
lookup, and Python reads a reference on its single event loop. Their
synchronization costs differ. Python can run a whole scan before switching
tasks. This workload compares complete implementations with the same
visibility requirement.

The warmup uses two readers and two rounds. Timing starts after readiness
with generation zero already built and includes publication, lookups,
round barriers and generation checks. See [shared settings](../README.md).
The [C embedding benchmark](../../docs/embedding-benchmark.md) separately
measures entry from host threads.
