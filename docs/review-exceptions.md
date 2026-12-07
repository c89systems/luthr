# Review exceptions

## Pre-launch flushing in managed `io.popen`

Ordinary `io.popen` flushes process-wide stdio before spawning as upstream Lua
does. `io.popen` inside `coroutine.spawn` deliberately avoids that global
flush. An unrelated blocking stream could otherwise delay the launch of an
independent command. Flush or close each input stream the command depends on
before calling managed `io.popen`. Revisit this if Luthr gains a way to identify
the buffered stream dependencies of a command.
