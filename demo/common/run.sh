# Shared native Linux harness, sourced by each workload's run.sh.
export LC_ALL=C
ulimit -c 0
fail() { echo "$title: $*" >&2; exit 2; }
check_range() {
    [[ $2 =~ ^[1-9][0-9]{0,9}$ ]] && (( $2 >= $3 && $2 <= $4 )) ||
        fail "$1 must be an integer from $3 to $4"
}
[[ $# == 3 ]] || fail 'expected Luthr executable, clock module and output directory'
luthr=$(realpath "$1")
clock=$(realpath "$2")
out=$(realpath -m "$3")
cd "$(dirname "${BASH_SOURCE[0]}")/.."
rate_label=messages_per_s
measure_latency=0
unset BENCH_LATENCY_FILE
configure_workload

# A per-workload choice takes precedence over the suite-wide option.
prefix=${workload^^}
slots_var=${prefix}_SLOTS
runtimes_var=${prefix}_RUNTIMES
samples_var=${prefix}_SAMPLES
timeout_var=${prefix}_TIMEOUT
samples=${!samples_var-${BENCH_SAMPLES-3}}
limit=${!timeout_var-${BENCH_TIMEOUT-180}}
check_range "$samples_var" "$samples" 1 9999
check_range "$timeout_var" "$limit" 1 99999
limit_ns=$(( limit * 1000000000 ))
# Allow the answer, tab, duration and newline, then probe one extra byte.
# This bounds the number of digits before Bash evaluates the duration.
read_limit=$(( ${#expected} + ${#limit_ns} + 3 ))
if [[ -v $slots_var || -v BENCH_SLOTS ]]; then
    slots=${!slots_var-${BENCH_SLOTS-}}
else
    slots=$("$luthr" -E -e '
        local ready = coroutine.channel(0)
        coroutine.spawn(function() ready:send(true) end)
        ready:recv()
        print(require("luthr.tasks").snapshot().slots)')
fi
read -ra widths <<< "$slots"
read -ra runtimes <<< "${!runtimes_var-${BENCH_RUNTIMES-luthr}}"
(( ${#widths[@]} && ${#runtimes[@]} )) || fail 'specify at least one width and runtime'
for tool in /usr/bin/time timeout taskset; do command -v "$tool" >/dev/null || fail "missing $tool"; done
# Select the same CPUs from the invoking process's actual affinity for every runtime.
mapfile -t cpus < <(awk '/^Cpus_allowed_list:/ {
    n=split($2, ranges, ",")
    for (i=1;i<=n;i++) {
        parts=split(ranges[i], ends, "-")
        for (cpu=ends[1];cpu<=ends[parts];cpu++) print cpu
    }
}' /proc/self/status)
declare -A seen=()
for width in "${widths[@]}"; do
    [[ $width =~ ^[1-9][0-9]{0,3}$ ]] && (( width <= ${#cpus[@]} )) ||
        fail "invalid width $width for ${#cpus[@]} available CPUs"
    [[ ! -v seen[$width] ]] || fail "duplicate width $width"
    seen[$width]=1
done
for runtime in "${runtimes[@]}"; do
    case $runtime in
        luthr|go|dotnet|rust|python3) ;;
        *) fail "unknown runtime $runtime (use luthr, go, dotnet, rust or python3)" ;;
    esac
    [[ ! -v seen[$runtime] ]] || fail "duplicate runtime $runtime"
    seen[$runtime]=1
done

mkdir -p "$out"
run=$(mktemp -d "$out/$(date -u +%Y%m%dT%H%M%SZ)-XXXXXX")
echo "$title results: $run"
if [[ $workload == skynet ]]; then
    build=$out src=skynet program=skynet project=Skynet
    mode=()
else
    build="$(dirname "$out")/common" src=common program=messages project=Messages
    mode=("$workload")
fi
source common/build.sh

table="$run/samples.tsv"
if ((measure_latency)); then
    printf 'runtime\tslots\tsample\tstatus\trounds\tp50_ns\tp99_ns\tmax_ns\n' >"$run/latency.tsv"
fi
printf 'runtime\t%s\tslots\tcpus\tsample\tstatus\t%s\twork_ns\t%s\tprocess_s\tuser_s\tsystem_s\tpeak_kib\n' \
    "$columns" "$result_label" "$rate_label" | tee "$table"
failed=0
for width in "${widths[@]}"; do
    mask=$(IFS=,; echo "${cpus[*]:0:width}")
    for ((sample=1;sample<=samples;sample++)); do
        # Rotate the first runtime to distribute order effects.
        for ((i=0;i<${#runtimes[@]};i++)); do
            runtime=${runtimes[(i+sample-1)%${#runtimes[@]}]}
            args=("${mode[@]}" "$size" "$width" "$steps")
            case $runtime in
                luthr) cmd=("$luthr" -E -W --max-threads "$((width+1))" "$src/luthr/$program.lua" "${args[@]}" "$clock") ;;
                go) cmd=("$build/$program-go" "${args[@]}") ;;
                dotnet) cmd=(dotnet "$build/dotnet/bin/$project/release/$project.dll" "${args[@]}") ;;
                rust) cmd=("$build/rust/release/$program" "${args[@]}") ;;
                python3) cmd=(python3 -I -B "$src/python3/$program.py" "${args[@]}") ;;
            esac
            base="$run/$runtime-$width-$sample"
            if ((measure_latency)); then export BENCH_LATENCY_FILE="$base.latency"; fi
            status=0
            /usr/bin/time -q -f '%e\t%U\t%S\t%M' -o "$base.time" \
                timeout -k 5 "$limit" taskset -c "$mask" "${cmd[@]}" \
                >"$base.out" 2>"$base.err" || status=$?
            answer=- ns=- rate=-
            # Only EOF is valid. A successful read hit a NUL or the size limit.
            result=
            if ((status == 0)) && ! IFS= read -r -d '' -n "$read_limit" result <"$base.out" &&
                [[ $result =~ ^"$expected"$'\t'([1-9][0-9]*)$'\n'$ ]] &&
                (( BASH_REMATCH[1] <= limit_ns )); then
                answer=$expected
                ns=${BASH_REMATCH[1]}
                rate=$(( units*1000000000/ns ))
            elif ((status == 0)); then
                status=invalid
            fi
            if ((measure_latency)); then
                if [[ $status == 0 ]]; then
                    # Keep raw observations in round order and use nearest ranks.
                    latency=$(sort -n "$base.latency" | awk -v n="$steps" -v total="$ns" '
                        !/^[0-9]+$/ || $1 > total {bad=1}
                        {t[NR]=$1; sum+=$1}
                        END {
                            if (bad || NR != n || sum > total) exit 1
                            printf "%s\t%s\t%s", t[int((n+1)/2)], t[int((99*n+99)/100)], t[n]
                        }') || status=invalid
                fi
                if [[ $status != 0 ]]; then latency=$'-\t-\t-'; fi
                printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$runtime" "$width" "$sample" "$status" "$steps" "$latency" >>"$run/latency.tsv"
            fi
            if [[ $status != 0 ]]; then
                answer=- ns=- rate=-
                echo "$title $runtime width=$width sample=$sample failed ($status), see $base.*" >&2
                head -3 "$base.err" >&2
                failed=1
            fi
            printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
                "$runtime" "$size" "$units" "$steps" "$width" "$mask" "$sample" \
                "$status" "$answer" "$ns" "$rate" "$(<"$base.time")" | tee -a "$table"
        done
    done
done
# Never report a survivor-only median.
tail -n +2 "$table" | sort -k5,5n -k1,1 -k10,10n | \
    awk -v rate_label="$rate_label" -v workload="$workload" -v units="$units" -v steps="$steps" -f common/summary.awk | \
    tee "$run/summary.tsv"
exit "$failed"
