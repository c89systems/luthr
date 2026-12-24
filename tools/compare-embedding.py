"""Report paired time ratios from ordinary benchmark-embed runs."""

import argparse
import csv
import json
from pathlib import Path
import runpy
import statistics
import sys


RUNNER = Path(__file__).resolve().parents[1] / "tests/e2e/embed.py"


def read_run(root, reference, runner, groups):
    meta = json.loads((root / "metadata.json").read_text())
    if meta["suite"] not in ("all", "serial", "concurrent"):
        raise ValueError(f"{root} is not an ordinary timing run")
    if meta["sha256"]["embed.py"] != runner["digest"](RUNNER):
        raise ValueError(f"{root} requires the checkout that produced the samples")
    if reference not in meta["sha256"]:
        raise ValueError(f"{root} has no {reference} library")
    # Derive the expected pairs from the runner, not from surviving rows.
    cpus = meta["affinity"]
    if not cpus or meta["samples"] < 1 or meta["calls_per_reader"] < 4:
        raise ValueError(f"{root} has invalid affinity, sample count or call count")
    expected = {}
    for case, params in enumerate(runner["cases"](meta["suite"], len(cpus)), 1):
        _, mode, readers, _, varied, _, metered, _ = params
        if metered or (reference == "upstream" and mode in runner["SDK"]):
            continue
        mask = ",".join(map(str, cpus if varied or readers > 1 else cpus[:1]))
        expected[case] = (*map(str, params), mask)
    rows = {}
    with (root / "samples.tsv").open() as data:
        for row in csv.DictReader(data, delimiter="\t"):
            case = int(row["case"])
            if row["runtime"] not in ("luthr", reference) or case not in expected:
                continue
            sample = int(row["sample"])
            key = case, sample, row["runtime"]
            if key in rows or not 1 <= sample <= meta["samples"]:
                raise ValueError(f"{root} has a duplicate or unexpected sample {key}")
            if (row["status"] != "0" or
                    tuple(row[k] for k in (*runner["CASES"], "cpus")) != expected[case] or
                    int(row["completed"]) != int(row["readers"]) * meta["calls_per_reader"]):
                raise ValueError(f"{root} has a failed or mismatched sample {key}")
            times = tuple(int(row[k]) for k in ("service_ns", "p99_ns", "wall_ns"))
            if min(times) <= 0:
                raise ValueError(f"{root} has a nonpositive time in sample {key}")
            rows[key] = times
    for case, params in expected.items():
        for sample in range(1, meta["samples"] + 1):
            try:
                a = rows[case, sample, "luthr"]
                b = rows[case, sample, reference]
            except KeyError as error:
                raise ValueError(f"{root} is missing sample {error}") from error
            ratios = tuple(x / y for x, y in zip(a, b))
            groups.setdefault((case, *params), []).append(ratios)
    return {k: v for k, v in meta.items() if k not in ("revision", "samples", "library_slots")}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", type=Path, nargs="+", help="embedding results directories")
    parser.add_argument("--reference", choices=("upstream", "baseline", "release"),
                        default="upstream", help="denominator for time ratios (default: upstream)")
    args = parser.parse_args()
    runner = runpy.run_path(str(RUNNER))
    if len(set(p.resolve() for p in args.runs)) != len(args.runs):
        parser.error("Pass each results directory only once")
    groups = {}
    identity = None
    for root in args.runs:
        current = read_run(root, args.reference, runner, groups)
        if identity is not None and current != identity:
            keys = current.keys() | identity.keys()
            changed = sorted(k for k in keys if identity.get(k) != current.get(k))
            parser.error(f"{root} differs in {', '.join(changed)}")
        identity = current
    out = csv.writer(sys.stdout, delimiter="\t", lineterminator="\n")
    out.writerow(["case", *runner["CASES"], "cpus", "reference", "mean_ratio",
                  "p99_ratio", "wall_ratio", "mean_wins", "pairs"])
    for case, ratios in groups.items():
        medians = [f"{statistics.median(column):.6f}" for column in zip(*ratios)]
        out.writerow([*case, args.reference, *medians, sum(r[0] < 1 for r in ratios), len(ratios)])


if __name__ == "__main__":
    try:
        main()
    except (OSError, KeyError, TypeError, ValueError, csv.Error) as error:
        sys.exit(f"Cannot compare embedding results: {error}")
