import asyncio
from time import perf_counter_ns

from common.python3.rendezvous import Rendezvous


def route(state, actor, n):
    state = state * 48271 % 2147483647
    peer = 1 + state % (n - 1)
    return state, peer + (peer >= actor)


async def worker(actor, rounds, boxes, control, expected):
    n = len(boxes)
    inbox = boxes[actor - 1]
    state = actor
    sent = received = waiting = total = 0
    await control.send(0)
    while True:
        msg = await inbox.get()
        if msg == 0 and sent == rounds:
            break
        if msg > 0:
            sender = (msg - 1) % n
            received += 1
            total += msg
            await boxes[sender].put(-msg)
        else:
            if msg != -waiting:
                raise RuntimeError("unexpected reply")
            if sent == rounds:
                await control.send(sent)
            else:
                state, peer = route(state, actor, n)
                waiting = sent * n + actor
                sent += 1
                await boxes[peer - 1].put(waiting)
    if received != expected:
        raise RuntimeError("wrong inbound count")
    await control.send(total)


async def run(n, rounds):
    incoming = [0] * n
    for actor in range(1, n + 1):
        state = actor
        for _ in range(rounds):
            state, peer = route(state, actor, n)
            incoming[peer - 1] += 1
    boxes = [asyncio.Queue(min(n, count + 1)) for count in incoming]
    control = Rendezvous()
    async with asyncio.TaskGroup() as group:
        for i, count in enumerate(incoming):
            group.create_task(worker(i + 1, rounds, boxes, control, count))
        for _ in range(n):
            await control.recv()
        start = perf_counter_ns()
        for inbox in boxes:
            await inbox.put(0)
        completed = 0
        for _ in range(n):
            completed += await control.recv()
        elapsed = perf_counter_ns() - start
        for inbox in boxes:
            await inbox.put(0)
        checksum = 0
        for _ in range(n):
            checksum += await control.recv()
    total = n * rounds
    if completed != total or checksum != total * (total + 1) // 2:
        raise RuntimeError("wrong Big result")
    return checksum, elapsed
