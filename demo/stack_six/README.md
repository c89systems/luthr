# Stack Six

Four matches share a terminal in a 2×2 grid. Each match has two AI players
side by side. They draw from the same shuffled seven-tetromino bag and advance
at their own pace. Both players choose legal placements, rotate and shift the falling
piece, and send one garbage row to their rival for every line they clear.

Run from the checkout with LuaSocket installed for Lua 5.5 and a UTF-8 terminal.
Stack Six reads the terminal size at startup and chooses the closest layout
that fits. When both fit, it compares the ratio of columns to rows.

| Minimum terminal size | Scheduler stats |
| --- | --- |
| 146 columns × 54 rows | Below the boards, with one player-sample column per match |
| 172 columns × 49 rows | To the right of the boards |

If neither stats panel fits, the boards alone still fit at 148×49.
Each board shows its own score, with a
**LEADS** badge next to the higher score while both players are in play. Use
the same entrypoint on either runtime.

```sh
build/release/luthr demo/stack_six/stack_six.lua
lua demo/stack_six/stack_six.lua
```

The local TCP relay selects from players requesting a reply and delays those
replies for 5–10 seconds by default. It checks for new stalls on a randomized
timer as requests arrive. Delays start and end independently, with up to two
outstanding at a time. After 30 continuous seconds with any reply held, the
relay releases every held reply and lets play continue without simulated stalls
for at least five seconds. On Luthr the waiting players' boards dim and their
scheduler rows show **WAIT** while other players keep completing turns.
Each board recovers when its own reply arrives. The cooperative Lua display
freezes during a blocking read, and consecutive waits can look like one
longer pause. A bright-red warning names the waiting players and blinks on
terminals that support it.

In either layout, the scheduler panel samples VM frame
progress and scheduler activity roughly every 150 ms. **Lua slots** shows
occupied slots out of the VM's fixed startup count. **Native permits** shows
held permits out of the current native limit. A player waiting in a socket
read can hold a native permit while another player uses its Lua slot.
**Runnable** shows tasks queued for dispatch. Luthr also shows the last
observed worker and logical CPU for each player. A sample can change as a
coroutine moves.

When a player tops out, the opponent wins by surviving that round. A player
behind in rounds keeps playing until they reach it or top out. The cooperative
Lua panel counts only players still in play, including those catching up.
If both top out in the same round, the match is a draw. A green frame and
blinking label mark the winner. Topped-out boards have a red frame and label.
Each board's footer shows its round alongside garbage counts or the current
status. A network wait holds the round until the reply arrives. The final
screen stays open until Ctrl-C.

Resize the terminal before launching. Set both `COLUMNS` and `LINES` when
redirecting output. Ctrl-C restores the terminal. Use `--help` for seed,
latency, and animation controls.
