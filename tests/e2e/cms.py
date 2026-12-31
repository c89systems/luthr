"""Short, paired runs of Luthr's collector without an external workload."""

import argparse
import csv
import hashlib
import itertools
import json
import os
from pathlib import Path
import statistics
import subprocess


WORKLOAD = Path(__file__).with_suffix(".lua")
WORKLOADS = ("churn", "graph", "growth", "weak", "ephemeron")
COLLECTORS = ("incremental", "generational")
PHASES = ("arm", "mark", "sweep", "cycle", "pause", "rendezvous")
FIELDS = (
    "execution_wall_ns execution_cpu_ns completion_p95_ns lua_live_bytes "
    "lua_peak_bytes lua_retained_bytes rss_kib rss_hwm_kib threads "
    "gc_trace_cycles gc_trace_ns gc_trace_scan_ns gc_trace_work_bytes "
    "gc_ephemeron_scan_ns gc_ephemeron_scan_tables gc_ephemeron_retry_tables "
    "gc_sweep_ns gc_sweep_scan_ns gc_sweep_records gc_sweep_empty_calls "
    "gc_stop_request_ns gc_stopped_ns gc_root_snapshot_ns gc_phase_wait_ns "
    "gc_trace_wait_ns gc_trace_zero_progress_batches gc_trace_retry_tables "
    "gc_trace_retry_threads gc_coordination_ns gc_worker_ns gc_worker_trace_calls "
    "gc_worker_sweep_calls gc_trace_assist_calls gc_sweep_assist_calls "
    "gc_hard_trace_assists gc_hard_sweep_assists gc_emergency_collections "
    "gc_barrier_records gc_allocator_calls gc_allocator_wait_ns "
    "gc_mark_peak_bytes gc_sweep_peak_bytes gc_pacer_hard_peak_bytes"
).split() + [
    f"gc_{phase}_{field}"
    for phase in PHASES
    for field in ("samples", "p50_ns", "p99_ns", "max_ns")
]


def measure(binary, mode, workload, collector, slots, tasks, iterations):
    command = [str(binary), str(WORKLOAD), workload, collector, str(slots),
               "1", str(tasks), str(iterations), "1", "1", "0"]
    if mode != "control":
        command.append("gc-phases")
    result = subprocess.run(command, capture_output=True, text=True, timeout=30)
    if result.returncode or result.stderr:
        raise RuntimeError(f"{command}: {result.returncode} {result.stderr}")
    sample = json.loads(result.stdout)
    expected = tasks * iterations * (iterations + 1) // 2
    if sample["completed"] != tasks or sample["checksum"] != expected:
        raise RuntimeError(f"Incorrect work in {mode}/{workload}/{collector}/{slots}")
    return sample


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--control", type=Path, required=True)
    parser.add_argument("--profile", type=Path, required=True)
    parser.add_argument("--reference", type=Path, help="Prior instrumented Luthr")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--build-type", default="unspecified")
    parser.add_argument("--workload", action="append", choices=WORKLOADS)
    parser.add_argument("--collector", action="append", choices=COLLECTORS)
    parser.add_argument("--slots", action="append", type=int)
    parser.add_argument("--samples", type=int, default=3)
    parser.add_argument("--tasks", type=int, default=8)
    parser.add_argument("--iterations", type=int, default=8192)
    args = parser.parse_args()
    binaries = {"control": args.control.resolve(), "profile": args.profile.resolve()}
    if args.reference:
        binaries["reference"] = args.reference.resolve()
    capacity = json.loads(subprocess.check_output([binaries["control"], "--capacity"]))
    available = min(capacity["affinity_count"],
                    max(1, (capacity["effective_cpu_milli"] + 999) // 1000))
    slots = args.slots or sorted({1, min(3, available, args.tasks)})
    if not (1 <= args.samples <= 100 and 1 <= args.tasks <= 64
            and 1024 <= args.iterations <= 1000000
            and all(1 <= width <= min(available, args.tasks) for width in slots)):
        parser.error("Choose valid sample, iteration and task counts within the CPU budget")
    args.output.mkdir(parents=True, exist_ok=True)
    metadata = {
        "capacity": capacity, "samples": args.samples, "tasks": args.tasks,
        "iterations": args.iterations, "build_type": args.build_type,
        "binaries": {name: {"path": str(path),
                            "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
                     for name, path in binaries.items()},
        "workload_sha256": hashlib.sha256(WORKLOAD.read_bytes()).hexdigest(),
    }
    (args.output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    os.environ.setdefault("GLIBC_TUNABLES", "glibc.pthread.stack_cache_size=0")
    with (args.output / "samples.jsonl").open("w") as raw, \
            (args.output / "summary.csv").open("w", newline="") as result:
        writer = csv.DictWriter(result, ["mode", "workload", "collector", "slots", *FIELDS])
        writer.writeheader()
        for workload, collector, width in itertools.product(
            args.workload or WORKLOADS, args.collector or COLLECTORS, slots
        ):
            dimensions = dict(workload=workload, collector=collector, slots=width)
            runs = {mode: [] for mode in binaries}
            modes = list(binaries)
            for index in range(args.samples):
                offset = index % len(modes)
                for mode in modes[offset:] + modes[:offset]:
                    row = measure(binaries[mode], mode, workload, collector, width,
                                  args.tasks, args.iterations)
                    print(json.dumps({**row, **dimensions, "mode": mode,
                                      "round": index + 1}), file=raw, flush=True)
                    runs[mode].append(row)
            for mode, rows in runs.items():
                medians = {field: statistics.median(row[field] for row in rows)
                           for field in FIELDS if field in rows[0]}
                writer.writerow(dict(mode=mode, **dimensions, **medians))
            result.flush()
            print(f"{workload}/{collector}/{width} completed", flush=True)


if __name__ == "__main__":
    main()
