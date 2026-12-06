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

wait_for() {
    local output=$1 marker=$2
    for ((attempt=0; attempt<300; attempt++)); do
        if grep -qF "$marker" "$output"; then return; fi
        sleep 0.02
    done
    grep -qF "$marker" "$output"
}

wait_for_rounds() {
    local output=$1
    for ((attempt=0; attempt<300; attempt++)); do
        if [[ $(awk -F 'NETWORK STALL SIMULATION ON' '{n += NF - 1} END {print n + 0}' "$output") -ge 3 ]]; then
            return
        fi
        sleep 0.02
    done
    return 1
}

stop_demo() {
    local output=$1 status=0
    kill -INT -- "-$job"
    wait "$job" || status=$?
    job=
    [[ "$status" -eq 130 || "$status" -eq 1 ]]
    grep -qF $'\e[?25h\e[?1049l' "$output"
}

check_wait() {
    local client=$1 columns=$2 lines=$3 output=$4
    local before after
    local dim_row=$'\e[25;1H\e[38;5;244m└─ \e[2;38;5;250mUNRESPONSIVE'
    local paired='[ 2 SIMULATED NETWORK STALLS ]'
    local red=$'\e\\[1;91m'
    COLUMNS=$columns LINES=$lines "$client" "$demo" \
        --tick-ms 1 --latency-ms 1800 >"$output" 2>"$output.err" &
    job=$!
    local alert=$'\e[1;5;91m[ SIMULATED NETWORK STALL ]\e[0m\e[1;91m'
    if [[ "$client" == "$interpreter" ]]; then
        wait_for "$output" "$paired"
        wait_for "$output" "$dim_row"
        grep -qE "${red} 01/P1 +[1-9][0-9]* +[0-9]+ WAIT" "$output"
    else
        wait_for "$output" "${alert}  MATCH 01 / PLAYER 1 WAITING FOR TCP REPLY"
        sleep 0.10
    fi
    # Count acknowledged turns while match 1 player 1 is blocked.
    before=$(grep -oE '[0-9]{2} ACK' "$output" | wc -l)
    sleep 0.50
    after=$(grep -oE '[0-9]{2} ACK' "$output" | wc -l)
    if [[ "$client" == "$interpreter" ]]; then
        test "$after" -gt "$before"
    else
        test "$after" -eq "$before"
    fi
    wait_for_rounds "$output"
    stop_demo "$output"
    if [[ "$client" == "$interpreter" ]]; then
        test "$(grep -oF "$paired" "$output" | wc -l)" -eq 1
        grep -qE "${red} 0[2-4]/P[12] +[1-9][0-9]* +[0-9]+ WAIT" "$output"
    else
        test "$(grep -oF '[ SIMULATED NETWORK STALL ]' "$output" | wc -l)" -eq 2
        if grep -qF -e "$paired" -e 'UNRESPONSIVE' "$output"; then return 1; fi
    fi
    grep -qF '4 VERSUS MATCHES' "$output"
    for match in 1 2 3 4; do
        grep -qF "MATCH 0$match" "$output"
    done
}

check_wait "$interpreter" 174 49 "$scratch/luthr"
check_wait "$upstream" 213 59 "$scratch/upstream"
grep -qF 'LUTHR WORKER THREADS' "$scratch/luthr"
grep -qF 'LUA COOPERATIVE COROUTINES' "$scratch/upstream"
grep -qF 'LUTHR SCHEDULER' "$scratch/luthr"
grep -qF 'M:N TASKS / THREADS' "$scratch/luthr"
grep -qE '01/P1 +[1-9][0-9]* +[0-9]+' "$scratch/luthr"
grep -qF 'LUA SCHEDULER' "$scratch/upstream"
grep -qF '1 VM thread' "$scratch/upstream"
for position in $'\e[2;1H' $'\e[26;79H' $'\e[49;117H'; do
    grep -qF "$position" "$scratch/luthr"
done
for position in $'\e[2;1H' $'\e[2;99H' $'\e[53;147H'; do
    grep -qF "$position" "$scratch/upstream"
done

check_results() {
    local client=$1 output=$2
    COLUMNS=148 LINES=53 "$client" "$demo" --tick-ms 0 --latency-ms 0 \
        >"$output" 2>"$output.err" &
    job=$!
    wait_for "$output" 'ALL MATCHES COMPLETE   CTRL-C TO EXIT'
    test "$(grep -oE 'MATCH 0[1-4] +/ +P[12] WINS / P[12] LOSES' "$output" | wc -l)" -eq 4
    test "$(grep -oF 'TOPPED OUT' "$output" | wc -l)" -eq 4
    test "$(grep -oF 'WINNER' "$output" | wc -l)" -eq 4
    grep -qE 'ACK  \+[0-9]{2} / -(0[1-9]|[1-9][0-9])' "$output"
    sleep 0.25
    if grep -qF $'\e[?1049l' "$output"; then return 1; fi
    stop_demo "$output"
}

check_results "$interpreter" "$scratch/luthr-results"
check_results "$upstream" "$scratch/upstream-results"

status=0
COLUMNS=174 LINES=48 "$upstream" "$demo" >"$scratch/too-small" 2>"$scratch/size-error" || status=$?
test "$status" -eq 2
test ! -s "$scratch/too-small"
grep -qF 'requires at least 148 columns and 49 rows (detected 174x48)' "$scratch/size-error"
