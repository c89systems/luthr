# Luthr embedding performance handover · 2026-12-16

## Native Linux follow-up

The [native results](../demo/results/2026-12-16-native/README.md) cover
automatic sizing (`c6e8113`), coroutine storage, allocation and GC
(`72dfc89`), and channel handoff and scheduling (`d0d0d94`). All seven
demos ran unchanged from one to twelve slots. Hardware counters worked.
The new runtime improved every serial embedding median over `6077974`.
**Lua 5.5.1 still wins all 20.** Some p99s regressed.

Start further comparisons from `d0d0d94`. Keep the fresh lifecycle and
the shared-state controls separate. The [service profiles](../demo/results/2026-12-16-native/service.tsv)
point to coroutine creation, registry traffic and eager argument construction.
Revoking biased stack ownership at first foreign entry did not pay off.
With twelve readers, independent VMs reached 12.01 million lookups/s
against 3.13 million for separate registrations on a shared VM. The
[wider run](../demo/results/2026-12-16-native/wide/summary.tsv) also shows
the drop in shared throughput from one to two readers.

## Original guest handover

The following instructions record the starting point before the move.

**Paused for a move from a Proxmox guest to physical hardware.**
Continue on `feature/skynet-and-metropolis`. Steps 1 and 2 have landed.
Step 3 improved all 20 serial embedding comparisons against the starting
branch. **Upstream Lua still wins all 20.** The next job is to measure the
remaining costs on the physical machine and prove a design that removes
them without weakening concurrency or Lua compatibility.

The user transferred `stash/haproxy.md` separately to the same location.
Read it for the original v0.0.4 observations. It is intentionally ignored by
Git. The HAProxy and Barracuda efforts run separately. No integration code,
server or network workload belongs in this investigation. The evidence
below concerns standalone runtime costs only.

## Goal to resume

The old session's goal is paused at the user's request. Git carries the
work and this text. On the new machine, use the following full objective
when the user resumes work.

> On feature/skynet-and-metropolis implement and verify steps 1, 2 and 3 of the agreed roadmap. First build a standalone reproducible C embedding benchmark suite within Luthr, based only on stash/haproxy.md and the public interfaces. Do not fetch, use, or change HAProxy, its integration, or Barracuda. Reproduce the possible runtime costs rather than claiming HTTP numbers. Compare matched optimized upstream Lua 5.5.1, tagged Luthr v0.0.4, pre-work branch cfa5674 and improved Luthr with equal budgets, checked results, repeated interleaved runs, raw evidence and documented limitations. Measure constant, string lookup, eager transaction with eight table/userdata pairs and C path lookup, lazy construction, protected reuse, and separate concurrent callback/admission and refresh scenarios, varying host threads, heap and GC load as appropriate. Separate latency, throughput, CPU, allocations, retained memory, GC and contention costs with focused profiling. Second add Snapshot, Bounded Buffer and Mandelbrot headless verified comparisons to the existing five-language demo suite (Luthr, Go, Rust, C# and Python) with equal work and CPU budgets. Third use the evidence to address remaining embedding, serial and shared-state bottlenecks. Target outright wins over upstream in comparable serial embedding work, especially full lifecycle and lookup/transaction costs, preserving Lua semantics, public ABI, concurrency, error/cleanup and memory safety, fairness and progress, all existing gates and prior performance wins including both serial Skynet checks, concurrent Skynet and messaging. No benchmark-specific runtime code, workload shortcuts or host tuning. Verify comprehensively, retain timings including misses and explain any remaining gaps. Work serially per repository instructions, commit coherent changes and do not push.

The user wants an explanation of the architecture behind the gap and a
working concept before broad optimization. Use small falsifiable tests
during development. Run the full gates on credible candidates. Keep the
host work, API sequence, Lua source and CPU budget identical across
comparable implementations. Never require Lua code to opt into faster
scheduling, silently pool a still-observable coroutine, remove hooks or
substitute a protected call for the fresh lifecycle in the scorecard.

## Check the starting revision

Start from the feature branch with its Git history and the local
`stash/haproxy.md`. All benchmark sources and archived results are
committed. The physical machine starts without a `build/` directory.
Run these checks from the repository root.

```sh
git status -sb
test "$(git branch --show-current)" = feature/skynet-and-metropolis
git merge-base --is-ancestor 4b05518c20efc166c416a3cb0c1186cfbb76994e HEAD
git rev-parse 'v0.0.4^{commit}' cfa5674 ab4903c
git log --oneline cfa5674..HEAD
test -r stash/haproxy.md
```

| Reference | Meaning |
| --- | --- |
| `ae4723a` (`v0.0.4`) | Release used in the original integration report |
| `cfa5674` | Pre-embedding branch with earlier scheduler and messaging improvements |
| `e8bc91a` | C host, runner, tests and build targets |
| `b28399e` | Three new workloads across five languages |
| `eefe0bf`, `26a3cf8`, `1a475df` | Host allocation pages, bounded reads, pooled thread with inline initial stack |
| `91426bf`, `d75053b`, `080fb02` | Callback admission, metatable and registry checks, cache lifetime across admission and yield |
| `e89d358`, `ab4903c` | String marking, native reentry and shared record reads. **ab4903c is the last runtime change** |
| `8ba352f`, `4b05518` | Matched results and follow-up native profiles with rejected experiments |

There was no ownership prototype or uncommitted runtime patch at the
pause. Rebuild all binaries locally from source.

## Evidence to read first

1. [Matched comparison and raw data](../demo/results/2026-12-16-embedding/README.md)
   with [build identities](../demo/results/2026-12-16-embedding/verified/embed/metadata.json)
   and [per-process samples](../demo/results/2026-12-16-embedding/verified/embed/samples.tsv).
2. [Where time goes](../demo/results/2026-12-16-embedding/paths/README.md)
   with [perf stacks](../demo/results/2026-12-16-embedding/paths/perf.tsv),
   [collector intervals](../demo/results/2026-12-16-embedding/paths/debt.tsv)
   and [fresh versus reuse controls](../demo/results/2026-12-16-embedding/paths/control.tsv).
3. [Host methodology](embedding-benchmark.md), [ownership contract](embedding-policy.md),
   [C driver](../tests/e2e/embed.c), [Lua policy](../tests/e2e/embed.lua),
   [runner](../tests/e2e/embed.py) and [runner checks](../tests/e2e/test_embed.py).
4. [Seven-workload guide](../demo/README.md) and
   [prior messaging results](../demo/results/2026-12-16-handoffs/README.md).

The guest used native Linux x86-64 Release, GNU 15.3.0. At 16,384 routes
under generational GC the medians below are **service ns per call** over
five interleaved processes, each with 30,000 checked operations.

| Work | Lua 5.5.1 | v0.0.4 | cfa5674 | ab4903c |
| --- | ---: | ---: | ---: | ---: |
| Constant | 520 | 2,584 | 1,810 | 979 |
| Fresh lookup | 547 | 2,835 | 2,231 | 1,118 |
| Eager | 2,966 | 15,885 | 15,343 | 4,842 |
| Lazy | 1,489 | 7,653 | 7,288 | 3,074 |
| Protected lookup | 186 | 511 | 510 | 261 |

Fresh lookup p99 was 11,629 ns versus Lua's 700 ns. Incremental fresh
lookup averaged 2,320 versus 772 ns. Among three readers with independent
callback registrations on one VM, the final build won 19 of 20 steady
pairs and 18 of 20 refresh pairs against cfa5674. One registration
serializes outer calls. Shared-host mutex waits, separate VMs and SDK
callback throughput answer different questions.

### What the last profiles established

* **Lookup** enters a guarded read path. Its resume used fewer Callgrind
  guest instructions and drew fewer native CPU samples than upstream.
  This says nothing general about interpreter speed. Even protected
  reuse pays extra to read the registry and consume results. Upstream
  has empty default API locks and directly links allocations into its GC
  list. Luthr accounts for stack borrowers, shared storage, participant
  enrollment and safe reclamation even in a one-reader VM.
* **Collector timing moves between API calls.** In 12,000 generational
  lookups Lua charged all 41 steps to pushing the string. Luthr charged
  85 steps and 85 sweep assists to preparing the thread. A separate
  native probe found 951 ns of a 1,569 ns paired incremental lookup gap
  inside steps and assists. Trace and sweep both deserve investigation.
  Turning GC off changes fast-path eligibility. Include final GC CPU.
* **Eager** still had a 1,580 ns paired gap with coroutine reuse. In
  the separate generational timer probe, Luthr spent 123 ns less inside
  the wrapped collector calls and lost 1,834 ns outside them. Inspect
  eight table/userdata pairs, named metatables, field stores, normal
  count-hook dispatch and the Lua-to-C path call.
* **Rejected experiments** reduced inline roots and initial stack space.
  They saved backing bytes but failed to consistently improve transactions.
  Four clears in thread initialization accounted for 6.3% of in-call
  generational lookup samples. Optimizing those alone cannot explain
  the gap. All results, including misses, remain in the profile report.

## First session on physical Linux

Follow the user's operating instructions. Run operational commands
serially with one build job. Keep writes inside this checkout. Use
[building.md](building.md) for the pinned toolchain and Lua reference
prerequisites. The old machine's external caches do not travel with Git.
If inputs are missing, respect the workspace boundary when preparing them.
Record CPU model, topology, allowed CPUs, quota, kernel, compiler, versions,
hashes and git status. Select equal CPU masks including comparable cores
on hybrid machines. Avoid tuning governor, kernel settings or the host.

On a prepared native x86-64 GNU Linux machine, run from the project root.
The commands create the build directories and generate fresh binaries
for the physical host.

```sh
set -e
mkdir -p build/handoff
export TMPDIR="$PWD/build"
export PERF_BUILDID_DIR="$PWD/build/handoff/perf-cache"
make configure CONFIG=release BUILD_TESTING=ON
cmake --build build/release --target embed_upstream embed_luthr embed_sweep --parallel 1
ctest --test-dir build/release -R '^embed_' --parallel 1 --output-on-failure --no-tests=error
```

Build both historic shared libraries with the same toolchain. The
version files below are solely for the extracted archives. Untagged
cfa5674 resolves to 0.0.0 in a Git checkout. Preserve the starting
ab4903c library before editing so it can also serve as `EMBED_BASELINE`
for a separate candidate comparison.

```sh
set -e
for ref in v0.0.4 cfa5674; do
    dest="$PWD/build/handoff/$ref"
    mkdir "$dest"
    git archive "$ref" -o "$dest.tar"
    tar -xf "$dest.tar" -C "$dest"
    (
        cd "$dest"
        version=0.0.0
        if test "$ref" = v0.0.4; then version=0.0.4; fi
        printf '%s\n' "$version" > VERSION
        sha256sum VERSION > RELEASE_MANIFEST
        make configure CONFIG=release BUILD_TESTING=OFF
        cmake --build build/release --target luthr_shared --parallel 1
    )
done
cp -L build/release/libluthr.so.0 build/handoff/ab4903c.so
export EMBED_RELEASE="$PWD/build/handoff/v0.0.4/build/release/libluthr.so.0"
export EMBED_BASELINE="$PWD/build/handoff/cfa5674/build/release/libluthr.so.0"
EMBED_SUITE=all EMBED_CALLS=30000 EMBED_SAMPLES=5 make benchmark-embed JOBS=1
```

Save the output under `build/release/benchmarks/embed/` with the machine
details. Rerun after changes. Use `EMBED_SUITE=serial` for focused checks.
The runner selects the first allowed CPU for serial and up to three
allowed CPUs for concurrent work. Check its recorded affinity. Keep all
raw samples and failures separate from the archived guest evidence.

### Verify the PMU before interpreting counters

The guest accepted `task-clock:u` after the user installed perf and set
`perf_event_paranoid=2`. Hardware cycles, instructions, branches and
branch misses still returned unsupported. We captured 65,989 software
samples with zero losses. Callgrind Ge counts are simulated bus events.
Neither source measures hardware stall cycles or proves lock contention.

Try the following against the two unmodified Release hosts on the same
allowed CPU. Check event support, counts and time enabled versus time
running. Split event groups if multiplexing is significant. Keep
instrumented runs separate from speed comparisons.

```sh
set -e
cpu=$(python3 -c 'import os; print(min(os.sched_getaffinity(0)))')
for rt in upstream luthr; do
    lib="$PWD/build/release/libluthr.so.0"
    if test "$rt" = upstream; then
        lib="$PWD/build/release/tests/e2e/libupstream_lua_reference.so"
    fi
    EMBED_LIBRARY="$lib" taskset -c "$cpu" perf stat \
        -e task-clock:u,cycles:u,instructions:u,branches:u,branch-misses:u \
        -o "build/handoff/$rt-lookup.stat" -- \
        "build/release/tests/e2e/embed_$rt" tests/e2e/embed.lua \
        lookup fresh 1 4000000 16384 0 0 0 generational
done
```

If cycles are supported, adapt the [profile commands](../demo/results/2026-12-16-embedding/paths/README.md#reproduction-details)
to `-e cycles:u` and use distinct output paths per cell. Retain the
task-clock control. Repeat lookup and eager with both collectors, lazy
and protected reuse. Use equal call counts per pair. Collect supported
cache and memory events separately. Whole-process counts include setup,
formatting, validation, sorting and final GC. Filter stacks through the
host's `execute → lookup → call` frames when attributing costs to service.
Reestablish the local baseline before interpreting differences from the
guest. Do not compare absolute timings across machines as a speedup.

## Design question to test next

Can Luthr amortize stack ownership and object publication when only one
mutator has used a VM, yet admit another host thread transparently?
This is a hypothesis. No implementation was selected. Start with a
bounded proof of concept and quantify how much of the gap it can remove
across the whole lifecycle and eager construction. Measure incremental
trace and sweep separately. Preserve the normal concurrent path and
avoid a VM-wide execution lock.

* Inspect [bounded API claims](../src/runtime/lstackapi.h),
  [native carrier and gate joins](../src/runtime/lgate.h),
  [gate implementation](../src/runtime/lgate.c) and
  [collector rendezvous](../src/runtime/lworld.c). Linux already uses
  expedited membarrier for certain carrier claims. Its scope and fallback
  matter. A thread ID check alone gives no exclusion or lifetime guarantee.
* Trace [creation and retirement](../src/runtime/lstate.c),
  [registry and result access](../src/runtime/lapi.c),
  [guarded reads and normal dispatch](../src/runtime/ldo.c),
  [marking](../src/runtime/lgc.c) and [sweep](../src/runtime/lsweep.c).
  A registry reference, publication into a table or a callback can expose
  the coroutine. Unref cannot prove it is dead.
* Test a foreign caller arriving between API calls and during a short
  claim, owner exit or blocking, scheduler startup inside Lua, task
  admission, C reentry, yielding, borrowed stacks and concurrent GC.
  Prove live roots are visible before scanning and that a waiting entrant
  never depends on the old owner reentering. Cover hook counts, policy,
  cancellation, errors, close handlers, finalizers, OOM, weak references,
  storage retirement and stable identity. Keep public ABI and portability.

## Regression and completion checks

Previous runs passed format checking, 2,775 debug tests, 2,772 release
tests plus both unchanged gates, 2,097 ThreadSanitizer tests and the
Helgrind fallback. A targeted 15-test Valgrind run also passed. The
previous ABI comparison matched 391 exports. Repeat verification on the
physical machine for changes. Preserve independent tests and compare
symbols to the released library. Do not relax thresholds.

```sh
make format-check
make test CONFIG=debug JOBS=1
make test CONFIG=release JOBS=1
make racecheck JOBS=1
make memcheck CONFIG=debug JOBS=1
make benchmark-suite JOBS=1 BENCH_RUNTIMES='luthr go dotnet rust python3' \
    BENCH_SLOTS='1 2 4 8' BENCH_SAMPLES=5
```

Use CPU widths available to all runtimes and report absent tools or
widths. Capture the ordinary [Lua gate](../demo/results/2026-12-16-embedding/gates/lua/summary.csv)
and [application gate](../demo/results/2026-12-16-embedding/gates/apps/summary.csv).
The old serial gate won 29/38, including Skynet at 465/443 ms against
705/570 ms for Lua. Recheck calendar, streaming, native callbacks, module
loading and allocation/GC even if the gates pass. A pinned follow-up saw
generational calendar 4% slower than cfa5674.

Eight-CPU Skynet was 410 ms against Go 573 and Rust 623. Preserve the
sub-500 ms median and clear margin over Rust, plus Big, Thread Ring
and Ping Pong gains. Bounded Buffer still slowed from 146 ms at one CPU
to 915 ms at eight. Keep regressions visible alongside wins.

Save new results separately with revisions and build hashes. Commit
verified changes using Conventional Commits on the feature branch.
Do not push. Report the worktree state, gaps and verification limits.
Passing existing gates alone does not satisfy the serial embedding goal.
