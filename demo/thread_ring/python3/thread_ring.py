import asyncio
from time import perf_counter_ns

from common.python3.rendezvous import Rendezvous


async def member(actor, inbox, successor, control):
    await control.send(0)
    count = 0
    while True:
        token = await inbox.recv()
        if token < 0:
            break
        count += 1
        if token == 0:
            await control.send(actor)
        else:
            await successor.send(token - 1)
    await control.send(count)


async def run(n, hops):
    boxes = [Rendezvous() for _ in range(n)]
    control = Rendezvous()
    async with asyncio.TaskGroup() as group:
        for i, inbox in enumerate(boxes):
            group.create_task(member(i + 1, inbox, boxes[(i + 1) % n], control))
        for _ in range(n):
            await control.recv()
        start = perf_counter_ns()
        await boxes[0].send(hops)
        winner = await control.recv()
        elapsed = perf_counter_ns() - start
        for inbox in boxes:
            await inbox.send(-1)
        visits = 0
        for _ in range(n):
            visits += await control.recv()
    if winner != 1 + hops % n or visits != hops + 1:
        raise RuntimeError("wrong ring traversal")
    return winner, elapsed
