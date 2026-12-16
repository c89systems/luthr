#!/usr/bin/env bash
set -euo pipefail
workload=ping_pong
title='Ping Pong'
configure_workload() {
    size=2
    steps=${PING_PONG_ROUNDS-500000}
    check_range PING_PONG_ROUNDS "$steps" 1 1000000000
    units=$(( 2*steps ))
    expected=$steps
    columns=$'actors\tmessages\trounds'
    result_label=echoes
    warmup='warmup_actors=2 warmup_rounds=1000'
}
source "$(dirname "$0")/../common/run.sh"
