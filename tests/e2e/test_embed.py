"""Exercise the native runner, including the wrong-library rejection path."""
import csv
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


def rows(path):
    with path.open() as stream:
        return list(csv.DictReader(stream, delimiter="\t"))


class Runner(unittest.TestCase):
    def run_suite(self, replacement=None):
        output = tempfile.TemporaryDirectory(dir=Path.cwd())
        self.addCleanup(output.cleanup)
        env = {k: v for k, v in os.environ.items() if not k.startswith("EMBED_")}
        env.update(EMBED_SUITE="memory", EMBED_SAMPLES="2", EMBED_CALLS="32")
        if replacement:
            env["EMBED_RELEASE"] = str(replacement)
        result = subprocess.run(
            [sys.executable, "-I", "-B", Path(__file__).with_name("embed.py"),
             *PROGRAMS, output.name, "test", "test"], env=env, capture_output=True,
            text=True, timeout=30)
        self.assertEqual(result.returncode, int(bool(replacement)), result.stderr)
        directory, = Path(output.name).iterdir()
        return rows(directory/"samples.tsv"), rows(directory/"summary.tsv")

    def test_samples(self):
        samples, summary = self.run_suite()
        self.assertEqual((len(samples), len(summary)), (30, 15))
        self.assertEqual([r["runtime"] for r in samples[:6]],
                         ["upstream", "luthr", "sweep", "luthr", "sweep", "upstream"])
        for row in samples:
            self.assertEqual(row["completed"], "32")
            self.assertEqual(row["status"], "0")
            self.assertLessEqual(int(row["p50_ns"]), int(row["p99_ns"]))
            self.assertEqual(row["sweep_records"].isdigit(), row["runtime"] == "sweep")
        for row in summary:
            matching = [r for r in samples if r["case"] == row["case"]
                        and r["runtime"] == row["runtime"]]
            self.assertEqual(len(matching), 2)
            self.assertAlmostEqual(float(row["mean_ns"]),
                                   sum(int(r["service_ns"]) for r in matching)/64, delta=0.001)

    def test_invalid_library(self):
        # The loader can continue after ignoring a preload. Never score that run.
        samples, summary = self.run_suite(Path(__file__))
        for row in samples:
            self.assertEqual(row["status"] != "0", row["runtime"] == "release")
        for row in summary:
            self.assertEqual(row["p99_ns"] == "-", row["runtime"] == "release")


if __name__ == "__main__":
    PROGRAMS = sys.argv[1:]
    unittest.main(argv=sys.argv[:1])
