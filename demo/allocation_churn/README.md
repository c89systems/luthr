# Allocation Churn

```sh
make benchmark-allocation-churn BENCH_RUNTIMES="luthr go rust dotnet python3" BENCH_SLOTS="1 2 4 6" ALLOCATION_CHURN_ROUNDS=128
```

Each worker builds 64 full five-level binary trees per round, retains all
64 roots, then traverses them in reverse root order and drops them.
Each of the 31 nodes per tree has an integer value and two child links.
Values across the run cover 1 through the total number of nodes. The
runner checks the sum returned by the traversals.

`ALLOCATION_CHURN_WORKERS` defaults to 8 (2–256) and
`ALLOCATION_CHURN_ROUNDS` to 64 (1–10,000). The total node count,
workers × rounds × 1,984, must be at most one billion. Warmup uses two
workers and two rounds.

[Round latency](../README.md#round-latency) covers all workers. The rate
counts logical nodes, independent of each runtime's allocation strategy.
Luthr uses tables, Go uses pointers to structs, Rust uses boxes, .NET uses
class instances and Python uses slotted objects. Rust drops the trees
within the round. Tracing collectors may reclaim them later. No forced
collection is included. Peak RSS covers the whole process and does not
measure retained heap after a collection.
