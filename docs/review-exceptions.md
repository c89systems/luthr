# Review exceptions

## Pre-launch flushing in managed `io.popen`

Ordinary `io.popen` flushes process-wide stdio before spawning as upstream Lua
does, including when a spawned coroutine sets `linger = true`. The managed
`io.popen` path skips the global flush. An unrelated blocking stream could delay
the launch of an independent command. Flush or close each input stream the
command depends on before calling managed `io.popen`. Revisit this if Luthr
gains a way to identify the buffered stream dependencies of a command.
