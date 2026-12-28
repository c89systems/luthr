# Compatibility exceptions

## Empty search strings in the C auxiliary library

With an empty search string, Lua 5.5.1's `luaL_addgsub` and `luaL_gsub`
can repeat the same match without advancing. Luthr matches once at each
byte boundary, as Lua's `string.gsub` does. For example,
`luaL_gsub(L, "ab", "", "-")` pushes `"-a-b-"`. Empty input has one
boundary. The replacement is always literal.

## Compiler listing annotations

The comments in `luthrc -l` can differ from Lua 5.5.1's `luac -l` output.
`NEWTABLE` shows the full array size and extended `SETLIST` shows the
number of elements already stored. `SELF` names the method and `TAILCALL`
shows `all in` for a variable number of arguments. These annotations appear
only in the listing. The binary chunk format is unchanged.

## Pre-launch flushing in managed `io.popen`

Ordinary `io.popen` flushes process-wide stdio before spawning as upstream Lua
does, including when a spawned coroutine sets `linger = true`. The managed
`io.popen` path skips the global flush. An unrelated blocking stream could delay
the launch of an independent command. Flush or close any buffered output
stream that supplies input to the command before calling managed `io.popen`.

## VM close from a spawned coroutine

The CLI task-group owner handles `os.exit(status, true)` during a group.
Outside an active CLI task group, the spawned task uses immediate process
exit, preserving its requested exit status. The `process_exit` regression
covers this contract. Running VM finalizers in that case requires a request
from the VM owner.
