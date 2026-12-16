#!/usr/bin/env bash
set -euo pipefail
workload=snapshot
title=Snapshot
configure_workload() {
    size=${SNAPSHOT_READERS-8}
    steps=${SNAPSHOT_UPDATES-32}
    check_range SNAPSHOT_READERS "$size" 2 1024
    check_range SNAPSHOT_UPDATES "$steps" 1 4096
    units=$(( size*steps*16384 ))
    (( units <= 1000000000 )) || fail 'total lookups must not exceed 1000000000'
    expected=$(( units*16385/2 ))
    columns=$'readers\tlookups\tupdates'
    rate_label=lookups_per_s
    result_label=key_sum
    warmup='warmup_readers=2 warmup_updates=2 routes=16384'
}
source "$(dirname "$0")/../common/run.sh"
