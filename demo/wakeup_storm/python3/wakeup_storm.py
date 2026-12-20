from common.python3 import rounds


async def run(n, count):
    return await rounds.run(n, count, lambda i, step: (step-1)*n+i+1)
