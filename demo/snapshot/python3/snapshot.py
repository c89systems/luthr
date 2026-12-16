import asyncio
from time import perf_counter_ns

SIZE = 16384
MASK = SIZE - 1


def build(g):
    return g, [g*SIZE + ((key + g*137) & MASK) for key in range(SIZE)]


async def run(n, updates):
    current = build(0)
    starts = [asyncio.Queue(1) for _ in range(n+1)]
    done = asyncio.Queue(n+1)

    async def actor(reader, start):
        nonlocal current
        await done.put(0)
        for step in range(1, updates+1):
            if await start.get() != step:
                raise ValueError("unexpected round")
            total = 0
            if reader == n:
                current = build(step)
            else:
                last = step - 1
                for i in range(SIZE):
                    key = (i*4051 + reader*103) & MASK
                    g, routes = current
                    value = routes[key]
                    decoded = (value - g*137) & MASK
                    if not last <= g <= step or value // SIZE != g or decoded != key:
                        raise ValueError("inconsistent snapshot")
                    last = g
                    total += decoded+1
            await done.put(total)

    async with asyncio.TaskGroup() as group:
        for i, start in enumerate(starts):
            group.create_task(actor(i, start))
        for _ in starts:
            await done.get()
        before = perf_counter_ns()
        checksum = 0
        for step in range(1, updates+1):
            for start in starts:
                await start.put(step)
            for _ in starts:
                checksum += await done.get()
            if current[0] != step:
                raise ValueError("missing publication")
        elapsed = perf_counter_ns() - before
    if checksum != n*updates*SIZE*(SIZE+1)//2:
        raise ValueError("wrong key sum")
    return checksum, elapsed
