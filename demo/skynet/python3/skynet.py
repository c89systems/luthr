"""Skynet on one asyncio event loop within the runner's CPU mask."""

import asyncio
from collections import deque
import os
import sys
from time import perf_counter_ns


class Rendezvous:
    """Zero-capacity channel with many senders and a single receiver."""

    __slots__ = ("receiver", "senders")

    def __init__(self):
        self.receiver = None
        self.senders = deque()

    async def send(self, value):
        if self.receiver is not None:
            receiver, self.receiver = self.receiver, None
            receiver.set_result(value)
            return
        accepted = asyncio.get_running_loop().create_future()
        self.senders.append((value, accepted))
        await accepted

    async def recv(self):
        if self.senders:
            value, accepted = self.senders.popleft()
            accepted.set_result(None)
            return value
        self.receiver = asyncio.get_running_loop().create_future()
        return await self.receiver


async def node(group, parent, first, size, width):
    if size == 1:
        await parent.send(first)
        return
    replies = Rendezvous()
    step = size // 10
    total = 0
    for start in range(0, 10, width):
        for i in range(start, start + width):
            group.create_task(node(group, replies, first + i * step, step, 10))
        for _ in range(width):
            total += await replies.recv()
    await parent.send(total)


async def run(size, batch):
    root = Rendezvous()
    async with asyncio.TaskGroup() as group:
        start = perf_counter_ns()
        group.create_task(node(group, root, 0, size, batch))
        result = await root.recv()
        elapsed = perf_counter_ns() - start
    if result != size * (size - 1) // 2:
        raise RuntimeError("wrong Skynet sum")
    return result, elapsed


async def main():
    leaves, slots, batch = map(int, sys.argv[1:])
    if leaves not in (10**i for i in range(7)):
        raise ValueError("expected a power of ten from 1 to 1000000")
    if slots != len(os.sched_getaffinity(0)):
        raise ValueError("CPU mask does not match the requested width")
    if batch not in (1, 2, 5, 10):
        raise ValueError("root batch must divide 10")
    await run(1000, batch)
    print(*await run(leaves, batch), sep="\t")


if __name__ == "__main__":
    asyncio.run(main())
