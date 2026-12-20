"""Run one workload on the same single asyncio loop as Skynet."""

import asyncio
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from allocation_churn.python3 import allocation_churn
from fairness.python3 import fairness
from policy_engine.python3 import policy_engine
from wakeup_storm.python3 import wakeup_storm
from big.python3 import big
from bounded_buffer.python3 import bounded_buffer
from snapshot.python3 import snapshot
from mandelbrot.python3 import mandelbrot
from ping_pong.python3 import ping_pong
from thread_ring.python3 import thread_ring


async def main():
    actors, slots, steps = map(int, sys.argv[2:])
    if actors < 2 or steps < 1:
        raise ValueError("invalid workload")
    if slots != len(os.sched_getaffinity(0)):
        raise ValueError("CPU mask does not match the requested width")
    benchmark, warmup, warm_steps, *expected = {
        "big": (big, 10, 1000),
        "thread_ring": (thread_ring, 31, 1000),
        "ping_pong": (ping_pong, 2, 1000),
        "bounded_buffer": (bounded_buffer, 2, 1000),
        "snapshot": (snapshot, 2, 2),
        "mandelbrot": (mandelbrot, 32, 128),
        "policy_engine": (policy_engine, 2, 2, 20041728),
        "fairness": (fairness, 2, 4, 36),
        "wakeup_storm": (wakeup_storm, 32, 4, 8256),
        "allocation_churn": (allocation_churn, 2, 2, 31494016),
    }[sys.argv[1]]
    check = await benchmark.run(warmup, warm_steps)
    if expected and check[0] != expected[0]:
        raise ValueError("wrong warmup checksum")
    result = await benchmark.run(actors, steps)
    if len(result) == 3 and (path := os.getenv("BENCH_LATENCY_FILE")):
        Path(path).write_text("".join(f"{ns}\n" for ns in result[2]))
    print(*result[:2], sep="\t")


if __name__ == "__main__":
    asyncio.run(main())
