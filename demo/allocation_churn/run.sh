#!/usr/bin/env bash
set -euo pipefail
workload=allocation_churn
title='Allocation Churn'
configure_workload() {
    size=${ALLOCATION_CHURN_WORKERS-8}
    steps=${ALLOCATION_CHURN_ROUNDS-64}
    check_range ALLOCATION_CHURN_WORKERS "$size" 2 256
    check_range ALLOCATION_CHURN_ROUNDS "$steps" 1 10000
    units=$(( size*steps*1984 ))
    (( units <= 1000000000 )) || fail 'total nodes must not exceed 1000000000'
    expected=$(( units*(units+1)/2 ))
    columns=$'workers\tnodes\trounds'
    result_label=node_sum
    rate_label=nodes_per_s
    warmup='warmup_workers=2 warmup_rounds=2'
    measure_latency=1
}
source "$(dirname "$0")/../common/run.sh"
