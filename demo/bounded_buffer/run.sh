#!/usr/bin/env bash
set -euo pipefail
workload=bounded_buffer
title="Bounded Buffer"
configure_workload() {
    size=${BOUNDED_BUFFER_PAIRS-8}
    steps=${BOUNDED_BUFFER_ITEMS-65536}
    check_range BOUNDED_BUFFER_PAIRS "$size" 2 1024
    check_range BOUNDED_BUFFER_ITEMS "$steps" 1 500000
    units=$(( size*steps ))
    (( units <= 1000000 )) || fail 'total item count must not exceed 1000000'
    expected=$(( units*(units+1)/2 ))
    columns=$'pairs\titems\titems_per_producer'
    result_label=ticket_sum
    rate_label=items_per_s
    warmup='warmup_pairs=2 warmup_items=1000 capacity=64'
}
source "$(dirname "$0")/../common/run.sh"
