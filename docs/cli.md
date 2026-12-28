# Command line

`luthr` and `luthrc` are command-line compatible with Lua 5.5.1's `lua` and
`luac`. Both accept source or compatible Lua 5.5.1 bytecode. The `luthr`
REPL banner and `luthr -v` report the Luthr version followed by the Lua
baseline. `luthrc -v` reports the Lua baseline.
A staged SDK includes the commands under `bin/`. The examples below assume
that directory is on `PATH`. [Build and install](building.md)

The interpreter opens the Lua standard libraries and runs the requested
chunk. `coroutine.spawn` and `coroutine.channel` are available in the
CLI and in embedded VMs that open the coroutine library.
[Embedding and execution policy](embedding-policy.md)

## Run a script

```sh
cat > greet.lua <<'LUA'
local name = arg[1] or "Lua"
print("Hello, " .. name)
LUA

luthr greet.lua Luthr
luthr -- greet.lua --literal-argument
```

In the script, `arg[0]` is the script name and `arg[1]` is the first
argument. The arguments also arrive as the main chunk's varargs. Negative
indices contain the preceding command-line arguments, including the invoked
interpreter name. Use `--` before a script name that begins with a hyphen.
An executable Lua script can select Luthr with `#!/usr/bin/env luthr`.

## Expressions, standard input, and the REPL

```sh
luthr -v
luthr -e 'print(6 * 7)'
printf '%s\n' 'print("from stdin")' | luthr -
luthr -i -e 'scale = 10'
```

At the last command's prompt, enter `scale * 2` to print `20`. With no
arguments, `luthr` starts the REPL when standard input is a terminal and reads
it as a file otherwise. `-i` enters the REPL after the options and script
run. `-W` enables Lua warnings. Linux builds look for GNU Readline and macOS
builds look for system libedit. `LUA_READLINELIB` can select another compatible
library. When the library is unavailable, the REPL uses basic line input.
Prompt and input echo behavior depend on the selected line editor.

## Modules and startup configuration

```sh
luthr -l m=math -e 'print(m.sqrt(81))'
LUA_INIT_5_5='answer = 42' luthr -e 'print(answer)'
LUA_INIT_5_5='answer = 42' luthr -E -e 'print(answer)'
```

The last command prints `nil`. `-l mod` assigns the result of `require("mod")`
to the global `mod`. If the module name contains a hyphen, the global name
ends before the first hyphen. For example, `-l sample-v2` requires
`sample-v2` and sets `sample`. Use `-l name=mod` to choose the global name
explicitly. Options `-e`, `-l`, and `-W` take effect in command-line order.

`LUA_INIT_5_5` takes precedence over `LUA_INIT`. Either can supply Lua code
or `@filename` to run a startup file. `LUA_PATH` and `LUA_CPATH` set
search templates for Lua source and native modules, with `_5_5` variants
taking precedence. For example, `LUA_PATH='./modules/?.lua;;'` searches
`./modules` first and includes the default paths at `;;`. `-E` skips the
startup file or code and uses the built-in module paths. Native modules use
the Lua 5.5 C API and must match the runtime's target and ABI.

Set the process-wide worker ceiling with `--max-threads N`,
`--max-threads=N` or `LUTHR_MAX_THREADS`. Valid values range from 2 to
`INT_MAX`. The default is 10,000 Luthr-owned workers. A command-line
value takes precedence, and `-E` skips the environment setting.

```sh
luthr --max-threads 256 app.lua
LUTHR_MAX_THREADS=64 luthr app.lua
```

The scheduler sizes its Lua slots once at startup. Automatic sizing uses
the logical CPUs available to the process, including SMT siblings.
A CPU quota can reduce that count, rounded up to a whole slot. A lower
startup worker ceiling can reduce it further to leave room for a spare.
The scheduler starts one worker per slot plus one spare and provisions
additional workers when native calls or carrier pins hold existing workers.

## Parallel sorting

```lua
local luthr = require("luthr")
local numbers = {8, 3, 5, 1}
luthr.sort(numbers)                              -- ascending
luthr.sort(numbers, function(a, b) return a > b end)

local users = {{name = "Zoe"}, {name = "Ana"}, {name = "ANA"}}
luthr.sort_by(users, function(user) return user.name:lower() end)
assert(users[1].name == "Ana" and users[2].name == "ANA")
```

Both functions reorder a dense table in place, preserve the original order of
ties and return no values. They use raw indices from 1 through `rawlen(list)`
and leave other fields alone. Lua's `table.sort` is unchanged.

- `luthr.sort(list [, less])` uses Lua's `<` by default. A comparator must
  return true when its first argument belongs before its second.
- `luthr.sort_by(list, key)` calls `key(value)` once per element on success
  and compares the first results with `<`. This avoids recomputing expensive
  keys on every comparison.

Use a consistent strict weak ordering. Callbacks and comparison metamethods
can run concurrently on different coroutines, in any order. Keep them
independent, avoid unsynchronized writes to shared state and do not yield.
Give the sort exclusive access to the list until it returns.

The implementation takes a snapshot, sorts ranges and merges them using
linear temporary space. Large lists use the VM scheduler, with at most
one worker per Lua slot, up to 32 workers. Lists below 16,384 elements,
single-slot schedulers and calls with an active policy or debug hook run
on the caller. A sort invoked through a native frame that retains a permit
also runs on the caller, so callbacks can reuse that permit. Do not rely
on any particular worker count for progress.

The caller waits for all workers. A failing worker signals the caller before
running cleanup so the caller can stop siblings that hold native permits.
Callback errors propagate before the sort writes back to the list. If a
callback closes its own sort worker, the sort stops its other workers and
raises an error before writing back to the list. Cancelling
a sort also requests a stop for its workers. During error cleanup, workers
skip sleeps and cancel channel operations that would block.

Workers inherit the caller's `os.execute` and `io.popen` policies. Stopping
a worker terminates its managed `os.execute` command. Managed pipes retain
their usual close and VM shutdown behavior. Spawned callers with
`linger = true` retain libc behavior. Other
blocking native calls may delay return until they finish. Cancellation during
final writeback can leave a partially updated list.

To compare median wall times with Lua 5.5.1, run `make build CONFIG=release`
and `python3 tools/benchmark-sort.py` from the checkout. Slot count zero in
the output identifies upstream Lua. The key workload compares cached keys
with a Lua comparator computing the same keys on each comparison.

## Secure randomness

`require("luthr")` provides access to the OS cryptographic random generator.
The module is built in and is available whenever the Lua package library is
open, including in embedded VMs.

```lua
local luthr = require("luthr")

luthr.wait_random_ready() -- optional startup check for early boot
local roll = luthr.random(1, 6)
local token = luthr.random_bytes(32)
```

| Call | Result |
| --- | --- |
| `luthr.random()` | A uniform float in `[0, 1)` |
| `luthr.random(n)`, with positive `n` | A uniform integer from `1` through `n` |
| `luthr.random(m, n)` | A uniform integer from `m` through `n`, inclusive |
| `luthr.random(0)` | An integer with every bit randomized |
| `luthr.random_bytes(n)` | A Lua string of exactly `n` raw bytes, which may contain zero bytes |
| `luthr.wait_random_ready()` | Waits for the OS generator to become ready and returns no values |

`luthr.random` accepts the same arguments as `math.random`. An empty interval is
an error. `luthr.random_bytes` requires a nonnegative integer length and returns
the empty string for zero.

Linux uses `getrandom` with `GRND_NONBLOCK`. macOS uses the kernel generator
through `getentropy`. The two generation functions raise a Lua error if the
OS cannot supply bytes immediately. Use `math.random` and `math.randomseed`
when you need reproducible sequences.

On Linux, call `luthr.wait_random_ready()` before generating keys or tokens
during early boot. It returns immediately if the generator is ready. If the
generator is still initializing, the call releases the current Lua execution
slot and holds a native worker while it waits in the kernel. When the kernel
call returns, Luthr delivers any pending task cancellation before reporting a
syscall failure. On macOS, the function reads and discards one byte with
`getentropy` in the current Lua slot. OS failures raise a Lua error.

## Spawn and channels

```lua
local output = coroutine.channel(2)

coroutine.spawn(function()
  local pipe <close> = assert(io.popen("printf 'hello from a shell child\\n'"))
  output:send(assert(pipe:read("l")))
  output:close()
end)

while true do
  local message, received = output:recv()
  if not received then break end
  print(message)
end
```

`coroutine.spawn(fn, ...)` schedules an independent call in the same VM.
Returning from a Lua call leaves its spawned work alive. Closing the VM
cancels remaining work and retires active native calls before freeing the
VM. Uncaught errors from spawned functions are reported through Lua's
warning facility. Lua's ordinary coroutine operations retain their
synchronous yield and resume semantics.

`coroutine.channel([capacity])` creates a FIFO for Lua values. Omitting
capacity or passing zero pairs sends and receives directly. A positive
capacity up to 32,766 counts queued values. `send(value)` waits for space
or a receiver. `recv()` returns the
value and `true`, or `nil, false` after `close()` and drain. A table received
through a channel is shared by reference. Ctrl-C interrupts a channel wait
on the interpreter's main thread. A channel operation that would wait during
VM destruction raises a Lua error so cleanup can continue.

By default, `os.execute` and `io.popen` inside spawned work use runtime-owned
POSIX process groups. Luthr stops remaining processes in the group at command
completion or pipe close and during VM shutdown. Luthr reaps the shell and
preserves its exit status. Managed commands require waitable children.
Embedders must leave these children for Luthr to reap and must keep
`SIGCHLD` out of auto-reap mode for their lifetime. New managed commands
fail to start when `SIGCHLD` is set to `SIG_IGN` or `SA_NOCLDWAIT`.
Immediate `os.exit()` stops the VM's managed commands before exiting.
For managed commands, a stop from terminal input or output ends the command
with an I/O error. Feed input through a pipe or select `linger = true` for
ordinary terminal behavior.
Managed pipes expose a buffered C stream whose underlying
descriptor is private. Use stream operations from C bindings.
On Darwin, Luthr opens managed FIFO endpoints in `TMPDIR` or `/tmp` and
unlinks the FIFO before starting the shell. Use a directory owned by the
effective user or root. A group- or world-writable directory needs the sticky
bit, and a directory with extended ACL grants is rejected.
Before starting a managed command that reads buffered output, call
`file:flush()` or close the stream that produced it. Managed `io.popen` leaves
other tasks' buffered streams alone.

`coroutine.spawn({linger = true}, fn, ...)` uses the ordinary Lua libc
paths for `os.execute` and `io.popen` in that task. The option defaults to
false and accepts the integers `0` and `1` as aliases. Luthr leaves those
subprocesses to libc, so they can outlive the VM. Active calls and pipe
closes still follow libc's blocking behavior.

`os.sleep(ms)` accepts an integer from zero through `INT_MAX`
milliseconds. It wakes on task cancellation, VM shutdown, or Ctrl-C on
the interpreter's main thread.

## Explicit task groups

Opening the coroutine and package libraries gives embedded Lua access
to `require("luthr.tasks")` for `snapshot`, `current` and `thread_limit`.
The standalone interpreter adds `run`, `pipe`, `sleep` and `workers`.
An embedding host can submit [SDK tasks](embedding-policy.md) or use
`coroutine.spawn` and `coroutine.channel` directly.

```lua
local tasks = require("luthr.tasks")
local messages = tasks.pipe(2)

tasks.run({
  function()
    messages:send("hello from a Luthr worker")
    messages:close()
  end,
  function()
    while true do
      local message = messages:recv()
      if message == nil then break end
      print(message)
    end
  end,
})
```

`tasks.run(functions[, workers])` starts a group of zero-argument functions
in separate coroutines in the same VM. Call it from the CLI's main Lua
thread. Omit `workers` or pass `0` to reuse an existing VM scheduler or
size a new one automatically. An explicit width must match the current
slot count while spawned work is still active. Otherwise the group cannot
replace the scheduler and reports `resources still active`.

The call returns after every submitted function exits and discards its
return values. Work started by `coroutine.spawn` belongs to the VM and
can outlive the group. The first task failure closes group admission and starts peer
cancellation before its cleanup finishes. The caller receives the error
after cleanup. If the runner cancels a wait in that cleanup, it preserves the
original error. Ctrl-C requests cancellation at runtime boundaries.
Cancellation wakes sleeps and channel waits during cleanup and terminates shell
commands currently running through a group task's `os.execute`. Managed shell
commands requested during failed cleanup return a cancellation error. A protected
call can catch the interrupt and start another group.
When a group task or a coroutine it spawned calls `os.exit(status, true)`,
the interpreter retires the group, closes the VM on the main thread, and exits
with that status. A spawned coroutine outside an active CLI group uses
immediate process exit. For finalizer execution in that case, call
`os.exit(status, true)` on the main thread.

`tasks.pipe([capacity])` creates a bounded FIFO with 1 to 64 chunk slots
and defaults to one. Each chunk is a string of up to 1024 bytes. `send`
waits for room, `recv` waits for data, and `close` lets readers drain the
pipe before `recv` returns `nil`. `stats` reports buffer and waiter counts.

`tasks.sleep(ms)` suspends the calling task in a native call for an integer
duration from 0 to 1000 milliseconds. `tasks.workers()` returns the group's
configured worker slots and currently occupied slots, or two zeros outside
a group.

`tasks.snapshot()` samples the current VM's scheduler and returns `nil`
until the scheduler is ready. Taking a snapshot does not start a scheduler.
The fields are sampled separately and can change during collection.
In particular, a worker in a blocking native call can still count toward
`workers` after giving up its Lua slot. See [on-demand native workers](native-worker-expansion.md).

| Field | Meaning |
| --- | --- |
| `tasks` | Task records held by the scheduler or host |
| `runnable` | Tasks queued for dispatch |
| `running`, `slots` | Occupied Lua slots and the startup slot count |
| `workers`, `worker_limit` | Started workers and the current worker ceiling |
| `native_active`, `native_limit` | Outstanding native permits, including cached grants, and the current permit ceiling |
| `cpu_capacity_milli` | Effective startup CPU capacity in thousandths of a CPU. Zero means unknown. |
| `affinity_cpus`, `online_cpus` | Startup affinity count on Linux or online logical CPUs on macOS |

`tasks.current()` returns a table. Its `cpu` field is present when the
runtime can sample the calling thread's logical CPU. Its one-based
`worker` field is present on a scheduler worker. The next sample can
report a different worker or CPU.

`tasks.thread_limit()` reports the VM worker limit. Pass a number to change it
within the configured ceiling. Before the scheduler starts, a low limit also
constrains automatic slot sizing. After startup, the limit must leave one
worker beyond the selected Lua slots. A Lua setting survives the end of a
task group. Lowering it lets active native calls
and affinity pins finish before the excess workers retire.

## Compile and inspect bytecode

```sh
luthrc -p greet.lua
luthrc -l -l -p greet.lua
luthrc -s -o greet.luac greet.lua
luthr greet.luac Luthr
luthrc -o - greet.lua | luthr - Luthr
```

`-p` checks that the input loads. `-l` lists bytecode and a second `-l`
requests the full listing. Some [listing comments](review-exceptions.md#compiler-listing-annotations)
differ from those printed by Lua 5.5.1's `luac`.

`-s` strips debug information from the output.
The default filename is `luac.out`. Use `-o -` to write the compiled chunk
to standard output. Either interpreter can run chunks compiled by the other
compiler when the Lua bytecode format, byte order, and numeric representation
match.

The [Lua standalone reference](lua/manual.html#7) and the bundled [Lua
compiler manual](lua/luac.1) cover the complete command-line interface.
