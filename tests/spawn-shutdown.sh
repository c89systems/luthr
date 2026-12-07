#!/usr/bin/env bash
set -euo pipefail

script=$1
scratch=$2
mode=$3
shift 3
if [[ "$mode" == interrupt_* ]]; then
    ready_files=("$scratch.ready")
    if [[ "$mode" == interrupt_group || "$mode" == interrupt_pending ]]; then
        ready_files+=("$scratch.ready2")
    fi
    output=$scratch.output
    rm -f -- "${ready_files[@]}" "$output"
    "$@" "$script" "$mode" "$scratch" >"$output" 2>&1 &
    child=$!
    cleanup() {
        if [[ -n "$child" ]]; then
            kill -KILL "$child" 2>/dev/null || true
            wait "$child" 2>/dev/null || true
        fi
        rm -f -- "${ready_files[@]}" "$output"
    }
    trap cleanup EXIT
    for ready in "${ready_files[@]}"; do
        deadline=$((SECONDS + 4))
        while [[ ! -e "$ready" ]]; do
            if (( SECONDS >= deadline )) || ! kill -0 "$child" 2>/dev/null; then
                cat "$output" >&2
                printf 'Interpreter did not reach %s\n' "$ready" >&2
                exit 1
            fi
            sleep 0.01
        done
        kill -INT "$child"
    done
    deadline=$((SECONDS + 4))
    while kill -0 "$child" 2>/dev/null; do
        if (( SECONDS >= deadline )); then
            cat "$output" >&2
            printf 'Interpreter did not finish %s after SIGINT\n' "$mode" >&2
            exit 1
        fi
        sleep 0.01
    done
    status=0
    wait "$child" || status=$?
    child=
    if [[ "$mode" == interrupt_pending ]]; then
        test "$status" -eq 130
        exit
    fi
    if [[ ( "$mode" == interrupt_group || "$mode" == interrupt_command ) && "$status" -eq 0 ]] &&
        grep -Fq 'next group completed' "$output"; then
        exit 0
    fi
    if [[ "$status" -ne 1 ]] || ! grep -Fq 'interrupted!' "$output" ||
        ! grep -Fq 'closed after interrupt' "$output"; then
        cat "$output" >&2
        printf 'Interpreter exited %s with status %d\n' "$mode" "$status" >&2
        exit 1
    fi
    exit 0
fi

if [[ "$mode" == linger ]]; then
    cleanup_linger() {
        rm -f -- "$scratch.release" "$scratch.execute" "$scratch.popen" \
            "$scratch.false" "$scratch.zero" "$scratch.ready" "$scratch.waited"
    }
    cleanup_linger
    trap cleanup_linger EXIT
    "$@" "$script" "$mode" "$scratch"
    test -f "$scratch.waited"
    touch "$scratch.release"
    deadline=$((SECONDS + 3))
    until [[ -f "$scratch.execute" && -f "$scratch.popen" ]] || (( SECONDS >= deadline )); do
        sleep 0.01
    done
    [[ -f "$scratch.execute" && -f "$scratch.popen" ]]
    sleep 0.1
    [[ ! -e "$scratch.false" && ! -e "$scratch.zero" ]]
    exit
fi

rm -f -- "$scratch.escaped"
if [[ "$mode" == abandoned_pipe ]]; then
    rm -f -- "$scratch"
    trap 'rm -f -- "$scratch"' EXIT
fi
if [[ "$mode" == group_exit* || "$mode" == main_exit || "$mode" == main_close || "$mode" == *cleanup_wait ]]; then
    rm -f -- "$scratch.closed"
    trap 'rm -f -- "$scratch.closed"' EXIT
fi
status=0
"$@" "$script" "$mode" "$scratch" || status=$?
if [[ "$mode" == process_exit ]]; then
    test "$status" -eq 23
    exit
fi
if [[ "$mode" == group_exit* ]]; then
    test "$status" -eq 23
    test -f "$scratch.closed"
    test ! -e "$scratch.escaped"
    exit
fi
if [[ "$mode" == terminal_stop ]]; then
    test "$status" -eq 0
    exit
fi
if [[ "$mode" == *cleanup_wait ]]; then
    test "$status" -eq 0
    test -f "$scratch.closed"
    exit
fi
if [[ "$mode" == main_exit || "$mode" == main_close ]]; then
    test "$status" -eq 23
    if [[ "$mode" == main_close ]]; then
        test -f "$scratch.closed"
    else
        test ! -e "$scratch.closed"
    fi
    status=0
fi
if [[ "$status" -ne 0 ]]; then
    printf 'Spawned-process test %s exited with status %d\n' "$mode" "$status" >&2
    exit 1
fi
# An orphaned shell child would still write this marker after Luthr exits.
sleep 1.1
test ! -e "$scratch.escaped"
