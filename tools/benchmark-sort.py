"""Measure wall time inside warm interpreters, excluding input generation."""

import argparse
from pathlib import Path
from statistics import median
import subprocess
import time

PROGRAM = r"""
local kind, size, slots, rounds = ...
local n, workers = tonumber(size), tonumber(slots)
local l = workers > 0 and require("luthr")
local function key(x) return (x ~ (x >> 7)) & 65535 end
local function compare(a, b) return key(a) < key(b) end
local function measure()
    for round = 1, tonumber(rounds) do
        math.randomseed(42, round)
        local t = {}
        for i = 1, n do
            local x = math.random(0, 0x7fffffff)
            t[i] = kind == "string" and tostring(x) or x
        end
        collectgarbage()
        io.write("ready\n"); io.flush()
        assert(io.read())
        if kind == "key" then
            if l then l.sort_by(t, key) else table.sort(t, compare) end
        elseif l then l.sort(t)
        else table.sort(t) end
        io.write("done\n"); io.flush()
        for i = 2, n do
            if kind == "key" then assert(not compare(t[i], t[i-1]))
            else assert(t[i-1] <= t[i]) end
        end
    end
end
if l then require("luthr.tasks").run({measure}, workers) else measure() end
"""


def measure(executable, kind, size, slots, samples):
    args = [kind, str(size), str(slots), str(samples + 1)]
    command = [executable, "-e", "local run = function(...)\n" + PROGRAM +
               "\nend; run(" + ",".join(map(repr, args)) + ")"]
    elapsed = []
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as proc:
        for _ in range(samples + 1):
            if proc.stdout.readline() != "ready\n":
                raise RuntimeError("benchmark setup failed")
            start = time.perf_counter()
            proc.stdin.write("go\n")
            proc.stdin.flush()
            if proc.stdout.readline() != "done\n":
                raise RuntimeError("benchmark sort failed")
            elapsed.append((time.perf_counter() - start) * 1000)
        if proc.wait():
            raise RuntimeError("benchmark validation failed")
    return median(elapsed[1:])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path("build/release"))
    parser.add_argument("--sizes", type=int, nargs="+", default=[10000, 100000, 1000000])
    parser.add_argument("--slots", type=int, nargs="+", default=[1, 2, 4, 8])
    parser.add_argument("--samples", type=int, default=5)
    options = parser.parse_args()
    print("kind,size,slots,median_ms,speedup_vs_upstream")
    for kind in ("integer", "string", "key"):
        for size in options.sizes:
            for slots in [0] + options.slots:
                exe = options.build / ("luthr" if slots else "tests/e2e/upstream_lua")
                ms = measure(exe, kind, size, slots, options.samples)
                if not slots:
                    baseline = ms
                print(f"{kind},{size},{slots},{ms:.3f},{baseline/ms:.2f}", flush=True)


if __name__ == "__main__":
    main()
