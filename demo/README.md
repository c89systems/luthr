# Stack Six

Six computer players run falling-block games in a 3×2 grid. Each player
scores legal placements based on line clears, holes, and the shape of the
stack, then samples from its strongest moves. The boards start with
independent shuffled piece sequences and restart on top-out.

Build Luthr and run from the checkout in a UTF-8 terminal with ANSI color
and at least 100 columns by 50 rows.

```sh
make build CONFIG=release
build/release/luthr demo/stack_six.lua
```

Ctrl-C restores the terminal. `--seed 42` repeats the moves and `--pieces 40`
prints the scores after a finite session. Use `--block-board 1` to hold
board 1 in a three-second shell read after its twelfth drop. Watch the other
boards continue during `WAITING FOR I/O`. `--tick-ms` sets animation speed.

Each board has a player and renderer started with `coroutine.spawn`. Buffered
channels carry board snapshots as Lua tables. The main script composites
the latest frames and writes them to the terminal. Luthr schedules the
players and renderers across OS threads in a single VM. [Spawn and channels](../docs/cli.md#spawn-and-channels)
