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
  LUTHR_BENCHMARK_PROFILE="$profile.pcs" LD_PRELOAD="$profile_dir/sampler.so" "$@" </dev/null
  test -s "$profile.pcs"
  while IFS= read -r object; do
    if [[ -f $object ]]; then
      awk -F '\t' -v path="$object" '$1 == path { print $2 }' "$profile.pcs" |
        addr2line -a -f -i -e "$object" |
        awk -v file="${object##*/}" '
          function emit() {
            if (inner != "") printf "%s\t%s\t%s\t%s\n", file, inner, source, outer
          }
          /^0x[[:xdigit:]]+$/ { emit(); inner = ""; function_line = 1; next }
          function_line { outer = $0; function_line = 0; next }
          { if (inner == "") { inner = outer; source = $0 }; function_line = 1 }
          END { emit() }
        '
    else
      awk -F '\t' -v path="$object" '$1 == path { print path "\t-\t??:0\t-" }' \
        "$profile.pcs"
    fi
  done < <(cut -f 1 "$profile.pcs" | sort -u) > "$profile.locations"
  cut -f 1,2 "$profile.locations" | sort | uniq -c | sort -nr > "$profile.txt"
  awk -F '\t' '$3 !~ /^\?\?:/ { print $1 "\t" $2 "\t" $3 }' "$profile.locations" |
    sort | uniq -c | sort -nr > "$profile.lines.txt"
  cut -f 1,2,4 "$profile.locations" | sort | uniq -c | sort -nr > "$profile.calls.txt"
  printf '\n%s CPU samples\n' "${profile##*/}"
  sed -n '1,20p' "$profile.txt"
  if [[ -s $profile.lines.txt ]]; then
    printf '\n%s CPU samples by source line\n' "${profile##*/}"
    sed -n '1,15p' "$profile.lines.txt"
  fi
  printf '\n%s CPU samples by inline function and enclosing symbol\n' "${profile##*/}"
  sed -n '1,15p' "$profile.calls.txt"
}

profile_lua() {
  local workload=$1 collector=$2 repetitions=$3 runtime
  for runtime in upstream luthr; do
    sample_benchmark "$profile_dir/$workload-$collector-$runtime" \
      "$build_dir/tests/e2e/benchmark_$runtime" tests/e2e/benchmark.lua \
      "$build_dir/tests/e2e" "$workload" "$collector" 1 0 1 "$repetitions"
  done
}

report="$build_dir/benchmarks/performance-gate/lua/summary.csv"
if [[ -s $report ]]; then
  # Profile the failing collector and budget up to four seconds per runtime.
  while IFS=, read -r workload collector repetitions; do
    profile_lua "$workload" "$collector" "$repetitions"
  done < <(LC_ALL=C awk -F, '
    NR > 1 && NF == 10 && $10 >= 1.25 {
      wall = $8 > $9 ? $8 : $9
      count = wall > 0 ? int(4e9 / wall * $3) : 1
      if (count < 1) count = 1
      if (count > 4096) count = 4096
      printf "%s,%s,%d\n", $1, $2, count
    }
  ' "$report")
else
  for workload in floating_point closures metamethods coroutines native_callbacks streaming; do
    profile_lua "$workload" generational 4096
  done
fi

for workload in ledger event_report; do
  for runtime in upstream luthr; do
    sample_benchmark "$profile_dir/$workload-$runtime" \
      "$build_dir/tests/e2e/scheduled_$runtime" "tests/e2e/apps/$workload.lua" \
      "$workload" generational 1 0 32 8192 1 0 0 default-allocator hash-seed=0
  done
done
