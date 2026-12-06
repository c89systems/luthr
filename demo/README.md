# Stack Six

Six computer players run falling-block games in a 3×2 grid. Each piece spawns
in the center. The player searches for a reachable placement, weighing line
clears, holes, and the shape of the stack, then samples from its strongest
moves. It shifts and rotates the piece a step at a time under gravity.

Build Luthr and run from the checkout in a UTF-8 terminal with ANSI color
and at least 100 columns by 50 rows.

```sh
make build CONFIG=release
build/release/luthr demo/stack_six.lua
lua demo/stack_six.lua
```

The grid is sized at startup and anchored at the top left. Resize the terminal
before launching. Set both `COLUMNS` and `LINES` when redirecting output or
to choose a smaller viewport on a larger screen.

Ctrl-C restores the terminal. `--seed 42` repeats the moves, `--pieces 40`
prints the scores after a finite session, and `--tick-ms` sets animation speed.
At the default speed gravity moves a piece down every 250 ms. The player
thinks for 625–875 ms and spaces its control inputs 125 ms apart.

The header shows which execution model the script detected. Luthr starts a
player and renderer per board and sends snapshots over buffered channels.
Upstream Lua 5.4 or newer resumes six ordinary coroutines once per frame on
the main thread. Both paths use the same game and renderer. Upstream Lua uses
its CPU clock to pace frames because its standard library has no sleep function.
Use the same `--seed` and `--pieces` to compare scores.
[Spawn and channels](../docs/cli.md#spawn-and-channels)

## Compare a delayed piece feed

```sh
bash demo/stack_six_feed.sh
bash demo/stack_six_feed.sh lua
```

The feeder shuffles an independent piece bag for each board and supplies it
through a named pipe. It delays board 1's next batch for five seconds after
its first drop. In the Luthr run the other five boards keep moving while
board 1 waits. In the upstream run the display holds until the batch arrives.
Both runs use the same seed. Set `STACK_SIX_SEED` to try another sequence.
