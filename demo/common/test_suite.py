"""Check protocols, evidence files, and failure handling on native Linux."""

import asyncio
import csv
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

DEMO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(DEMO))
from big.python3 import big
from common.python3.rendezvous import Rendezvous
from ping_pong.python3 import ping_pong
from thread_ring.python3 import thread_ring


class Protocols(unittest.IsolatedAsyncioTestCase):
    async def test_big(self):
        # Observe delivery independently of the workload's route and counters.
        queues = []
        received = []

        class Inbox(asyncio.Queue):
            def __init__(self, capacity):
                super().__init__(capacity)
                queues.append(self)

            async def get(self):
                msg = await super().get()
                received.append((msg, queues.index(self) + 1))
                return msg

        for n, rounds in [(2, 1), (17, 1), (7, 29)]:
            queues.clear()
            received.clear()
            with patch.object(big.asyncio, "Queue", Inbox):
                checksum, ns = await big.run(n, rounds)
            count = n * rounds
            self.assertEqual(checksum, count * (count + 1) // 2)
            self.assertGreater(ns, 0)
            expected = []
            inbound = [0] * n
            for actor in range(1, n + 1):
                peers = [p for p in range(1, n + 1) if p != actor]
                expected.extend([(0, actor), (0, actor)])
                for step in range(rounds):
                    state = actor * pow(48271, step + 1, 2147483647) % 2147483647
                    peer = peers[state % len(peers)]
                    inbound[peer - 1] += 1
                    ticket = step * n + actor
                    expected.extend([(ticket, peer), (-ticket, actor)])
            self.assertCountEqual(received, expected)
            self.assertEqual([q.maxsize for q in queues], [min(n, k + 1) for k in inbound])

    async def test_token_and_echo(self):
        transfers = []
        send = Rendezvous.send

        async def record(channel, value):
            transfers.append((channel, value))
            await send(channel, value)

        with patch.object(Rendezvous, "send", record):
            for hops in (1, 7, 31):
                transfers.clear()
                winner, ns = await thread_ring.run(7, hops)
                self.assertEqual(winner, 1 + hops % 7)
                self.assertGreater(ns, 0)
                control = transfers[0][0]
                data = [(c, v) for c, v in transfers if c != control and v >= 0]
                self.assertEqual([v for _, v in data], list(range(hops, -1, -1)))
                self.assertEqual(len(set(c for c, _ in data)), min(hops + 1, 7))
                for i, (channel, _) in enumerate(data):
                    self.assertIs(channel, data[i % 7][0])
            transfers.clear()
            result, ns = await ping_pong.run(2, 13)
            self.assertEqual(result, 13)
            self.assertGreater(ns, 0)
            control = transfers[0][0]
            values = [v for c, v in transfers if c != control]
            self.assertEqual(values, [0] + [i for i in range(1, 14) for _ in range(2)])


def table(path):
    with path.open() as stream:
        return list(csv.DictReader(stream, delimiter="\t"))


@unittest.skipUnless(Path("/usr/bin/time").exists() and shutil.which("taskset")
                     and shutil.which("timeout"), "requires the Linux benchmark tools")
class Runner(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(dir=Path.cwd())
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def invoke(self, script, binary, code=0, **options):
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("BENCH_", "SKYNET_", "BIG_", "THREAD_RING_", "PING_PONG_",
                                 "SNAPSHOT_", "BOUNDED_BUFFER_", "MANDELBROT_", "POLICY_ENGINE_",
                                 "FAIRNESS_", "WAKEUP_STORM_", "ALLOCATION_CHURN_"))}
        env.update(BENCH_SLOTS="1", BENCH_SAMPLES="2")
        env.update(options)
        result = subprocess.run(
            ["bash", DEMO / script, binary, CLOCK, self.root / "results"],
            text=True, capture_output=True, env=env, timeout=60,
        )
        self.assertEqual(result.returncode, code, result.stdout + result.stderr)
        return result

    def test_big_rejects_an_oversized_mailbox_before_comparison(self):
        result = self.invoke("big/run.sh", LUTHR, code=2, BIG_ACTORS="48272", BIG_ROUNDS="1",
                             BIG_RUNTIMES="python3 luthr")
        self.assertIn("actor 1 needs mailbox capacity 44488", result.stderr)
        self.assertFalse((self.root / "results").exists())

    def test_suite(self):
        self.invoke("common/suite.sh", LUTHR, BENCH_RUNTIMES="luthr python3",
                    SKYNET_LEAVES="100", BIG_ACTORS="17", BIG_ROUNDS="65",
                    THREAD_RING_ACTORS="7", THREAD_RING_HOPS="23", PING_PONG_ROUNDS="37",
                    BOUNDED_BUFFER_PAIRS="4", BOUNDED_BUFFER_ITEMS="65",
                    SNAPSHOT_READERS="2", SNAPSHOT_UPDATES="2", MANDELBROT_SIZE="32",
                    POLICY_ENGINE_READERS="3", POLICY_ENGINE_ROUNDS="3",
                    FAIRNESS_WORKERS="3", FAIRNESS_ROUNDS="8",
                    WAKEUP_STORM_WORKERS="17", WAKEUP_STORM_ROUNDS="101",
                    ALLOCATION_CHURN_WORKERS="2", ALLOCATION_CHURN_ROUNDS="3")
        rounds = {"policy_engine": 3, "fairness": 8, "wakeup_storm": 101, "allocation_churn": 3}
        for name, field, result, units in [
            ("skynet", "sum", 4950, 111), ("big", "ticket_sum", 611065, 2210),
            ("thread_ring", "winner", 3, 23), ("ping_pong", "echoes", 37, 74),
            ("bounded_buffer", "ticket_sum", 33930, 260),
            ("snapshot", "key_sum", 536903680, 65536),
            ("mandelbrot", "weighted_iterations", 667940, 1024),
            ("policy_engine", "decision_sum", 45093888, 36864),
            ("fairness", "seed_sum", 300, 8),
            ("wakeup_storm", "ticket_sum", 1717*1718//2, 1717),
            ("allocation_churn", "node_sum", 11904*11905//2, 11904),
        ]:
            with self.subTest(name=name):
                (path,) = (self.root / "results" / name).glob("*/samples.tsv")
                rows = table(path)
                self.assertEqual([r["runtime"] for r in rows],
                                 ["luthr", "python3", "python3", "luthr"])
                metric = {"skynet": "tasks", "snapshot": "lookups", "bounded_buffer": "items",
                          "mandelbrot": "pixels", "policy_engine": "requests",
                          "fairness": "probes", "wakeup_storm": "wakeups",
                          "allocation_churn": "nodes"}.get(name, "messages")
                if name in rounds:
                    latency = table(path.parent / "latency.tsv")
                    self.assertEqual(len(latency), len(rows))
                for r in rows:
                    self.assertEqual(int(r[field]), result)
                    self.assertEqual(r["status"], "0")
                    self.assertEqual(int(r[metric]), units)
                    self.assertEqual(int(r[metric + "_per_s"]), units * 10**9 // int(r["work_ns"]))
                    self.assertEqual(int(r["cpus"]), min(os.sched_getaffinity(0)))
                    raw = path.parent / f"{r['runtime']}-1-{r['sample']}"
                    self.assertEqual(raw.with_suffix(".out").read_text().split(),
                                     [str(result), r["work_ns"]])
                    self.assertEqual(raw.with_suffix(".time").read_text().split(),
                                     [r[k] for k in ("process_s", "user_s", "system_s", "peak_kib")])
                    if name in rounds:
                        values = sorted(map(int, raw.with_suffix(".latency").read_text().splitlines()))
                        self.assertEqual(len(values), rounds[name])
                        self.assertGreaterEqual(values[0], 0)
                        self.assertLessEqual(sum(values), int(r["work_ns"]))
                        (row,) = [item for item in latency if item["runtime"] == r["runtime"]
                                  and item["sample"] == r["sample"]]
                        self.assertEqual(row["status"], "0")
                        self.assertEqual(int(row["rounds"]), len(values))
                        self.assertEqual(int(row["p50_ns"]), values[(len(values)-1)//2])
                        self.assertEqual(int(row["p99_ns"]), values[(99*len(values)-1)//100])
                        self.assertEqual(int(row["max_ns"]), values[-1])
                summary = table(path.parent / "summary.tsv")
                self.assertEqual(len(summary), 2)
                for row in summary:
                    times = [int(r["work_ns"]) for r in rows if r["runtime"] == row["runtime"]]
                    median = statistics.median(times)
                    self.assertAlmostEqual(float(row["median_ms"]), median / 1e6, delta=0.000001)
                    self.assertEqual(row["completed"], "2")
                    if name != "skynet":
                        self.assertEqual(row["p95_ms"], "-")
                        self.assertAlmostEqual(float(row[metric + "_per_s"]), units * 1e9 / median, delta=0.5)
                    if name == "ping_pong":
                        self.assertAlmostEqual(float(row["ns_per_round_trip"]), median / 37, delta=0.001)
                    if name == "thread_ring":
                        self.assertAlmostEqual(float(row["ns_per_hop"]), median / 23, delta=0.001)

    def test_invalid_controls(self):
        for name, key, value in [
            ("big", "BIG_ACTORS", "1"), ("big", "BIG_ROUNDS", "10000001"),
            ("thread_ring", "THREAD_RING_HOPS", "0"), ("thread_ring", "THREAD_RING_ACTORS", "1"),
            ("ping_pong", "PING_PONG_ROUNDS", "01"), ("ping_pong", "BENCH_SLOTS", "1 1"),
            ("bounded_buffer", "BOUNDED_BUFFER_PAIRS", "1024"),
            ("snapshot", "SNAPSHOT_READERS", "1"), ("mandelbrot", "MANDELBROT_SIZE", "42"),
            ("skynet", "SKYNET_BATCH", "3"), ("skynet", "BENCH_RUNTIMES", "go go"),
            ("policy_engine", "POLICY_ENGINE_READERS", "1"), ("fairness", "FAIRNESS_ROUNDS", "0"),
            ("wakeup_storm", "WAKEUP_STORM_WORKERS", "16385"),
            ("allocation_churn", "ALLOCATION_CHURN_ROUNDS", "10001"),
        ]:
            with self.subTest(key=key):
                self.invoke(name + "/run.sh", LUTHR, 2, **{key: value})
        self.assertFalse((self.root / "results").exists())

    def test_incomplete(self):
        # A wrong checksum followed by a valid answer must not yield a median.
        binary = self.root / "fake"
        binary.write_text("""#!/bin/sh
if [ "$1" = -v ]; then exit 0; fi
if [ -e "$0.ran" ]; then printf '5\\t20\\n'; else touch "$0.ran"; printf '4\\t10\\n'; fi
""")
        binary.chmod(0o700)
        self.invoke("ping_pong/run.sh", binary, 1, PING_PONG_ROUNDS="5",
                    BENCH_SAMPLES="1", PING_PONG_SAMPLES="2")
        (path,) = (self.root / "results").glob("*/samples.tsv")
        self.assertEqual([r["status"] for r in table(path)], ["invalid", "0"])
        (summary,) = table(path.parent / "summary.tsv")
        self.assertEqual(summary["completed"], "1")
        self.assertEqual(summary["attempted"], "2")
        for key in ("median_ms", "messages_per_s", "p95_ms", "ns_per_round_trip"):
            self.assertEqual(summary[key], "-")

    def test_tail_and_timeout(self):
        binary = self.root / "sample"
        binary.write_text("""#!/bin/sh
if [ "$1" = -v ]; then exit 0; fi
n=0
if [ -e "$0.count" ]; then read -r n < "$0.count"; fi
n=$((n+1))
echo "$n" > "$0.count"
if [ "$n" = 21 ]; then exit 124; fi
printf '3\\t%d000000\\n' "$n"
""")
        binary.chmod(0o700)
        self.invoke("thread_ring/run.sh", binary, THREAD_RING_ACTORS="7",
                    THREAD_RING_HOPS="23", BENCH_SAMPLES="20")
        (path,) = (self.root / "results").glob("*/summary.tsv")
        (row,) = table(path)
        self.assertEqual(float(row["median_ms"]), 10.5)
        self.assertEqual(float(row["p95_ms"]), 19)
        self.invoke("thread_ring/run.sh", binary, 1, BENCH_SAMPLES="1")
        (failed,) = set((self.root / "results").glob("*/summary.tsv")) - {path}
        self.assertEqual(table(failed.parent / "samples.tsv")[0]["status"], "124")
        self.assertEqual(table(failed)[0]["median_ms"], "-")


if __name__ == "__main__":
    LUTHR, CLOCK = sys.argv[1:3]
    unittest.main(argv=sys.argv[:1])
