"""Run one workload on the same single asyncio loop as Skynet."""

import asyncio
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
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
    benchmark, warmup, warm_steps = {
        "big": (big, 10, 1000),
        "thread_ring": (thread_ring, 31, 1000),
        "ping_pong": (ping_pong, 2, 1000),
        "bounded_buffer": (bounded_buffer, 2, 1000),
        "snapshot": (snapshot, 2, 2),
        "mandelbrot": (mandelbrot, 32, 128),
    }[sys.argv[1]]
    await benchmark.run(warmup, warm_steps)
    print(*await benchmark.run(actors, steps), sep="\t")


if __name__ == "__main__":
    asyncio.run(main())
