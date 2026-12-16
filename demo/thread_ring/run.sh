#!/usr/bin/env bash
set -euo pipefail
workload=thread_ring
title='Thread Ring'
configure_workload() {
    size=${THREAD_RING_ACTORS-503}
    steps=${THREAD_RING_HOPS-1000000}
    check_range THREAD_RING_ACTORS "$size" 2 1000000
    check_range THREAD_RING_HOPS "$steps" 1 1000000000
    units=$steps
    expected=$(( 1+steps%size ))
    columns=$'actors\tmessages\thops'
    result_label=winner
    warmup='warmup_actors=31 warmup_hops=1000'
}
source "$(dirname "$0")/../common/run.sh"
