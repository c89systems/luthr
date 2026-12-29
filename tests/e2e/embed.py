"""Rotate fresh host processes on a common CPU mask and keep every attempt."""
import csv
import hashlib
import json
import os
from pathlib import Path
import platform
import resource
import statistics
import subprocess
import sys
import tempfile
import time


FIELDS = ("service_ns final_gc_cpu_ns completed wall_ns cpu_ns p50_ns p99_ns "
          "host_wait_ns busy allocations requested_bytes heap_before heap_after "
          "latest_read publish_ns max_publish_ns").split()
CASES = "operation mode readers routes varied updates metered collector".split()
SDK = {"idle", "registered", "per-thread"}
WAITS = "wait_p99_ns outside_wait_p99_ns tail_wait_ns tail_service_ns".split()
# Coprime to the two, three or four shared libraries in a comparison.
LIBRARY_SLOTS = 5


def cases(suite, budget):
    if suite == "contention":
        for case in cases("concurrent", budget):
            _, mode, readers, _, _, updates, _, _ = case
            if mode in ("fresh", "reuse", "idle") and (readers > 1 or updates):
                yield case
        return
    if suite in ("all", "serial"):
        for collector in ("incremental", "generational"):
            for routes in (64, 16384):
                for op in ("constant", "lookup", "eager", "lazy"):
                    yield op, "fresh", 1, routes, 0, 0, 0, collector
                for op in ("lookup", "eager", "lazy"):
                    yield op, "reuse", 1, routes, 0, 0, 0, collector
    if suite in ("all", "memory"):
        for op in ("constant", "lookup", "eager", "lazy"):
            yield op, "fresh", 1, 16384, 0, 0, 1, "generational"
        yield "lookup", "reuse", 1, 16384, 0, 0, 1, "generational"
    if suite in ("all", "concurrent"):
        for readers in range(1, budget + 1):
            for mode in ("fresh", "reuse", "separate", "idle", "registered", "per-thread"):
                yield "lookup", mode, readers, 16384, 1, 0, 0, "generational"
            if readers == budget:
                for mode in ("fresh", "reuse", "idle", "registered", "per-thread"):
                    yield "lookup", mode, readers, 16384, 1, 4, 0, "generational"
                for mode in ("fresh", "separate"):
                    yield "eager", mode, readers, 16384, 0, 0, 0, "generational"


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def stage_library(slot, image, expected):
    # Keep the same inode and common file pages across a sample. Truncating
    # before the write would discard the pages we are trying to reuse.
    with slot.open("r+b") as output:
        output.write(image)
        output.truncate()
    if digest(slot) != expected:
        sys.exit(f"Staged library checksum mismatch: {slot}")
    return slot


def attempt(directory, token, program, library, policy, args, mask, extra):
    cmd = ["taskset", "-c", mask]
    if library:
        cmd.extend(["env", f"LD_PRELOAD={library}", f"EMBED_LIBRARY={library}"])
    cmd.extend([program, policy, *map(str, args)])
    try:
        proc = subprocess.run(cmd, capture_output=True, timeout=180, check=False)
    except subprocess.TimeoutExpired as e:
        proc = subprocess.CompletedProcess(cmd, "timeout", e.stdout or b"", e.stderr or b"")
    for suffix, data in [("out", proc.stdout), ("err", proc.stderr)]:
        if data:
            (directory / f"{token}.{suffix}").write_bytes(data)
    if proc.returncode:
        return {"status": proc.returncode}
    values = proc.stdout.split()
    if len(values) != len(FIELDS) + len(extra) or not all(v.isdigit() for v in values):
        return {"status": "invalid"}
    row = dict(zip(extra + FIELDS, map(int, values)))
    if extra == WAITS and (row["wait_p99_ns"] > row["p99_ns"] or
                           row["outside_wait_p99_ns"] > row["p99_ns"] or
                           not (row["tail_wait_ns"] <= row["host_wait_ns"] <= row["service_ns"]) or
                           not (row["tail_wait_ns"] <= row["tail_service_ns"] <= row["service_ns"]) or
                           not row["tail_service_ns"]):
        return {"status": "invalid"}
    if (row["completed"] != args[2] * args[3] or not row["wall_ns"] or
            row["p50_ns"] > row["p99_ns"] or row["latest_read"] > args[6]):
        return {"status": "invalid"}
    return dict(status=0, **row)


def main():
    binary, candidate, upstream, output = map(Path, sys.argv[1:5])
    standalone = Path(sys.argv[7]).resolve(strict=True) if len(sys.argv) > 7 else None
    suite = os.getenv("EMBED_SUITE", "all")
    calls = int(os.getenv("EMBED_CALLS", "50000"))
    samples = int(os.getenv("EMBED_SAMPLES", "5"))
    if suite not in ("all", "serial", "memory", "concurrent", "contention"):
        sys.exit("EMBED_SUITE must be all, serial, memory, concurrent or contention")
    if standalone and suite != "serial":
        sys.exit("The standalone executor requires EMBED_SUITE=serial")
    contention = suite == "contention"
    suffix = "_waits" if contention else ""
    if not (4 <= calls <= 10000000 and 1 <= samples <= 999):
        sys.exit("EMBED_CALLS must be 4..10000000 and EMBED_SAMPLES 1..999")
    cpus = sorted(os.sched_getaffinity(0))[:3]
    libs = {"upstream": upstream}
    if standalone:
        libs["serial"] = candidate
        programs = {"upstream": binary / "embed_upstream", "serial": standalone}
    else:
        for name in ("release", "baseline"):
            path = os.getenv("EMBED_" + name.upper())
            if path:
                libs[name] = Path(path).resolve(strict=True)
        libs["luthr"] = candidate
        hosts = ("upstream", "luthr") if contention else ("upstream", "luthr", "sweep")
        programs = {k: binary / ("embed_" + k + suffix) for k in hosts}
    policy = Path(__file__).with_suffix(".lua")
    root = policy.parents[2]
    output.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%dT%H%M%SZ-", time.gmtime()),
                                      dir=output))
    print("Embedding results:", directory, flush=True)
    images = {name: path.read_bytes() for name, path in libs.items()}
    hashes = {name: hashlib.sha256(image).hexdigest() for name, image in images.items()}
    for path in [policy, policy.with_suffix(".c"), Path(__file__), *programs.values()]:
        hashes[path.name] = digest(path)
    git = subprocess.run(["git", "-C", root, "rev-parse", "HEAD"], capture_output=True)
    metadata = dict(revision=git.stdout.decode().strip(), sha256=hashes, samples=samples,
                    calls_per_reader=calls, suite=suite, affinity=cpus, platform=platform.platform(),
                    config=sys.argv[5], compiler=sys.argv[6], lua="5.5.1", seed=0,
                    library_slots=min(samples, LIBRARY_SLOTS))
    (directory / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    failed = False
    with tempfile.TemporaryDirectory(dir=directory) as scratch, \
            (directory / "samples.tsv").open("w") as data, \
            (directory / "summary.tsv").open("w") as summary:
        slots = [Path(scratch) / f"{i}.so" for i in range(metadata["library_slots"])]
        for slot in slots:
            slot.touch()
        diagnostics = WAITS if contention else []
        raw = csv.DictWriter(data, ["case", "runtime", *CASES, "cpus", "sample", "status",
                                    *FIELDS, "sweep_records", *diagnostics],
                             delimiter="\t", lineterminator="\n")
        raw.writeheader()
        table = csv.writer(summary, delimiter="\t", lineterminator="\n")
        metrics = ["requests_s", "mean_ns", "p50_ns", "p99_ns", "cpu_ns_per_call",
                   "wait_ns_per_call", "allocs_per_call", "bytes_per_call", "swept_per_call"]
        if contention:
            metrics.extend(["wait_p99_ns", "outside_wait_p99_ns", "tail_wait_pct"])
        table.writerow(["case", "runtime", *CASES, "successes", *metrics])
        selected = list(cases(suite, len(cpus)))
        if standalone:
            selected.extend((*case[:4], 1, *case[5:]) for case in tuple(selected)
                            if case[0] != "constant")
        for index, case in enumerate(selected, 1):
            op, mode, readers, routes, varied, updates, metered, gc = case
            mask = ",".join(map(str, cpus if not standalone and (varied or readers > 1) else cpus[:1]))
            runtimes = [k for k in libs if mode not in SDK or k != "upstream"]
            if metered:
                runtimes.append("sweep")
            results = {k: [] for k in runtimes}
            args = [op, mode, readers, calls, routes, varied, updates, metered, gc]
            for sample in range(1, samples + 1):
                turn = (sample - 1) % len(runtimes)
                slot = slots[(sample - 1) % len(slots)]
                for name in runtimes[turn:] + runtimes[:turn]:
                    program = programs[name] if name in programs else programs["luthr"]
                    token = f"{index}-{name}-{sample}"
                    library = None if name == "sweep" else stage_library(slot, images[name], hashes[name])
                    row = attempt(directory, token, program, library, policy, args,
                                  mask, ["sweep_records"] if name == "sweep" else diagnostics)
                    raw.writerow(dict(zip(CASES, case), case=index, runtime=name, cpus=mask,
                                      sample=sample, **row))
                    data.flush()
                    if row["status"]:
                        print(f"{token} failed ({row['status']})", file=sys.stderr)
                        failed = True
                    else:
                        results[name].append(row)
            for name, rows in results.items():
                values = ["-"] * len(metrics)
                if len(rows) == samples:
                    def median(f):
                        return round(statistics.median(f(r) for r in rows), 3)
                    values = [median(lambda r: 1e9*r["completed"]/r["wall_ns"]),
                              median(lambda r: r["service_ns"]/r["completed"]),
                              median(lambda r: r["p50_ns"]), median(lambda r: r["p99_ns"]),
                              median(lambda r: (r["cpu_ns"]+r["final_gc_cpu_ns"])/r["completed"]),
                              median(lambda r: r["host_wait_ns"]/r["completed"]),
                              median(lambda r: r["allocations"]/r["completed"]) if metered else "-",
                              median(lambda r: r["requested_bytes"]/r["completed"]) if metered else "-",
                              median(lambda r: r["sweep_records"]/r["completed"]) if name=="sweep" else "-"]
                    if contention:
                        values.extend([median(lambda r: r["wait_p99_ns"]),
                                       median(lambda r: r["outside_wait_p99_ns"]),
                                       median(lambda r: 100*r["tail_wait_ns"]/r["tail_service_ns"])])
                table.writerow([index, name, *case, len(rows), *values])
                print(index, name, *case, *values, flush=True)
            summary.flush()
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
