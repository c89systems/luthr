import asyncio
from collections import deque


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
