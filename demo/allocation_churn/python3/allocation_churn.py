from common.python3 import rounds


class Node:
    __slots__ = ("value", "left", "right")

    def __init__(self, base, index):
        self.value = base+index
        self.left = Node(base, index*2) if index < 16 else None
        self.right = Node(base, index*2+1) if index < 16 else None

    def total(self):
        if self.left is None:
            return self.value
        return self.value + self.left.total() + self.right.total()


async def run(n, count):
    def work(i, step):
        base = ((step-1)*n+i)*64*31
        roots = [Node(base+j*31, 1) for j in range(64)]
        return sum(root.total() for root in reversed(roots))

    return await rounds.run(n, count, work)
