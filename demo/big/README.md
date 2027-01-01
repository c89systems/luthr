# Big

Big measures sustained many-to-many messaging among independently scheduled
actors. Every actor initiates requests and serves other actors in the same
receive loop. An actor can have one request outstanding. After its final reply
it continues answering peers until all initiators finish.

```sh
make benchmark-big
make benchmark-big BIG_ACTORS=1000 BIG_ROUNDS=10000 \
    BENCH_RUNTIMES='luthr go dotnet rust python3' BENCH_SLOTS='1 8' BENCH_SAMPLES=5
```

Use the [shared runner settings](../README.md) for all comparisons.
`BIG_ACTORS` ranges from 2 to 1,000,000. `BIG_ROUNDS` ranges from 1 to
50,000,000 per actor. The product cannot exceed 100 million requests.
Comparisons that include Luthr also require every derived mailbox capacity
to be at most 32,766. The runner reports any oversized mailbox before
launching the comparison.
Each request and reply count as two messages together.

| Actors | Rounds per actor | Messages |
| ---: | ---: | ---: |
| 100 (default) | 10,000 | 2,000,000 |
| 1,000 | 10,000 | 20,000,000 |
| 10,000 | 1,000 | 20,000,000 |
| 100,000 | 100 | 20,000,000 |
| 1,000,000 | 10 | 20,000,000 |

The last four profiles hold traffic constant while changing the live
population. Large profiles may exceed available memory or host mapping limits.
The runner leaves host limits unchanged.

## Protocol

Actors have IDs 1 through N. Each seeds its random state with its ID, then
advances it once per request with `state = state * 48271 % 2147483647`.
The zero-based index `state % (N - 1)` selects from the ascending list of
peers excluding the sender. All runtimes therefore use the same routes even
when scheduling changes the order of delivery.

A setup pass counts incoming requests by destination. Mailbox capacity is
`min(N, incoming + 1)`. At most one request from each other actor can be
pending, and at most one start signal or own reply can coexist with them.
This bound lets actors answer each other without circular waits for space.
The sum of capacities is at most the number of requests plus N. The pass
stores counts only. Each actor regenerates its destinations while timed.

After a warmup of 10 actors and 1,000 rounds, the measured interval starts
before sending the first start signal and ends after the final completion
report. Zero signals start and stop. Positive tickets `round * N + sender`
use zero-based rounds. The negative ticket acknowledges a request. Each
initiator checks its replies in order. Shutdown checks each inbound count,
the total completed requests and the sum of received tickets
`M * (M + 1) / 2` for M requests. The default sum is 500,000,500,000.
Control traffic is excluded from the message count.
