#!/usr/bin/env bash
set -euo pipefail

if [[ $# < 2 || $# > 3 ]]; then
  printf 'usage: %s <candidate-build-dir> <baseline-library> [workload]\n' "$0" >&2
  exit 2
fi
workload=${3:-streaming}
if [[ ! $workload =~ ^[a-z][a-z0-9_]*$ ]]; then
  printf 'invalid Lua benchmark name %s\n' "$workload" >&2
  exit 2
fi
build_dir=$(cd -- "$1" && pwd -P)
baseline_dir=$(cd -- "$(dirname "$2")" && pwd -P)
baseline="$baseline_dir/$(basename "$2")"
test -f "$baseline"
output="${LUTHR_PAIRED_OUTPUT:-$build_dir/benchmarks/performance-gate/$workload-pair.csv}"
mkdir -p "$(dirname -- "$output")"
printf 'collector,variant,pair,sample,checksum,cpu_ns,wall_ns\n' > "$output"
darwin=0
if [[ $(uname -s) == Darwin ]]; then darwin=1; fi
case "$workload" in
  ledger|event_report)
    args=("$build_dir/tests/e2e/scheduled_luthr" "tests/e2e/apps/$workload.lua" "$workload")
    probe=(1 0 1 16 1 0 0 default-allocator hash-seed=21)
    sample=(1 0 8 8192 1 0 0 default-allocator hash-seed=21)
    app_sample='^\{"sample":1,"checksum":([0-9]+),"cpu_ns":([0-9]+),"wall_ns":([0-9]+),'
    ;;
  *)
    args=("$build_dir/tests/e2e/benchmark_luthr" tests/e2e/benchmark.lua
          "$build_dir/tests/e2e" "$workload")
    probe=(1 0 128 1)
    sample=(1 1 1 100)
    app_sample=
    ;;
esac
if ((darwin)); then
  loader=$(DYLD_PRINT_LIBRARIES=1 DYLD_LIBRARY_PATH="$baseline_dir" \
    "${args[@]}" incremental "${probe[@]}" 2>&1)
  if [[ $loader != *"$baseline_dir/libluthr."* ]]; then
    printf 'the benchmark did not load the baseline dylib\n%s\n' "$loader" >&2
    exit 1
  fi
else
  interpreter=$(LC_ALL=C readelf -l "${args[0]}" |
    sed -n 's/.*Requesting program interpreter: \([^]]*\)\].*/\1/p')
  if [[ $interpreter == */ld-musl-*.so.1 ]]; then
    # An absolute preload path and a DT_NEEDED name can load two copies on musl.
    baseline_soname="$baseline_dir/libluthr.so.0"
    if [[ ! $baseline_soname -ef $baseline ]]; then
      printf 'the musl baseline must be available as %s\n' "$baseline_soname" >&2
      exit 1
    fi
    baseline="$baseline_soname"
    baseline_env=(LD_LIBRARY_PATH="$baseline_dir")
  else
    baseline_env=(LD_PRELOAD="$baseline")
  fi
  check_linux_runtime() {
    local expected=$1 loader runtimes
    shift
    loader=$(env -u LD_PRELOAD "$@" "$interpreter" --list "${args[0]}" 2>&1)
    runtimes=$(LC_ALL=C awk '/(^|[[:space:]\/])libluthr[.]so[.]/ { ++count } END { print count + 0 }' <<<"$loader")
    if [[ $runtimes != 1 || $loader != *"$expected "* ]]; then
      printf 'expected only %s in the benchmark process\n%s\n' "$expected" "$loader" >&2
      return 1
    fi
  }
  check_linux_runtime "$baseline" "${baseline_env[@]}"
  check_linux_runtime "$build_dir/libluthr.so.0"
fi

report="$build_dir/benchmarks/performance-gate/lua/summary.csv"
for collector in incremental generational; do
  checksum=
  if [[ -z $app_sample && -s $report ]]; then
    repetitions=$(LC_ALL=C awk -F, -v workload="$workload" -v collector="$collector" '
      $1 == workload && $2 == collector && $3 ~ /^[1-9][0-9]*$/ { print $3; exit }
    ' "$report")
    sample[3]=${repetitions:-100}
  fi
  for pair in 1 2 3 4 5 6 7; do
    order=(baseline candidate)
    if ((pair % 2 == 0)); then order=(candidate baseline); fi
    for variant in "${order[@]}"; do
      dir=$build_dir
      if [[ $variant == baseline ]]; then dir=$baseline_dir; fi
      if ((darwin)); then
        record=$(DYLD_LIBRARY_PATH="$dir" "${args[@]}" "$collector" "${sample[@]}")
      elif [[ $variant == baseline ]]; then
        record=$(env -u LD_PRELOAD "${baseline_env[@]}" "${args[@]}" "$collector" "${sample[@]}")
      else
        record=$(env -u LD_PRELOAD "${args[@]}" "$collector" "${sample[@]}")
      fi
      if [[ -n $app_sample && $record =~ $app_sample ]]; then
        record="1,${BASH_REMATCH[1]},${BASH_REMATCH[2]},${BASH_REMATCH[3]}"
      fi
      if [[ ! $record =~ ^1,([0-9]+),[0-9]+,[0-9]+$ ]]; then
        printf 'invalid %s sample from %s\n' "$workload" "$variant" >&2
        exit 1
      fi
      if [[ -z $checksum ]]; then checksum=${BASH_REMATCH[1]}; fi
      if [[ ${BASH_REMATCH[1]} != "$checksum" ]]; then
        printf '%s checksum mismatch for %s\n' "$workload" "$variant" >&2
        exit 1
      fi
      printf '%s,%s,%s,%s\n' "$collector" "$variant" "$pair" "$record" >> "$output"
    done
  done
done

LC_ALL=C awk -F, '
  NR > 1 { wall[$1, $3, $2] = $7 }
  END {
    for (pair = 1; pair <= 7; pair++)
      for (collector in modes)
        printf "%s %.9f\n", collector,
          wall[collector, pair, "candidate"] / wall[collector, pair, "baseline"]
  }
  BEGIN { modes["incremental"] = modes["generational"] = 1 }
' "$output" |
  LC_ALL=C sort -k1,1 -k2,2n |
  LC_ALL=C awk -v workload="$workload" '++samples[$1] == 4 {
    printf "%s/%s %.3fx baseline wall time\n", workload, $1, $2
  }'
