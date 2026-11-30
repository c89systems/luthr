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

for workload in closures metamethods coroutines streaming; do
  for runtime in upstream luthr; do
    profile="$profile_dir/$workload-$runtime"
    LUTHR_BENCHMARK_PROFILE="$profile.pcs" LD_PRELOAD="$profile_dir/sampler.so" \
      "$build_dir/tests/e2e/benchmark_$runtime" tests/e2e/benchmark.lua \
      "$build_dir/tests/e2e" "$workload" generational 1 0 1 4096
    test -s "$profile.pcs"
    while IFS= read -r object; do
      if [[ -f $object ]]; then
        awk -F '\t' -v path="$object" '$1 == path { print $2 }' "$profile.pcs" |
          addr2line -f -e "$object" |
          awk 'NR % 2 == 1' | sort | uniq -c |
          awk -v file="${object##*/}" '{ print $1, file, $2 }'
      else
        awk -F '\t' -v path="$object" '$1 == path { n++ } END { print n, path }' \
          "$profile.pcs"
      fi
    done < <(cut -f 1 "$profile.pcs" | sort -u) | sort -nr > "$profile.txt"
    printf '\n%s %s CPU samples\n' "$workload" "$runtime"
    sed -n '1,20p' "$profile.txt"
  done
done
