# Why the single-reader host is still slower

The two largest gaps have different causes. For a lookup, much of
Luthr's extra work surrounds the Lua function. For an eager transaction,
even on a reused coroutine, Luthr pays more to build the argument and
run the handler that calls back into C. Incremental collection adds a
third cost on the large live heap.

All comparisons here use the [standalone C host](../../../../tests/e2e/embed.c)
and [policy](../../../../tests/e2e/embed.lua), Lua 5.5.1 and ab4903c,
CPU 0, one reader, 16,384 routes, fixed path, seed 0, no writer, no
scheduler and the same count hook. The matched [release series](../README.md)
remains the scorecard. These follow-ups isolate causes. No HTTP work
or integration code is involved.

## Remove the fresh lifecycle in both runtimes

The [control](control.tsv) ran 30,000 checked operations per process on
the original release binaries. Each group of four processes covered
both runtimes and both modes. Eight groups rotated the launch order
through all four positions in each direction. The table gives median
service ns per call. Each gap is the median of the eight within-group
differences, so it can differ from subtracting the displayed medians.

| GC | Work | Lua fresh | Luthr fresh | Fresh gap | Lua reuse | Luthr reuse | Reuse gap |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Generational | Constant | 414 | 829 | 421 | 142 | 188 | 46 |
| Generational | Lookup | 505 | 947 | 441 | 197 | 268 | 74 |
| Generational | Eager | 2,937 | 4,809 | 1,821 | 2,496 | 4,055 | 1,580 |
| Generational | Lazy | 1,346 | 3,089 | 1,737 | 1,077 | 1,901 | 821 |
| Incremental | Constant | 681 | 2,135 | 1,423 | 146 | 193 | 48 |
| Incremental | Lookup | 746 | 2,311 | 1,543 | 191 | 268 | 76 |
| Incremental | Eager | 3,753 | 7,766 | 3,998 | 3,226 | 5,206 | 2,019 |
| Incremental | Lazy | 1,859 | 5,320 | 3,298 | 1,259 | 2,303 | 1,031 |

Reuse keeps the thread on the parent stack and uses a protected call.
It removes thread creation, registry ref/unref and their allocation
pressure, and changes resume to pcall. Each request still gets a hook,
registry lookup, arguments, execution and result consumption. The
difference therefore measures a bundle of costs. A yielding handler or
one that exposes coroutine identity cannot in general make this switch.

## Follow collection across API calls

In 12,000 fresh generational lookups, Lua made **41** calls to
`luaC_step`, all from `lua_pushstring`. Luthr entered **85** steps and
**85** sweep assists from `preparethread` under `lua_newthread`. Lua
charged the same number of steps to thread creation in the constant
case. Comparing only the two `lua_newthread` durations overstates
the creation gap for lookup.

The [timer probe](debt.tsv) relinked the release object files with GNU
ld `--wrap` on `luaC_step` and, in Luthr, `luaC_assistsweep`,
`luaC_assisttrace` and `luaC_assistreclaim`. The same host object timed
each outermost entry with CLOCK_MONOTONIC while executing the measured
loop. It also counted the complete service duration of calls that
entered a wrapper. No timer ran inside a nested entry. A 12,000-call
check reproduced the entry counts in the instruction profiles.
Ten pairs of 30,000 calls alternated runtime order with GC enabled.

The columns give median **paired Luthr minus Lua ns per call** over
all requests. The last column subtracts the wrapped intervals in each
process before pairing. These three medians need not add exactly.

| GC | Work | Total | Inside steps and assists | Outside those intervals |
| --- | --- | ---: | ---: | ---: |
| Generational | Constant | 433 | 152 | 276 |
| Generational | Lookup | 509 | 163 | 346 |
| Generational | Eager | 1,714 | −123 | 1,834 |
| Generational | Lazy | 1,639 | 130 | 1,501 |
| Generational | Reused lookup | 85 | 0 | 85 |
| Incremental | Constant | 1,530 | 991 | 541 |
| Incremental | Lookup | 1,569 | 951 | 602 |
| Incremental | Eager | 4,708 | 1,538 | 3,104 |
| Incremental | Lazy | 2,990 | 1,017 | 1,972 |
| Incremental | Reused lookup | 60 | 0 | 60 |

Generational eager spent less time inside the wrapped entries in
**all ten** Luthr runs. It lost outside them in all ten. Incremental
lookup spent more time both inside and outside them in all ten.
The charged fraction of incremental lookups was 1.30% in Luthr and
1.02% in Lua. Mean service on those requests was about 105 versus
34 µs. On requests without a wrapped entry it was 1,047 versus 457 ns.

Wrapping covers calls across object files. Costs such as inline
barriers, allocation, debt checks and delayed reclamation can remain
outside. Timers add overhead. The final forced GC is separate and its
CPU time is retained in each row. Stopping GC would change eligibility
for fast allocation paths, so it cannot isolate collector time here.

## What executes on one CPU

[Callgrind counts](work.tsv) are per-process sums. The table divides
the inclusive host-call edge by 12,000. Ir counts guest instructions.
Ge counts global bus events in the x86-64 simulation, including locked
read-modify-write instructions. Ge gives neither blocked time nor the
number of contended locks. All upstream Ge counts in the table are zero.

| Work | GC | Lua Ir | Luthr Ir | Luthr Ge |
| --- | --- | ---: | ---: | ---: |
| Constant | Generational | 2,841 | 4,046 | 23.19 |
| Lookup | Generational | 3,203 | 4,566 | 24.22 |
| Reused lookup | Generational | 1,261 | 1,666 | 10.04 |
| Eager | Generational | 21,680 | 25,242 | 107.09 |
| Lazy | Generational | 9,251 | 13,197 | 66.62 |
| Lookup | Incremental | 4,276 | 8,818 | 69.98 |
| Eager | Incremental | 23,943 | 35,097 | 201.02 |

* **Creation and retirement.** In Lua 5.5.1, the default `lua_lock`
  and `lua_unlock` in `lapi.h` are empty. In `lstate.c`, creation
  anchors a new object on the parent, initializes its stack and copies
  hooks and extra space. The allocator in `lgc.c` links it directly to
  `allgc`. Freeing can close upvalues and return the storage directly.
  Luthr already combines the initial stack and thread. Even the short
  [host path](../../../../src/runtime/lstate.c#L789) claims the parent,
  tries the world mutex for [participant enrollment](../../../../src/runtime/lworld.c#L188)
  and publishes the child to the collector. Retirement must respect
  outstanding readers. This is bookkeeping paid without contention.
  The mutex is released before running Lua.
* **Reading and returning values.** Luthr's [stack claims](../../../../src/runtime/lstackapi.h#L248)
  and [registry access](../../../../src/runtime/lapi.c#L1383) coordinate
  with other stack users, table updates and storage reclamation.
  On protected lookup the registry read took 227 versus 32 instructions,
  and result consumption 422 versus 169. Together the extra 448 exceeds
  the net 405. The protected call itself took 780 versus 840. On fresh
  lookup, resume took 769 versus 1,049. The guarded [read path](../../../../src/runtime/ldo.c#L2225)
  handles these small functions and can charge count-hook ticks together.
* **Calling C from Lua.** Eager builds eight table/userdata pairs.
  Argument setup alone accounted for 60.90 Ge per call. Creating a
  table or userdata, installing a named metatable and setting each field
  all leave separate events. The C method forces ordinary dispatch.
  Resume took 4,037 versus 2,258 instructions and 20.56 Ge, including
  ten in [count-hook accounting](../../../../src/runtime/ldebug.c#L983).
  Lazy shifts object construction into the C metamethod. Its resume
  took 6,871 versus 4,089 instructions.
* **Incremental scanning.** On lookup, 41.16 of 69.98 Ge are in
  [edge tracing](../../../../src/runtime/lgc.c#L1057). Luthr checks
  the object tag and uses atomic mark updates on interned strings.
  Sweep [claims batches and publishes retirement](../../../../src/runtime/lsweep.c#L316).
  Even the constant handler retains the publication closure and routes.
  Collection can revisit them without a single request changing a route.

## Native CPU evidence

Linux perf 7.0.14 collected 65,989 user task-clock samples across
[14 processes](record.tsv) and 38.8 million checked calls. All reports
showed zero lost samples. [51,418 samples](perf.tsv) had the complete
host sequence `execute → lookup → call`. The table counts those
stacks with the indicated frame, at equal call counts **within a row**.
Exclude setup, warmup, formatting, independent validation, sorting and
final GC by requiring this sequence. Incomplete unwinds can also be
excluded by this filter. Sampling percentages have uncertainty and a
single recording per cell cannot establish a speedup.

| Work | GC | Calls per runtime | Frame | Lua | Luthr |
| --- | --- | ---: | --- | ---: | ---: |
| Lookup | Gen | 4,000,000 | All in call | 1,855 | 3,742 |
| Lookup | Gen | 4,000,000 | lua_resume | 600 | 460 |
| Lookup | Gen | 4,000,000 | lua_newthread including assists | 294 | 1,880 |
| Reused lookup | Gen | 8,000,000 | lua_pcallk | 875 | 802 |
| Reused lookup | Gen | 8,000,000 | lua_rawgeti from host | 23 | 227 |
| Eager | Gen | 1,100,000 | lua_resume | 421 | 1,040 |
| Reused eager | Gen | 1,200,000 | lua_pcallk | 322 | 1,037 |
| Lazy | Gen | 1,800,000 | lua_resume | 1,204 | 2,694 |
| Lookup | Inc | 2,500,000 | All in call | 1,887 | 6,197 |

In generational lookup, 409 samples landed in `hostthread`, including
237 on four repeated stores in [preinit_thread](../../../../src/runtime/lstate.c#L397).
The [sampled offsets](sites.tsv) map to clearing task allocation pages
(57), the inline root index (51), allocation state (86) and package
registry (43). Together that is 6.3% of in-call samples. Even a free
initialization of these four fields would leave most of the gap.

Incremental lookup put 1,160 samples in `luaC_traceedges` and 1,141 in
`sweepbatch`. Of the former, 480 landed at the string tag branch and
527 immediately after the [atomic mark](../../../../src/runtime/lgc.c#L838).
Timer interrupts can land after costly instructions. These sites locate
the loop and do not establish cycles lost to any single instruction.
The system accepted software task-clock events. Hardware cycles,
instructions, branches and branch misses were unsupported.

An independent [gperftools recording](stacks.tsv) found 59,638 samples
at a requested 990 Hz. On protected lookup it found 892 versus 872
samples in pcall and 264 versus 842 under the host's registry read
and result consumption combined (Lua then Luthr). That grouping uses
a host with inlining disabled at the measurement boundaries. It omits
a tail call to `lua_settop` when the caller frame is absent. In the
release hosts GCC inlined different helpers, so comparing the top
frame named `consume` across release binaries would mislead.

## Smaller layout trials

Two unmerged release builds of ab4903c tested how much storage
alone could buy. [Roots](roots.tsv) reduced `LUA_TASK_INLINE_ROOTS`
from 32 to 4. [Compact](compact.tsv) also changed the initial inline
host stack and its storage from 40 to 28 slots plus extra space.
Each ran alongside Lua and ab4903c, 30,000 checked operations per
process, each launch permutation twice for timings and three rotating
orders for allocation counts. Ratios are median paired experiment
time divided by ab4903c time. Smaller is better.

| Build | Lookup bytes requested | Incremental lookup | Gen lookup | Gen eager | Gen lazy |
| --- | ---: | ---: | ---: | ---: | ---: |
| ab4903c | 2,790 | 1 | 1 | 1 | 1 |
| Roots | 2,430 | 0.928 | 0.967 | 1.030 | 0.981 |
| Compact | 2,235 | 0.865 | 0.986 | 1.020 | 1.100 |

The smaller stack increased lazy allocation traffic from 2,704 to
3,065 bytes per request. Neither layout earned a runtime change.

## Design implications

A viable redesign needs a cheaper way to establish **who may touch a
stack and its objects**. The first test should be whether execution
with a single owner can amortize repeated stack claims, keep new
objects private through construction, and collect them locally when
their lifetime really ends. A registry reference, publication through
a shared table, a retained coroutine or a callback can make them
observable. Unref alone proves none of them dead.

The design must support a second host thread arriving between API
calls, reentry from C, scheduler startup inside Lua and collection
while upgrading to shared access. The transition must publish every
live root before another participant can scan it, preserve identity,
honor hooks and unwind on error. No caller declaration, persistent
lock across C calls or assumption that a sleeping owner will reenter
is acceptable. Test the transition independently before putting it
on the production path. Check fresh and reused transactions separately,
plus total CPU through final GC and progress under concurrent readers.
The measurements establish where work occurs. They do not prove the
proposed design will beat Lua.

## Reproduction details

Check the [binary hashes](../verified/embed/metadata.json)
or rebuild ab4903c as in the [guide](../../../../docs/embedding-benchmark.md).
This example records one of the generational lookups. Substitute the
runtime, operation, mode, completed count and collector from
[record.tsv](record.tsv) for each process, using the corresponding
library. For the unprofiled control, omit perf and use 30,000 calls.

```sh
export TMPDIR="$PWD/build"
export PERF_BUILDID_DIR="$PWD/build/perf-cache"
export EMBED_LIBRARY="$PWD/build/release/libluthr.so.0"
taskset -c 0 perf record --no-buildid-cache -e task-clock:u -F 997 \
    --call-graph dwarf,8192 -o build/lookup.data -- \
    build/release/tests/e2e/embed_luthr tests/e2e/embed.lua \
    lookup fresh 1 4000000 16384 0 0 0 generational
perf report --stdio --no-children -i build/lookup.data -g none
perf script -i build/lookup.data -F period,ip,sym,dso
perf annotate --stdio -i build/lookup.data -s hostthread
```

* Both stack files list the leaf first. The perf export prefixes host
  symbols, trims at `host.call` and sums sample periods by stack.
  The gperftools export includes the entire process and labels external
  libraries by file name. It uses the same work counts as perf except
  that it omits incremental eager. Source mapping used the same compiler
  commands with `-g` added after checking byte-identical object text for
  `lstate.c` and `lgc.c`.
* For Callgrind and gperftools compile one common host object with the
  release `embed_upstream` flags. Mark `arguments`, `consume` and `call`
  with GCC `noipa` and name the last function `measured_call`. Link
  separately against each shared library. For Callgrind only, start
  instrumentation immediately after setting `run.started` and stop
  after `execute`. Use Valgrind 3.26.0 with `--tool=callgrind`,
  `--instr-atstart=no`, `--collect-bus=yes`, `--branch-sim=yes`,
  `--compress-strings=no` and `--compress-pos=no`. Use the seven
  cells above and 12,000 calls. The export keeps named host and API
  edges, collector entries and frequent self costs. Inclusive edges
  overlap their descendants. Only sum disjoint edges.
