# Wakeup Storm

```sh
make benchmark-wakeup-storm BENCH_RUNTIMES="luthr go rust dotnet python3" BENCH_SLOTS="1 2 4 6"
```

The coordinator releases a fixed population of persistent workers one
channel at a time, then collects one reply per worker. The workers check
the round number and return a unique ticket. With N workers and R rounds,
the tickets cover 1 through N × R and the runner checks their sum.
Each release counts as one logical wakeup. A worker can consume a buffered
release before parking, so this count cannot be interpreted as OS wakeups.

`WAKEUP_STORM_WORKERS` defaults to 2,048 (2–16,384) and
`WAKEUP_STORM_ROUNDS` to 100 (1–10,000). Warmup uses 32 workers and
four rounds. To compare smaller bursts with the same 204,800 releases,
set `WAKEUP_STORM_WORKERS=128 WAKEUP_STORM_ROUNDS=1600`.

[Round latency](../README.md#round-latency) includes dispatch, scheduling,
contention on the shared reply queue and collection of the last ticket.
This workload deliberately includes the serial coordinator. It excludes
worker creation and the initial readiness barrier.
