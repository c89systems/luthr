# Ping Pong

Two independently scheduled actors exchange numbered requests and echoes
over two zero-capacity channels. Ping waits for each reply before issuing
the next request. This gives a direct measure of round-trip handoff cost.

```sh
make benchmark-ping-pong
make benchmark-ping-pong PING_PONG_ROUNDS=500000 \
    BENCH_RUNTIMES='luthr go dotnet rust python3' BENCH_SLOTS='1 8' BENCH_SAMPLES=5
```

`PING_PONG_ROUNDS` defaults to 500,000 and accepts 1 to 1,000,000,000.
See the [shared runner settings](../README.md).

The warmup uses 1,000 round trips. Once both measured actors report ready,
the coordinator starts the clock and sends zero to Ping. Pong echoes every
request unchanged. Ping checks every sequence number and reports the number
of completed round trips. Receipt of this report ends the timed interval.
The default workload transfers one million data messages. Control messages
are excluded from the count. `ns_per_round_trip` divides the median timed
interval by the number of round trips.
