# Bounded Buffer

```sh
make benchmark-bounded-buffer BENCH_RUNTIMES="luthr go dotnet rust python3" BENCH_SLOTS="1 2 4 8"
```

All producers and consumers compete for a single queue of capacity 64.
A full queue suspends producers and an empty queue suspends consumers.
`BOUNDED_BUFFER_PAIRS` sets the number of each (2–1,024, default 8).
Each producer sends `BOUNDED_BUFFER_ITEMS` consecutive tickets
(1–500,000, default 65,536). Each consumer takes the same number of
items. The combined count N is limited to one million for 64-bit arithmetic.

The warmup uses two pairs and 1,000 items per producer. After all actors
report ready, timing includes start signals, all transfers, range checks
and completion reports. The rate counts items transferred once, excluding
control traffic. The coordinator checks the sum and sum of squares against
the integers 1 through N. These checks detect many delivery errors but
cannot prove that every distinct ticket arrived exactly once.

See [shared settings and measurements](../README.md).
