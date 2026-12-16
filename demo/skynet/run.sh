#!/usr/bin/env bash
set -euo pipefail
workload=skynet
title=Skynet
configure_workload() {
    size=${SKYNET_LEAVES-1000000}
    steps=${SKYNET_BATCH-10}
    [[ $size =~ ^10{0,6}$ ]] || fail 'SKYNET_LEAVES must be a power of ten from 1 to 1000000'
    [[ $steps =~ ^(1|2|5|10)$ ]] || fail 'SKYNET_BATCH must be 1, 2, 5 or 10'
    units=$(( (10*size-1)/9 ))
    expected=$(( size*(size-1)/2 ))
    columns=$'leaves\ttasks\troot_batch'
    result_label=sum
    rate_label=tasks_per_s
    warmup=warmup_leaves=1000
}
source "$(dirname "$0")/../common/run.sh"
