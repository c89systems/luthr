# Command line

`luthr` and `luthrc` are command-line compatible with Lua 5.5.1's `lua` and
`luac`. Both accept source or compatible Lua 5.5.1 bytecode. `-v` reports the
Lua baseline. Use the SDK package metadata for the Luthr release version.
A staged SDK includes the commands under `bin/`. The examples below assume
that directory is on `PATH`. [Build and install](building.md)

The interpreter opens the Lua standard libraries and runs the requested
chunk. Scripts can load `luthr.tasks` to run Lua functions on Luthr workers.
Embedding hosts can submit coroutines through the C SDK.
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
to the global `mod`. Use `-l name=mod` for a different global name. Options
`-e`, `-l`, and `-W` take effect in command-line order.

`LUA_INIT_5_5` takes precedence over `LUA_INIT`. Either can supply Lua code
or `@filename` to run a startup file. `LUA_PATH` and `LUA_CPATH` set
search templates for Lua source and native modules, with `_5_5` variants
taking precedence. For example, `LUA_PATH='./modules/?.lua;;'` searches
`./modules` first and includes the default paths at `;;`. `-E` skips the
startup file or code and uses the built-in module paths. Native modules use
the Lua 5.5 C API and must match the runtime's target and ABI.

## Parallel tasks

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
}, 2)
```

`tasks.run(functions[, workers])` starts a group of zero-argument functions
in separate coroutines in the same VM. Call it from the CLI's main Lua
thread. Omit `workers` or pass `0` to use the detected CPU capacity. The
call returns after every task exits and discards task return values. An
error cancels the group and is raised on the caller after cleanup. Ctrl-C
requests cancellation at runtime boundaries.

`tasks.pipe([capacity])` creates a bounded FIFO with 1 to 64 chunk slots
and defaults to one. Each chunk is a string of up to 1024 bytes. `send`
waits for room, `recv` waits for data, and `close` lets readers drain the
pipe before `recv` returns `nil`. `stats` reports buffer and waiter counts.

`tasks.sleep(ms)` suspends the calling task in a native call for an integer
duration from 0 to 1000 milliseconds. `tasks.workers()` returns the group's
configured worker slots and currently occupied slots, or two zeros outside
a group.

## Compile and inspect bytecode

```sh
luthrc -p greet.lua
luthrc -l -l -p greet.lua
luthrc -s -o greet.luac greet.lua
luthr greet.luac Luthr
luthrc -o - greet.lua | luthr - Luthr
```

`-p` checks that the input loads. `-l` lists bytecode and a second `-l`
requests the full listing. `-s` strips debug information from the output.
The default filename is `luac.out`. Use `-o -` to write the compiled chunk
to standard output. Either interpreter can run chunks compiled by the other
compiler when the Lua bytecode format, byte order, and numeric representation
match.

The [Lua standalone reference](lua/manual.html#7) and the bundled [Lua
compiler manual](lua/luac.1) cover the complete command-line interface.
