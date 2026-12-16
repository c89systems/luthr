# Thread Ring

One token travels through a ring of independently scheduled tasks connected
by zero-capacity channels. There is one chain of dependent handoffs, so the
CPU sweep shows how the scheduler handles a serial dependency across workers.

```sh
make benchmark-thread-ring
make benchmark-thread-ring THREAD_RING_ACTORS=503 THREAD_RING_HOPS=1000000 \
    BENCH_RUNTIMES='luthr go dotnet rust python3' BENCH_SLOTS='1 8' BENCH_SAMPLES=5
```

`THREAD_RING_ACTORS` defaults to 503 and accepts 2 to 1,000,000.
`THREAD_RING_HOPS` defaults to 1,000,000 and accepts 1 to 1,000,000,000.
See the [shared runner settings](../README.md).

The warmup uses 31 actors and 1,000 hops. For measurement the coordinator
starts the clock and sends H to actor 1. Each actor forwards the value minus
one to its successor. The actor receiving zero reports its one-based ID,
ending the timed interval when the coordinator receives it. The expected
winner is `1 + H % N`, or 37 with the defaults. After timing, the coordinator
stops all actors and verifies H + 1 visits including the initial injection.
Throughput counts H forwards. `ns_per_hop` divides the median timed interval
by H, including the amortized cost of injection and reporting.
