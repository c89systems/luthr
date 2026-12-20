#!/usr/bin/env bash
set -euo pipefail
workload=policy_engine
title='Policy Engine'
configure_workload() {
    size=${POLICY_ENGINE_READERS-8}
    steps=${POLICY_ENGINE_ROUNDS-32}
    check_range POLICY_ENGINE_READERS "$size" 2 256
    check_range POLICY_ENGINE_ROUNDS "$steps" 1 10000
    units=$(( size*steps*4096 ))
    (( units <= 1000000000 )) || fail 'total requests must not exceed 1000000000'
    expected=$(( size*steps*5010432 ))
    columns=$'readers\trequests\trounds'
    result_label=decision_sum
    rate_label=requests_per_s
    warmup='warmup_readers=2 warmup_rounds=2'
    measure_latency=1
}
source "$(dirname "$0")/../common/run.sh"
