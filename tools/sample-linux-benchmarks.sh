#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 ]]; then
  printf 'usage: %s <native-build-dir>\n' "$0" >&2
  exit 2
fi
build_dir=$1
profile_dir="$build_dir/profiles"
mkdir -p "$profile_dir"
cc -std=c11 -O2 -Wall -Wextra -Werror -fPIC -shared \
  tests/e2e/benchmark_sampler.c -o "$profile_dir/sampler.so" -ldl

sample_benchmark() {
  local profile=$1 object
  shift
  LUTHR_BENCHMARK_PROFILE="$profile.pcs" LD_PRELOAD="$profile_dir/sampler.so" "$@"
  test -s "$profile.pcs"
  while IFS= read -r object; do
    if [[ -f $object ]]; then
      awk -F '\t' -v path="$object" '$1 == path { print $2 }' "$profile.pcs" |
        addr2line -f -e "$object" |
        awk -v file="${object##*/}" '
          NR % 2 == 1 { symbol = $0; next }
          { printf "%s\t%s\t%s\n", file, symbol, $0 }
        '
    else
      awk -F '\t' -v path="$object" '$1 == path { print path "\t-\t??:0" }' \
        "$profile.pcs"
    fi
  done < <(cut -f 1 "$profile.pcs" | sort -u) > "$profile.locations"
  cut -f 1,2 "$profile.locations" | sort | uniq -c | sort -nr > "$profile.txt"
  awk -F '\t' '$3 !~ /^\?\?:/' "$profile.locations" |
    sort | uniq -c | sort -nr > "$profile.lines.txt"
  printf '\n%s CPU samples\n' "${profile##*/}"
  sed -n '1,20p' "$profile.txt"
  if [[ -s $profile.lines.txt ]]; then
    printf '\n%s CPU samples by source line\n' "${profile##*/}"
    sed -n '1,15p' "$profile.lines.txt"
  fi
}

for workload in floating_point closures metamethods coroutines native_callbacks streaming; do
  for runtime in upstream luthr; do
    sample_benchmark "$profile_dir/$workload-$runtime" \
      "$build_dir/tests/e2e/benchmark_$runtime" tests/e2e/benchmark.lua \
      "$build_dir/tests/e2e" "$workload" generational 1 0 1 4096
  done
done

for workload in ledger event_report; do
  for runtime in upstream luthr; do
    sample_benchmark "$profile_dir/$workload-$runtime" \
      "$build_dir/tests/e2e/scheduled_$runtime" "tests/e2e/apps/$workload.lua" \
      "$workload" generational 1 0 32 8192 1 0 0 default-allocator hash-seed=0
  done
done
