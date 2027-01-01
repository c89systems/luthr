"""Compare executable-pool capacities with the scheduled Luthr host."""

import argparse
import csv
import itertools
import json
from pathlib import Path
import statistics
import subprocess


HERE = Path(__file__).resolve().parent
CASES = (
    ("parallel.lua", "integers", 131072),
    ("parallel.lua", "native_direct", 32768),
    ("apps/ledger.lua", "ledger", 12000),
    ("apps/event_report.lua", "event_report", 4096),
)
METRICS = ("execution_wall_ns", "execution_cpu_ns", "completion_p95_ns",
           "lua_retained_bytes", "rss_kib", "rss_hwm_kib", "virtual_kib")


def binary_argument(text):
    capacity, _, path = text.partition("=")
    if not capacity.isdecimal() or not path:
        raise argparse.ArgumentTypeError("expected a capacity and executable as CAPACITY=PATH")
    return int(capacity), Path(path).resolve(strict=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("binaries", nargs="+", type=binary_argument)
    args = parser.parse_args()
    tasks, samples = 8, 3
    candidates = len(args.binaries)
    pairs = max(4, 2 * candidates)
    capacity = json.loads(subprocess.check_output([args.binaries[0][1], "--capacity"]))
    widths = sorted({1, min(3, capacity["scheduler_slots"])})
    args.output.mkdir(parents=True, exist_ok=True)
    with (args.output / "samples.jsonl").open("w") as raw, \
            (args.output / "summary.csv").open("w", newline="") as summary:
        columns = ("workload", "collector", "workers", "limit", "phase", *METRICS)
        writer = csv.DictWriter(summary, columns)
        writer.writeheader()
        for case, collector, width in itertools.product(
                CASES, ("incremental", "generational"), widths):
            script, workload, iterations = case
            dimensions = dict(workload=workload, collector=collector, workers=width)
            groups = {limit: {"cold": [], "warm": []} for limit, _ in args.binaries}
            checksum = None
            for pair in range(pairs):
                offset = pair % candidates
                order = args.binaries[offset:] + args.binaries[:offset]
                if (pair // candidates) % 2:
                    order.reverse()
                for limit, binary in order:
                    result = subprocess.check_output([
                        binary, HERE / script, workload, collector, str(width), "0",
                        str(tasks), str(iterations), str(samples), "0", "0",
                        "default-allocator", "hash-seed=21",
                    ], timeout=30, text=True)
                    rows = [json.loads(line) for line in result.splitlines()]
                    if len(rows) != samples:
                        raise RuntimeError(f"Incomplete samples for {workload}/{collector}/{width}/{limit}")
                    for index, row in enumerate(rows):
                        if checksum is None:
                            checksum = row["checksum"]
                        if (row["checksum"] != checksum or row["completed"] != tasks
                                or row["parallelism"] != width):
                            raise RuntimeError(f"Misconfigured run for {workload}/{collector}/{width}/{limit}")
                        phase = "warm" if index else "cold"
                        groups[limit][phase].append(row)
                        print(json.dumps({**row, **dimensions, "limit": limit,
                                          "phase": phase, "pair": pair + 1}), file=raw)
            for limit, phases in groups.items():
                for phase, rows in phases.items():
                    medians = {key: statistics.median(row[key] for row in rows) for key in METRICS}
                    writer.writerow(dict(**dimensions, limit=limit, phase=phase, **medians))
            raw.flush()
            summary.flush()
            print(f"{workload}/{collector}/{width} completed", flush=True)


if __name__ == "__main__":
    main()
