"""Run one workload on the same single asyncio loop as Skynet."""

import asyncio
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from big.python3 import big
from ping_pong.python3 import ping_pong
from thread_ring.python3 import thread_ring


async def main():
    actors, slots, steps = map(int, sys.argv[2:])
    if actors < 2 or steps < 1:
        raise ValueError("invalid workload")
    if slots != len(os.sched_getaffinity(0)):
        raise ValueError("CPU mask does not match the requested width")
    benchmark, warmup = {
        "big": (big, 10),
        "thread_ring": (thread_ring, 31),
        "ping_pong": (ping_pong, 2),
    }[sys.argv[1]]
    await benchmark.run(warmup, 1000)
    print(*await benchmark.run(actors, steps), sep="\t")


if __name__ == "__main__":
    asyncio.run(main())
