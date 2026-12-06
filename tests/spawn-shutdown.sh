#!/usr/bin/env bash
set -euo pipefail

script=$1
scratch=$2
mode=$3
shift 3
rm -f -- "$scratch.escaped"
status=0
"$@" "$script" "$mode" "$scratch" || status=$?
if [[ "$mode" == process_exit ]]; then
    test "$status" -eq 23
    exit
fi
test "$status" -eq 0
# An orphaned shell child would still write this marker after Luthr exits.
sleep 1.1
test ! -e "$scratch.escaped"
