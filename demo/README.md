# Stack Six

Four matches share a terminal in a 2×2 grid. Each match has two AI players
side by side. They draw the same shuffled pieces and advance at their own
pace. Both players choose legal placements, rotate and shift the falling
piece, and send one garbage row to their rival for every line they clear.

Run from the checkout with LuaSocket installed for Lua 5.5 and a UTF-8 terminal
of at least 148 columns by 53 rows. Use the same entrypoint on either runtime.

```sh
build/release/luthr demo/stack_six.lua
lua demo/stack_six.lua
```

The game starts a local TCP relay for the matches. It delays the first reply
to player 1 in match 1 by 6.5 seconds. The waiting board shows
**NETWORK WAIT**. On Luthr, the other players keep receiving replies and
playing. The cooperative Lua display pauses while the blocking receive is
in progress.

Each match header shows the lead and the final result. A top-out loses
against a surviving opponent. If both top out, the player who placed more
pieces wins. Score breaks ties, and equal results produce a draw.
The footer shows acknowledged turns and garbage
rows sent and received. The terminal prints the final scores when the four
matches finish.

Resize the terminal before launching. Set both `COLUMNS` and `LINES` when
redirecting output. Ctrl-C restores the terminal. Use `--help` for seed,
round length, latency, and animation controls.
