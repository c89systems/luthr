# Scheduler Fairness

```sh
make benchmark-fairness BENCH_RUNTIMES="luthr go rust dotnet python3" BENCH_SLOTS="1 2 4 6" FAIRNESS_WORKERS=12 FAIRNESS_ROUNDS=130
```

A coordinator releases a short echo alongside a burst of CPU work. This
adapts the question behind Go's [BenchmarkPingPongHog](https://go.dev/src/runtime/proc_test.go)
to finite jobs so runtimes with cooperative scheduling can finish.

`FAIRNESS_WORKERS` sets the CPU worker count (2–256, default 12).
`FAIRNESS_ROUNDS` sets the number of probes (1–10,000, default 256).
Warmup uses two workers and four rounds. For balanced release order,
choose a multiple of the worker count plus one. At 12 workers, 130 rounds
exercise each position ten times.

In each round, each CPU worker performs 16,384 dependent multiplications
by 48,271 modulo 2,147,483,647 without an explicit yield. Seeds are
consecutive from one. The final state is checked against the seed times
1,706,997,846 modulo the same number. The runner verifies the sum of seeds.

The coordinator swaps the echo's release channel from the last position
into each position in turn, starting with the first. It sends once to
every channel, reads and verifies the echo on a separate channel, then
collects the CPU results. [Probe latency](../README.md#round-latency)
runs from the first release until that echo is observed, including dispatch
and any delay in rescheduling the coordinator. Probes per second includes
the wait for CPU results too. A small p50 can coexist with slow overall
completion. This measures responsiveness under bursts of runnable work,
not a bound on preemption of an infinite loop.
