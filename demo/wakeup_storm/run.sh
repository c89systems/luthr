#!/usr/bin/env bash
set -euo pipefail
workload=wakeup_storm
title='Wakeup Storm'
configure_workload() {
    size=${WAKEUP_STORM_WORKERS-2048}
    steps=${WAKEUP_STORM_ROUNDS-100}
    check_range WAKEUP_STORM_WORKERS "$size" 2 16384
    check_range WAKEUP_STORM_ROUNDS "$steps" 1 10000
    units=$(( size*steps ))
    expected=$(( units*(units+1)/2 ))
    columns=$'workers\twakeups\trounds'
    result_label=ticket_sum
    rate_label=wakeups_per_s
    warmup='warmup_workers=32 warmup_rounds=4'
    measure_latency=1
}
source "$(dirname "$0")/../common/run.sh"
