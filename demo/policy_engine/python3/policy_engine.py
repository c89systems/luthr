from common.python3 import rounds


def build(paths, g):
    return g, {path: ((k >> 3) & 3, g*4096 + ((k+137*g) & 4095))
               for k, path in enumerate(paths) if k % 8 != 7}


async def run(n, count):
    paths = [f"/tenant/{k}" for k in range(4096)]
    current = build(paths, 0)

    def work(reader, step):
        nonlocal current
        if reader == n:
            current = build(paths, step)
            return 0
        last, total = step-1, 0
        for i in range(4096):
            k = (4051*i + 103*reader) & 4095
            g, routes = current
            if not last <= g <= step:
                raise ValueError("unexpected generation")
            last = g
            rule = routes.get(paths[k])
            if rule is None:
                if k % 8 != 7:
                    raise ValueError("missing route")
                total += 404
                continue
            role, route = rule
            tenant = (route-137*g) & 4095
            if route//4096 != g or tenant != k or k % 8 == 7:
                raise ValueError("inconsistent route")
            total += 403 if k & 3 < role else tenant+1
        if total != 5010432:
            raise ValueError("wrong policy result")
        return total

    result = await rounds.run(n+1, count, work)
    if current[0] != count:
        raise ValueError("missing publication")
    return result
