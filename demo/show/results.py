"""Read verified benchmark output and collect a self-contained recording."""
import csv
from dataclasses import dataclass
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LANGUAGES = ("luthr", "go", "rust", "dotnet", "python3")
DEMOS = ("skynet", "big", "thread_ring", "ping_pong", "bounded_buffer",
         "snapshot", "mandelbrot", "policy_engine", "fairness",
         "wakeup_storm", "allocation_churn")
LUA_WORK = ("integers", "floating_point", "tables", "closures", "strings",
            "metamethods", "coroutines", "skynet_serial", "protected_calls",
            "load_chunks", "utf8_binary", "buffered_io", "math_library",
            "module_loading", "calendar", "debug_hooks", "allocation_gc",
            "native_callbacks", "streaming")
COLLECTORS = ("incremental", "generational")


@dataclass(frozen=True)
class Measurement:
    wall: float
    cpu: float | None = None
    rss: float | None = None
    throughput: float | None = None
    p99: float | None = None


@dataclass
class Demo:
    inputs: str
    runs: dict
    failed: set
    samples: int
    cpus: str
    unit: str


@dataclass
class Recording:
    directory: Path
    info: dict
    lua: dict
    demos: dict

    @property
    def widths(self):
        return sorted({width for _, width in self.demos})


def read_table(path, delimiter=","):
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream, delimiter=delimiter))


def positive(text):
    number = float(text)
    if not math.isfinite(number) or number <= 0:
        raise ValueError(f"invalid positive measurement {text!r}")
    return number


def median_field(rows, key, convert=positive):
    return statistics.median(convert(row[key]) for row in rows)


def complete(rows, count):
    return (len(rows) == count and
            {int(row["sample"]) for row in rows} == set(range(1, count + 1)))


def load_lua(directory):
    if not all((directory / name).is_file() for name in ("metadata.json", "samples.csv")):
        return {}
    meta = json.loads((directory / "metadata.json").read_text())
    rows = read_table(directory / "samples.csv")
    grouped = {}
    for row in rows:
        grouped.setdefault((row["workload"], row["collector"], row["runtime"]), []).append(row)
    result = {}
    for workload in LUA_WORK:
        for collector in COLLECTORS:
            series = [grouped.get((workload, collector, runtime), [])
                      for runtime in ("upstream", "luthr")]
            if not all(complete(group, meta["samples"]) for group in series):
                continue
            if len({(row["repetitions"], row["checksum"])
                    for group in series for row in group}) != 1:
                continue
            try:
                result[workload, collector] = tuple(
                    Measurement(median_field(group, "wall_ns"), median_field(group, "cpu_ns"))
                    for group in series)
            except ValueError:
                continue
    return result


def demo_results(directory, spec):
    samples_path = directory / "samples.tsv"
    rows = read_table(samples_path, "\t") if samples_path.is_file() else []
    latency_path = directory / "latency.tsv"
    latency = read_table(latency_path, "\t") if latency_path.is_file() else []
    count = spec["samples"]
    for width in spec["widths"]:
        chosen = [row for row in rows if int(row["slots"]) == width]
        if chosen:
            first = chosen[0]
            fields = list(first)
            parameters = fields[1:fields.index("slots")]
            answer = fields[fields.index("status") + 1]
            rate = fields[fields.index("work_ns") + 1]
            inputs = " / ".join(f"{first[name]} {name.replace('_', ' ')}" for name in parameters)
            comparable = {(tuple(row[name] for name in parameters), row["cpus"], row[answer])
                          for row in chosen if row["status"] == "0"}
            cpus = first["cpus"] if len({row["cpus"] for row in chosen}) == 1 else "mixed"
        else:
            inputs, cpus, rate, comparable = "", "—", "units_per_s", set()
        runs, failed = {}, set(spec["runtimes"])
        for runtime in spec["runtimes"]:
            group = [row for row in chosen if row["runtime"] == runtime]
            if (not complete(group, count) or len(comparable) != 1 or
                    any(row["status"] != "0" for row in group)):
                continue
            tails = [row for row in latency
                     if row["runtime"] == runtime and int(row["slots"]) == width]
            p99 = None
            try:
                if (complete(tails, count) and
                        all(row["status"] == "0" and int(row["rounds"]) >= 100 for row in tails)):
                    p99 = median_field(tails, "p99_ns")
                runs[runtime] = Measurement(
                    median_field(group, "work_ns"),
                    statistics.median((float(row["user_s"]) + float(row["system_s"])) * 1e9
                                      for row in group),
                    median_field(group, "peak_kib"), median_field(group, rate, float), p99,
                )
            except ValueError:
                continue
            failed.remove(runtime)
        yield width, Demo(inputs, runs, failed, count, cpus, rate.replace("_per_s", "/s"))


def load_recording(directory):
    directory = directory.resolve()
    manifest = json.loads((directory / "recording.json").read_text())
    if manifest["version"] != 1:
        raise ValueError("unsupported benchmark recording version")
    demos = {}
    for name in DEMOS:
        spec = manifest["demos"][name]
        for width, demo in demo_results(directory / spec["path"], spec):
            demos[name, width] = demo
    return Recording(directory, manifest, load_lua(directory / "lua"), demos)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def git(*arguments):
    return subprocess.check_output(["git", *arguments], cwd=ROOT, text=True).strip()


def measure(command, log, env):
    with log.open("w") as stream:
        print(repr(command), file=stream, flush=True)
        return subprocess.run(command, cwd=ROOT, stdin=subprocess.DEVNULL,
                              stdout=stream, stderr=subprocess.STDOUT,
                              env=env, check=False).returncode


def capture(args, progress):
    if args.samples < 1 or args.lua_work_divisor < 1:
        raise ValueError("sample count and Lua work divisor must be positive")
    affinity = sorted(os.sched_getaffinity(0))
    if not affinity:
        raise ValueError("no CPUs available")
    env = os.environ.copy()
    for override in ("LD_PRELOAD", "LD_LIBRARY_PATH"):
        env.pop(override, None)
    env.setdefault("BENCH_RUNTIMES", " ".join(LANGUAGES))
    env.setdefault("BENCH_SLOTS", "1")
    env.setdefault("BENCH_SAMPLES", str(args.samples))
    artifacts = (args.lua, args.luthr, args.upstream, args.clock, args.library, args.reference_library)
    for runner in artifacts:
        if runner is None or not runner.is_file():
            raise ValueError(f"missing prepared benchmark artifact {runner}")
    specs = {}
    for name in DEMOS:
        prefix = name.upper()
        samples = int(env.get(f"{prefix}_SAMPLES", env["BENCH_SAMPLES"]))
        widths = list(map(int, env.get(f"{prefix}_SLOTS", env["BENCH_SLOTS"]).split()))
        runtimes = env.get(f"{prefix}_RUNTIMES", env["BENCH_RUNTIMES"]).split()
        if (not 1 <= samples <= 9999 or not widths or any(w < 1 or w > len(affinity) for w in widths)
                or not runtimes or any(runtime not in LANGUAGES for runtime in runtimes)
                or len(set(widths)) != len(widths) or len(set(runtimes)) != len(runtimes)):
            raise ValueError(f"invalid samples, CPU budgets, or runtimes for {name}")
        specs[name] = {"widths": widths, "runtimes": runtimes, "samples": samples}

    args.output.mkdir(parents=True, exist_ok=True)
    now = datetime.now(timezone.utc)
    out = Path(tempfile.mkdtemp(prefix=now.strftime("%Y%m%dT%H%M%SZ-"), dir=args.output))
    metadata = {
        "version": 1, "created_utc": now.strftime("%Y-%m-%d %H:%M:%S UTC"),
        "revision": git("rev-parse", "--short", "HEAD"),
        "dirty_worktree": bool(git("status", "--porcelain")), "config": args.config,
        "target": args.target, "lua_samples": args.samples,
        "lua_cpu": affinity[0], "lua_work_divisor": args.lua_work_divisor,
        "artifact_sha256": {path.name: digest(path) for path in artifacts},
        "dotnet_roll_forward": env.get("DOTNET_ROLL_FORWARD", ""),
        "demos": {},
    }
    progress(0, "Upstream Lua comparison", out)
    lua_env = dict(env, GLIBC_TUNABLES="glibc.pthread.stack_cache_size=0")
    command = [
        args.cmake, f"-Dupstream={args.upstream}", f"-Dluthr={args.lua}",
        f"-Dscript={ROOT}/tests/e2e/benchmark.lua", f"-Dmodule_dir={args.clock.parent}",
        f"-Drunner=taskset;-c;{affinity[0]}", f"-Dtarget={args.target}",
        f"-Dconfig={args.config}", f"-Dsamples={args.samples}", f"-Dwarmups={args.warmups}",
        f"-Dwork_divisor={args.lua_work_divisor}", "-Dpaired=ON", f"-Doutput_dir={out}/lua",
        "-P", str(ROOT / "tests/e2e/BenchmarkLua.cmake"),
    ]
    metadata["lua_status"] = measure(command, out / "lua.log", lua_env)
    for index, name in enumerate(DEMOS, 1):
        progress(index, name.replace("_", " ").title(), out)
        demo_dir = out / name
        status = measure(["bash", str(ROOT / f"demo/{name}/run.sh"), str(args.luthr),
                          str(args.clock), str(demo_dir)], out / f"{name}.log", env)
        source = next(iter(sorted(demo_dir.glob("20*T*Z-*"))), demo_dir)
        metadata["demos"][name] = {
            "path": str(source.relative_to(out)), "status": status, **specs[name],
        }
    manifest = out / "recording.json"
    manifest.write_text(json.dumps(metadata, indent=2) + "\n")
    return load_recording(out)
