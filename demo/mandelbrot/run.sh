#!/usr/bin/env bash
set -euo pipefail
workload=mandelbrot
title=Mandelbrot
configure_workload() {
    size=${MANDELBROT_SIZE-512}
    steps=128
    case $size in
        32) expected=667940 ;;
        128) expected=40029302 ;;
        512) expected=2529607945 ;;
        1024) expected=20189157599 ;;
        *) fail 'MANDELBROT_SIZE must be 32, 128, 512 or 1024' ;;
    esac
    units=$(( size*size ))
    columns=$'size\tpixels\titeration_limit'
    rate_label=pixels_per_s
    result_label=weighted_iterations
    warmup='warmup_size=32 warmup_iterations=128 fractional_bits=24'
}
source "$(dirname "$0")/../common/run.sh"
