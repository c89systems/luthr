# Stack Six

Four matches share a terminal in a 2×2 grid. Each match has two AI players
side by side. They draw the same shuffled pieces and advance at their own
pace. Both players choose legal placements, rotate and shift the falling
piece, and send one garbage row to their rival for every line they clear.

Run from the checkout with LuaSocket installed for Lua 5.5 and a UTF-8 terminal
of at least 148 columns by 49 rows. The compact layout puts both scores
in the shared match header. Use the same entrypoint on either runtime.

```sh
build/release/luthr demo/stack_six.lua
lua demo/stack_six.lua
```

The local TCP relay repeatedly delays replies by 6.5 seconds, rotating
through active players. A bright-red **SIMULATED NETWORK STALL** banner
names the player waiting for a TCP reply. The warning label blinks on
terminals that support it. On Luthr, that board dims and says **UNRESPONSIVE**
while other players keep completing turns. The cooperative Lua display
freezes with the pending reply shown in the banner.

When the terminal has room on the right, the scheduler panel shows VM frame
progress and task and worker counts. Luthr also shows the last observed worker
and logical CPU for each player. A sample can change as a coroutine moves.

Each match ends when a player tops out. Its header and boards show the winner
and the player who topped out. The footer tracks acknowledged turns and garbage
rows sent and received during play. The final screen stays open until Ctrl-C.

Resize the terminal before launching. Set both `COLUMNS` and `LINES` when
redirecting output. Ctrl-C restores the terminal. Use `--help` for seed,
latency, and animation controls.
