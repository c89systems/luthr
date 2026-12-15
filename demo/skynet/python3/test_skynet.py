import asyncio
import unittest
from unittest.mock import patch

import skynet


class SkynetTests(unittest.IsolatedAsyncioTestCase):
    async def test_rendezvous(self):
        channel = skynet.Rendezvous()
        first = asyncio.create_task(channel.send(1))
        second = asyncio.create_task(channel.send(2))
        await asyncio.sleep(0)
        self.assertFalse(first.done())
        self.assertFalse(second.done())
        self.assertEqual(await channel.recv(), 1)
        await first
        self.assertFalse(second.done())
        self.assertEqual(await channel.recv(), 2)
        await second

        receiver = asyncio.create_task(channel.recv())
        await asyncio.sleep(0)
        self.assertFalse(receiver.done())
        await channel.send(3)
        self.assertEqual(await receiver, 3)

    async def test_tree(self):
        node = skynet.node
        for batch in (1, 2, 5, 10):
            tasks = set()
            leaves = []
            starts = []
            root = None
            replies = []
            recv = skynet.Rendezvous.recv

            async def visit(group, parent, first, size, width):
                nonlocal root
                tasks.add(asyncio.current_task())
                if size == 100:
                    root = asyncio.current_task()
                elif size == 10:
                    starts.append(first)
                else:
                    leaves.append(first)
                await node(group, parent, first, size, width)

            async def receive(channel):
                value = await recv(channel)
                if asyncio.current_task() is root:
                    self.assertEqual(len(starts), (len(replies) // batch + 1) * batch)
                    replies.append(value)
                return value

            with patch.object(skynet, "node", visit), patch.object(
                skynet.Rendezvous, "recv", receive
            ):
                total, elapsed = await skynet.run(100, batch)
            self.assertEqual(total, 4950)
            self.assertGreater(elapsed, 0)
            self.assertEqual(len(tasks), 111)
            self.assertEqual(sorted(leaves), list(range(100)))
            self.assertEqual(len(replies), 10)


if __name__ == "__main__":
    unittest.main()
