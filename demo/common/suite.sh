#!/usr/bin/env bash
set -euo pipefail
# Preserve the other workloads' results if one series fails.
failed=0
for workload in skynet big thread_ring ping_pong bounded_buffer snapshot mandelbrot \
                policy_engine fairness wakeup_storm allocation_churn; do
    bash "$(dirname "$0")/../$workload/run.sh" "$1" "$2" "$3/$workload" || failed=1
done
exit "$failed"
