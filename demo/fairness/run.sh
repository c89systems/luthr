#!/usr/bin/env bash
set -euo pipefail
workload=fairness
title='Scheduler Fairness'
configure_workload() {
    size=${FAIRNESS_WORKERS-12}
    steps=${FAIRNESS_ROUNDS-256}
    check_range FAIRNESS_WORKERS "$size" 2 256
    check_range FAIRNESS_ROUNDS "$steps" 1 10000
    units=$(( steps ))
    local jobs=$(( size*steps ))
    expected=$(( jobs*(jobs+1)/2 ))
    columns=$'workers\tprobes\trounds'
    result_label=seed_sum
    rate_label=probes_per_s
    warmup='warmup_workers=2 warmup_rounds=4'
    measure_latency=1
}
source "$(dirname "$0")/../common/run.sh"
