from common.python3 import rounds


async def run(n, count):
    def work(i, step):
        seed = x = (step-1)*n+i+1
        for _ in range(16384):
            x = x*48271 % 2147483647
        if x != seed*1706997846 % 2147483647:
            raise ValueError("wrong CPU result")
        return seed

    return await rounds.run(n, count, work, probe=True)
