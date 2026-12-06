#!/usr/bin/env bash
set -euo pipefail

interpreter=$1
demo=$2
scratch=$3
upstream=$4
for client in "$interpreter" "$upstream"; do
    if ! "$client" -e 'require("socket")' >/dev/null 2>&1; then
        printf 'Stack Six requires LuaSocket for %s.\n' "$client"
        exit 77
    fi
done
mkdir -p "$scratch"

# The demo and its TCP relay share a terminal job.
set -m
job=
cleanup() {
    if [[ -n "$job" ]]; then
        kill -TERM -- "-$job" 2>/dev/null || true
        wait "$job" 2>/dev/null || true
    fi
}
trap cleanup EXIT

check_wait() {
    local client=$1 columns=$2 lines=$3 output=$4
    local before after
    local wait_row=$'\e[26;1H\e[38;5;244m└─ \e[1;38;5;159mNETWORK WAIT'
    COLUMNS=$columns LINES=$lines "$client" "$demo" \
        --pieces 16 --tick-ms 1 --latency-ms 2000 >"$output" &
    job=$!
    for ((attempt=0; attempt<200; attempt++)); do
        if grep -qF "$wait_row" "$output"; then break; fi
        sleep 0.02
    done
    grep -qF "$wait_row" "$output"
    # Count acknowledged turns while match 1 player 1 is blocked.
    sleep 0.10
    before=$(grep -oE '[0-9]{2} ACK' "$output" | wc -l)
    sleep 0.55
    after=$(grep -oE '[0-9]{2} ACK' "$output" | wc -l)
    if [[ "$client" == "$interpreter" ]]; then
        test "$after" -gt "$before"
    else
        test "$after" -eq "$before"
    fi
    wait "$job"
    job=
    grep -qF '4 VERSUS MATCHES' "$output"
    for match in 1 2 3 4; do
        grep -qF "MATCH 0$match" "$output"
    done
    test "$(grep -oE 'Match [1-4]  P1 [0-9]+ pts .*P2 [0-9]+ pts .*(WINS / P[12] LOSES|DRAW)' "$output" | wc -l)" -eq 4
    grep -qE 'Match [1-4].*[1-9][0-9]* received' "$output"
    grep -qF $'\e[?1049l' "$output"
}

check_wait "$interpreter" 148 53 "$scratch/luthr"
check_wait "$upstream" 213 59 "$scratch/upstream"
grep -qF 'LUTHR WORKER THREADS' "$scratch/luthr"
grep -qF 'LUA COOPERATIVE COROUTINES' "$scratch/upstream"
for position in $'\e[2;1H' $'\e[2;99H' $'\e[53;147H'; do
    grep -qF "$position" "$scratch/upstream"
done

status=0
COLUMNS=147 LINES=53 "$upstream" "$demo" >"$scratch/too-small" 2>"$scratch/size-error" || status=$?
test "$status" -eq 2
test ! -s "$scratch/too-small"
grep -qF 'requires at least 148 columns and 53 rows (detected 147x53)' "$scratch/size-error"

COLUMNS=148 LINES=53 "$interpreter" "$demo" >"$scratch/interrupted" 2>"$scratch/error" &
job=$!
for ((attempt=0; attempt<100; attempt++)); do
    if grep -qF 'STACK SIX' "$scratch/interrupted"; then break; fi
    sleep 0.02
done
grep -qF 'STACK SIX' "$scratch/interrupted"
kill -INT -- "-$job"
status=0
wait "$job" || status=$?
job=
[[ "$status" -eq 130 || "$status" -eq 1 ]]
grep -qF 'interrupted!' "$scratch/error"
grep -qF $'\e[?25h\e[?1049l' "$scratch/interrupted"
