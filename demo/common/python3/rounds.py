"""Persistent workers, individual releases and one completion barrier per round."""

import asyncio
from time import perf_counter_ns


async def run(n, count, work, probe=False):
    starts = [asyncio.Queue(1) for _ in range(n)]
    done = asyncio.Queue(n)

    async def worker(i, releases, output, job):
        await output.put(0)
        for step in range(1, count+1):
            if await releases.get() != step:
                raise ValueError("unexpected round")
            await output.put(job(i, step))

    async with asyncio.TaskGroup() as group:
        for i, releases in enumerate(starts):
            group.create_task(worker(i, releases, done, work))
        if probe:
            ping, reply = asyncio.Queue(1), asyncio.Queue(1)
            group.create_task(worker(n, ping, reply, lambda _, step: step))
            await reply.get()
        for _ in starts:
            await done.get()
        if probe:
            starts.append(ping)
        samples, total = [], 0
        before = perf_counter_ns()
        for step in range(1, count+1):
            position = (step-1) % (n+1)
            if probe:
                starts[position], starts[n] = starts[n], starts[position]
            start = perf_counter_ns()
            for releases in starts:
                await releases.put(step)
            if probe:
                if await reply.get() != step:
                    raise ValueError("wrong echo")
                samples.append(perf_counter_ns()-start)
                starts[position], starts[n] = starts[n], starts[position]
            for _ in range(n):
                total += await done.get()
            if not probe:
                samples.append(perf_counter_ns()-start)
        elapsed = perf_counter_ns()-before
    return total, elapsed, samples
