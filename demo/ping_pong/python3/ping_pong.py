import asyncio
from time import perf_counter_ns

from common.python3.rendezvous import Rendezvous


async def run(n, rounds):
    if n != 2:
        raise ValueError("expected two actors")
    request, reply, control = Rendezvous(), Rendezvous(), Rendezvous()

    async def ping():
        await control.send(0)
        if await reply.recv() != 0:
            raise RuntimeError("unexpected start")
        for i in range(1, rounds + 1):
            await request.send(i)
            if await reply.recv() != i:
                raise RuntimeError("wrong echo")
        await control.send(rounds)

    async def pong():
        await control.send(0)
        for _ in range(rounds):
            await reply.send(await request.recv())

    async with asyncio.TaskGroup() as group:
        group.create_task(ping())
        group.create_task(pong())
        await control.recv()
        await control.recv()
        start = perf_counter_ns()
        await reply.send(0)
        result = await control.recv()
        elapsed = perf_counter_ns() - start
    if result != rounds:
        raise RuntimeError("wrong round count")
    return result, elapsed
