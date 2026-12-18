#!/usr/bin/env bash
set -euo pipefail

interpreter=$1
demo=$2
scratch=$3
upstream=$4
for client in "$interpreter" "$upstream"; do
    if ! "$client" -e 'require("socket")' >/dev/null 2>&1; then
        printf 'Stack Six requires LuaSocket for %s.\n' "$client"
        exit 1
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

playing_round=$'ROUND [1-9][0-9]*  \e\\[1;38;5;120m'
sidebar_number=$'\e\\[1;38;5;222m'
single_pattern='MATCH (0[1-4]) / PLAYER ([12]) WAITING FOR TCP REPLY'

wait_for() {
    local output=$1 marker=$2
    for ((attempt=0; attempt<300; attempt++)); do
        if grep -qF "$marker" "$output"; then return; fi
        sleep 0.02
    done
    grep -qF "$marker" "$output"
}

wait_for_recovery() {
    local output=$1 remaining=$2
    # The terminal emits changed rows only. A fixed sampling interval can
    # fall between two turns. Check the entire first overlap, stopping at
    # the next title so a recovering player cannot count as progress.
    for ((attempt=0; attempt<300; attempt++)); do
        if LC_ALL=C playing="$playing_round" awk -v remaining="$remaining" -v single="$single_pattern" '
            {
                overlap = index($0, "[ 2 SIMULATED NETWORK STALLS ]")
                if (!overlap) next
                pair = substr($0, overlap)
                end = index(pair, "\033[1;1H")
                if (!end) next
                recovery = substr(pair, end)
                if (!match(recovery, single)) next
                observed = substr(recovery, RSTART, RLENGTH)
                progress = substr(pair, 1, end - 1) ~ ENVIRON["playing"]
            }
            END {
                if (!observed) exit 1
                if (observed != remaining) print "Expected " remaining ", saw " observed
                if (!progress) print "No playing round appeared while both TCP replies were delayed"
                if (observed != remaining || !progress) exit 2
            }
        ' "$output"; then
            return
        elif [[ $? != 1 ]]; then
            return 1
        fi
        sleep 0.02
    done
    printf 'Timed out waiting for %s in %s\n' "$remaining" "$output" >&2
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

check_overlap() {
    local seed=$1 output=$2 recovery=$3
    local first second left right remaining first_label paired_label
    local paired_pattern='M(0[1-4])/P([12]) \+ M(0[1-4])/P([12]) WAITING FOR TCP'
    local red=$'\e\\[1;91m'
    COLUMNS=$4 LINES=$5 "$interpreter" "$demo" --seed "$seed" \
        --tick-ms 1 --latency-ms 2200 >"$output" 2>"$output.err" &
    job=$!
    wait_for "$output" '[ 2 SIMULATED NETWORK STALLS ]'
    first_label=$(awk 'match($0, /MATCH 0[1-4] \/ PLAYER [12] WAITING FOR TCP REPLY/) {
        print substr($0, RSTART, RLENGTH); exit
    }' "$output")
    paired_label=$(awk 'match($0, /M0[1-4]\/P[12] \+ M0[1-4]\/P[12] WAITING FOR TCP/) {
        print substr($0, RSTART, RLENGTH); exit
    }' "$output")
    [[ $first_label =~ $single_pattern ]]
    first="${BASH_REMATCH[1]}/P${BASH_REMATCH[2]}"
    [[ $paired_label =~ $paired_pattern ]]
    left="${BASH_REMATCH[1]}/P${BASH_REMATCH[2]}"
    right="${BASH_REMATCH[3]}/P${BASH_REMATCH[4]}"
    if [[ $first == "$left" ]]; then
        second=$right
    else
        test "$first" = "$right"
        second=$left
    fi
    remaining=$second
    if [[ $recovery == later-first ]]; then remaining=$first; fi
    wait_for_recovery "$output" "MATCH ${remaining%/*} / PLAYER ${remaining##*/P} WAITING FOR TCP REPLY"
    stop_demo "$output"
    grep -qE "${red}$first ${sidebar_number} *[1-9][0-9]* +[0-9]+${red} WAIT" "$output"
    grep -qE "${red}$second ${sidebar_number} *[1-9][0-9]* +[0-9]+${red} WAIT" "$output"
    grep -qF '4 VERSUS MATCHES' "$output"
    for match in 1 2 3 4; do
        grep -qF $'\e[1;38;5;159m'"M0$match"$'\e[0m' "$output"
    done
}

check_overlap 21 "$scratch/luthr" earlier-first 174 49
check_overlap 85 "$scratch/luthr-first-recovers-last" later-first 146 54
for label in 'LUTHR SCHEDULER' 'Lua slots' 'Native permits' 'Runnable' 'Sampled CPUs' $'\e[54;1H'; do
    grep -qF "$label" "$scratch/luthr-first-recovers-last"
done

check_serial_wait() {
    local output=$1 before after
    COLUMNS=213 LINES=59 "$upstream" "$demo" --seed 21 \
        --tick-ms 1 --latency-ms 2200 >"$output" 2>"$output.err" &
    job=$!
    wait_for "$output" '[ SIMULATED NETWORK STALL ]'
    sleep 0.10
    before=$(grep -oE "$playing_round" "$output" | wc -l)
    sleep 0.50
    after=$(grep -oE "$playing_round" "$output" | wc -l)
    test "$after" -eq "$before"
    local stalls=0
    for ((attempt=0; attempt<300; attempt++)); do
        stalls=$(awk '{n += gsub(/\[ SIMULATED NETWORK STALL \]/, "")} END {print n + 0}' "$output")
        if ((stalls >= 2)); then break; fi
        sleep .02
    done
    test "$stalls" -ge 2
    stop_demo "$output"
    if grep -qF -e '[ 2 SIMULATED NETWORK STALLS ]' -e 'UNRESPONSIVE' "$output"; then return 1; fi
}

check_serial_wait "$scratch/upstream"
grep -qF 'LUTHR WORKER THREADS' "$scratch/luthr"
grep -qF 'LUA COOPERATIVE COROUTINES' "$scratch/upstream"
grep -qF 'LUTHR SCHEDULER' "$scratch/luthr"
grep -qF $'\e[1;38;5;222m1\e[1;38;5;159m shared Lua VM' "$scratch/luthr"
grep -qF 'M:N TASKS / THREADS' "$scratch/luthr"
grep -qE "01/P1 ${sidebar_number} *[1-9][0-9]* +[0-9]+" "$scratch/luthr"
grep -qF 'LUA SCHEDULER' "$scratch/upstream"
grep -qF $'\e[1;38;5;222m1\e[0m VM thread' "$scratch/upstream"
for position in $'\e[2;1H' $'\e[26;79H' $'\e[49;117H'; do
    grep -qF "$position" "$scratch/luthr"
done
for position in $'\e[2;1H' $'\e[2;99H' $'\e[51;147H'; do
    grep -qF "$position" "$scratch/upstream"
done

check_results() {
    local client=$1 output=$2 wins draws
    COLUMNS=$3 LINES=$4 "$client" "$demo" --tick-ms 0 --latency-ms 0 \
        >"$output" 2>"$output.err" &
    job=$!
    wait_for "$output" 'ALL MATCHES COMPLETE   CTRL-C TO EXIT'
    local loss=$'\e\\[91m└─ \e\\[1;91mROUND [1-9][0-9]*  TOPPED OUT'
    local winner=$'\e\\[92m└─ \e\\[92mROUND [1-9][0-9]*  \e\\[1;5;92mWINNER\e\\[0m\e\\[92m'
    wins=$( { grep -oE "$winner" "$output" || true; } | wc -l)
    draws=$( { grep -oF $'\e[1;38;5;159mDRAW\e[0m' "$output" || true; } | wc -l)
    test "$((wins + draws))" -eq 4
    test "$(grep -oE "$loss" "$output" | wc -l)" -ge "$((wins + 2 * draws))"
    grep -qE $'P[12]  [1-9][0-9]* pts  \e\\[1;38;5;16;48;5;159m LEADS \e\\[0m' "$output"
    grep -qE "$playing_round"$'\\+[0-9]{2}\e\\[1;38;5;159m / \e\\[1;38;5;215m-(0[1-9]|[1-9][0-9])' "$output"
    sleep 0.25
    if grep -qF $'\e[?1049l' "$output"; then return 1; fi
    stop_demo "$output"
}

check_results "$interpreter" "$scratch/luthr-results" 148 53
check_results "$upstream" "$scratch/upstream-results" 146 54
grep -qF 'LUA SCHEDULER' "$scratch/upstream-results"
grep -qF '0 live coroutines' "$scratch/upstream-results"

status=0
COLUMNS=174 LINES=48 "$upstream" "$demo" >"$scratch/too-small" 2>"$scratch/size-error" || status=$?
test "$status" -eq 2
test ! -s "$scratch/too-small"
grep -qF 'requires at least 148 columns and 49 rows or 146 columns and 54 rows (detected 174x48)' "$scratch/size-error"
