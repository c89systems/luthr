#!/usr/bin/env bash
set -euo pipefail

interpreter=$1
demo=$2
scratch=$3
upstream=$4
mkdir -p "$scratch"
export COLUMNS=100 LINES=50

"$interpreter" "$demo" --seed 42 --pieces 40 --tick-ms 0 >"$scratch/finished"
test "$(grep -oE 'Board [1-6]  40 drops  [1-9][0-9]* lines  [0-9]+ resets' "$scratch/finished" | wc -l)" -eq 6
grep -qF '6 PLAYERS' "$scratch/finished"
grep -qF 'LUTHR WORKER THREADS' "$scratch/finished"
grep -qF $'\e[?1049l' "$scratch/finished"

COLUMNS=213 LINES=59 "$upstream" "$demo" --seed 42 --pieces 40 --tick-ms 0 >"$scratch/upstream"
grep -qF 'LUA COOPERATIVE COROUTINES' "$scratch/upstream"
grep -qF $'\e[?1049l' "$scratch/upstream"
grep -qF $'\e[2;1H' "$scratch/upstream"
grep -qF $'\e[2;89H' "$scratch/upstream"
grep -qF $'\e[50;89H' "$scratch/upstream"
summary='Board [1-6]  [0-9]+ drops  [0-9]+ lines  [0-9]+ resets  [0-9]+ pts'
diff <(grep -oE "$summary" "$scratch/finished") <(grep -oE "$summary" "$scratch/upstream")

status=0
COLUMNS=99 "$upstream" "$demo" >"$scratch/too-small" 2>"$scratch/size-error" || status=$?
test "$status" -eq 2
test ! -s "$scratch/too-small"
grep -qF 'requires at least 100 columns and 50 rows (detected 99x50)' "$scratch/size-error"

# Reset SIGINT inherited from Bash's asynchronous launch before running Lua.
set -m
"$interpreter" "$demo" --seed 42 >"$scratch/interrupted" 2>"$scratch/error" &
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
