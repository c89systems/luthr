#!/usr/bin/env bash
set -euo pipefail
workload=big
title=Big
configure_workload() {
    size=${BIG_ACTORS-100}
    steps=${BIG_ROUNDS-10000}
    check_range BIG_ACTORS "$size" 2 1000000
    check_range BIG_ROUNDS "$steps" 1 50000000
    local requests=$(( size*steps ))
    (( requests <= 100000000 )) || fail 'BIG_ACTORS times BIG_ROUNDS must not exceed 100000000'
    units=$(( 2*requests ))
    expected=$(( requests*(requests+1)/2 ))
    columns=$'actors\tmessages\trounds_per_actor'
    result_label=ticket_sum
    warmup='warmup_actors=10 warmup_rounds=1000'
}
validate_luthr_workload() {
    "$luthr" -E big/luthr/check.lua "$size" "$steps"
}
source "$(dirname "$0")/../common/run.sh"
