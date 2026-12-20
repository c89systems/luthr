# Policy Engine

```sh
make benchmark-policy-engine BENCH_RUNTIMES="luthr go rust dotnet python3" BENCH_SLOTS="1 2 4 6" POLICY_ENGINE_ROUNDS=128
```

One writer replaces a tenant routing policy while readers perform string
lookups and role checks. `POLICY_ENGINE_READERS` defaults to 8 (2–256) and
`POLICY_ENGINE_ROUNDS` to 32 (1–10,000). The product of readers, rounds
and 4,096 must be at most one billion. Warmup uses two readers and two rounds.

Paths `/tenant/0` through `/tenant/4095` and generation zero are prepared
before timing. Each round releases the readers followed by the writer.
Every reader visits all 4,096 paths in a permutation with stride 4,051 and
offset 103 times its zero-based ID. Each lookup takes one consistent view.
The writer builds a fresh string-keyed map and publishes it in one step.
The round includes construction and publication. Scheduling determines
whether a reader sees the change during that round. Each reader checks for
monotonic generations within the previous and current round, and the
coordinator checks the final generation.

For key `k`, every eighth key starting at 7 is absent and scores 404.
A caller with role `k % 4` below the required role `(k >> 3) & 3` scores 403.
Generation `g` tags each route as `4096*g + ((k + 137*g) % 4096)`.
Readers verify the tag and recover the original tenant. Authorized requests
score the decoded tenant plus one. Each scan must total 5,010,432.

Luthr shares immutable Lua tables. Go publishes an atomic pointer and .NET
uses a volatile reference. Rust acquires a read lock per lookup and swaps
the complete map under a write lock. Python executes each scan or build
on a single event loop. These choices affect the scaling comparison.

[Round latency](../README.md#round-latency) covers the entire group of
readers and one rebuild. Use the [C embedding benchmark](../../docs/embedding-benchmark.md)
for host entry and per-request timing. This demo excludes network, HTTP
parsing and C transaction construction.
