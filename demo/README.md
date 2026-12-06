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

Ctrl-C restores the terminal. Use `--workers 4` to request four worker
slots, `--seed 42` to repeat the moves, or `--pieces 40` to run a finite
session and print the final scores. `--tick-ms` controls animation speed.
Run with `--help` for the full options.

The program starts 13 Lua tasks in one VM. Each board has a player and a
renderer, and the compositor paints their latest frames. Bounded Luthr
pipes deliver board snapshots. The header shows the configured worker
slots and the highest sampled occupancy during the run. With multiple
worker slots, Luthr can execute the Lua placement searches simultaneously
on separate OS threads. [Lua task API](../docs/cli.md#parallel-tasks)
