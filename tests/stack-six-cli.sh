#!/usr/bin/env bash
set -euo pipefail

interpreter=$1
demo=$2
scratch=$3
mkdir -p "$scratch"

"$interpreter" "$demo" --workers 2 --seed 42 --pieces 40 --tick-ms 0 >"$scratch/finished"
test "$(grep -oE 'Board [1-6]  40 drops  [1-9][0-9]* lines  [0-9]+ resets' "$scratch/finished" | wc -l)" -eq 6
grep -qF '2 WORKER SLOTS' "$scratch/finished"
grep -qF $'\e[?1049l' "$scratch/finished"

"$interpreter" "$demo" --workers 1 --seed 42 --pieces 40 --tick-ms 0 >"$scratch/serial"
grep -qF '1 WORKER SLOT ' "$scratch/serial"
summary='Board [1-6]  [0-9]+ drops  [0-9]+ lines  [0-9]+ resets  [0-9]+ pts'
diff <(grep -oE "$summary" "$scratch/serial") <(grep -oE "$summary" "$scratch/finished")

# Reset SIGINT inherited from Bash's asynchronous launch before running Lua.
set -m
"$interpreter" "$demo" --workers 2 --seed 42 >"$scratch/interrupted" 2>"$scratch/error" &
demo_pid=$!
trap 'kill -TERM "$demo_pid" 2>/dev/null || true' EXIT
for ((attempt=0; attempt<100; attempt++)); do
    if grep -qF 'STACK SIX' "$scratch/interrupted"; then
        break
    fi
    sleep 0.02
done
grep -qF 'STACK SIX' "$scratch/interrupted"
kill -INT "$demo_pid"
status=0
wait "$demo_pid" || status=$?
trap - EXIT
test "$status" -eq 1
grep -qF 'interrupted!' "$scratch/error"
grep -qF $'\e[?25h\e[?1049l' "$scratch/interrupted"
