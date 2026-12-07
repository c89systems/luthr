# Review exceptions

## Pre-launch flushing in managed `io.popen`

Ordinary `io.popen` flushes process-wide stdio before spawning as upstream Lua
does, including when a spawned coroutine sets `linger = true`. The managed
`io.popen` path skips the global flush. An unrelated blocking stream could delay
the launch of an independent command. Flush or close each input stream the
command depends on before calling managed `io.popen`. Revisit this if Luthr
gains a way to identify the buffered stream dependencies of a command.

## VM close from a spawned coroutine

The CLI task-group owner handles `os.exit(status, true)` during a group.
Outside an active CLI task group, the spawned task uses immediate process
exit, preserving its requested exit status. The `process_exit` regression
covers this contract. Running VM finalizers in that case requires a request
from the VM owner.
