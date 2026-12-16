import asyncio
from time import perf_counter_ns

SCALE = 1 << 24
LIMIT = 4*SCALE*SCALE


async def run(n, steps):
    results = asyncio.Queue(n)

    async def row(y):
        b = (2*y-n)*SCALE//n
        total = 0
        for col in range(n):
            a = (3*col-2*n)*SCALE//n
            x = z = k = 0
            while k < steps:
                xx, zz = x*x, z*z
                if xx+zz > LIMIT:
                    break
                x, z = ((xx-zz) >> 24)+a, ((2*x*z) >> 24)+b
                k += 1
            total += k
        await results.put(total*(y+1))

    async with asyncio.TaskGroup() as group:
        before = perf_counter_ns()
        for y in range(n):
            group.create_task(row(y))
        checksum = 0
        for _ in range(n):
            checksum += await results.get()
        ns = perf_counter_ns() - before
    if n == 32 and checksum != 667940:
        raise ValueError("invalid image")
    return checksum, ns
