import asyncio
from time import perf_counter_ns


async def run(n, items):
    buffer = asyncio.Queue(64)
    ready, start = asyncio.Queue(2*n), asyncio.Queue(2*n)
    sums, squares = asyncio.Queue(2*n), asyncio.Queue(n)
    total = n*items

    async def produce(base):
        await ready.put(True)
        await start.get()
        for i in range(1, items+1):
            await buffer.put(base+i)
        await sums.put(0)

    async def consume():
        tickets = square = 0
        await ready.put(True)
        await start.get()
        for _ in range(items):
            v = await buffer.get()
            if not 0 < v <= total:
                raise ValueError("invalid ticket")
            tickets += v
            square += v*v
        await sums.put(tickets)
        await squares.put(square)

    async with asyncio.TaskGroup() as group:
        for i in range(n):
            group.create_task(produce(i*items))
            group.create_task(consume())
        for _ in range(2*n):
            await ready.get()
        before = perf_counter_ns()
        for _ in range(2*n):
            await start.put(True)
        tickets = square = 0
        for _ in range(2*n):
            tickets += await sums.get()
        for _ in range(n):
            square += await squares.get()
        elapsed = perf_counter_ns() - before
    if tickets != total*(total+1)//2 or square != total*(total+1)*(2*total+1)//6:
        raise ValueError("invalid totals")
    return tickets, elapsed
