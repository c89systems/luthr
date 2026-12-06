#!/usr/bin/env bash
set -euo pipefail

luthr=$1
upstream=$2
launcher=$3
scratch=$4
mkdir -p "$scratch"
export LUTHR_BIN="$luthr" COLUMNS=100 LINES=50
export STACK_SIX_SEED=42 STACK_SIX_PIECES=3 STACK_SIX_STALL_MS=2500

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
    local client=$1 output=$2
    local before after
    bash "$launcher" "$client" --tick-ms 2 >"$output" &
    job=$!
    for ((attempt=0; attempt<200; attempt++)); do
        if grep -qF 'WAITING FOR PIECES' "$output"; then break; fi
        sleep 0.02
    done
    grep -qF 'WAITING FOR PIECES' "$output"
    # Let the frame that displays the wait finish writing before sampling.
    sleep 0.08
    before=$(wc -c <"$output")
    sleep 0.45
    after=$(wc -c <"$output")
    if [[ "$client" == "$luthr" ]]; then
        test "$after" -gt "$before"
    else
        test "$after" -eq "$before"
    fi
    wait "$job"
    job=
}

check_wait "$luthr" "$scratch/luthr"
check_wait "$upstream" "$scratch/upstream"
summary='Board [1-6]  3 drops  [0-9]+ lines  [0-9]+ resets  [0-9]+ pts'
test "$(grep -oE "$summary" "$scratch/luthr" | wc -l)" -eq 6
diff <(grep -oE "$summary" "$scratch/luthr") <(grep -oE "$summary" "$scratch/upstream")
