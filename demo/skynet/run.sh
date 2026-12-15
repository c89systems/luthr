#!/usr/bin/env bash
# Linux comparison runner. Each measurement gets a fresh process and one warmup.
set -euo pipefail
export LC_ALL=C
ulimit -c 0
luthr=$1 clock=$2 out=$3
cd "$(dirname "$0")"
leaves=${SKYNET_LEAVES-1000000}
batch=${SKYNET_BATCH-10}
samples=${SKYNET_SAMPLES-3}
limit=${SKYNET_TIMEOUT-180}
if [[ ! -v SKYNET_SLOTS ]]; then
    SKYNET_SLOTS=$("$luthr" -E -e '
        local ready = coroutine.channel(0)
        coroutine.spawn(function() ready:send(true) end)
        ready:recv()
        print(require("luthr.tasks").snapshot().slots)')
fi
read -ra widths <<< "$SKYNET_SLOTS"
read -ra runtimes <<< "${SKYNET_RUNTIMES-luthr}"

fail() { echo "Skynet: $*" >&2; exit 2; }
[[ $leaves =~ ^10{0,6}$ ]] || fail 'SKYNET_LEAVES must be a power of ten from 1 to 1000000'
[[ $batch =~ ^(1|2|5|10)$ ]] || fail 'SKYNET_BATCH must be 1, 2, 5 or 10'
[[ $samples =~ ^[1-9][0-9]{0,3}$ ]] || fail 'SKYNET_SAMPLES must be 1 to 9999'
[[ $limit =~ ^[1-9][0-9]{0,4}$ ]] || fail 'SKYNET_TIMEOUT must be 1 to 99999 seconds'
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
echo "Skynet results: $run"
export GOCACHE="$out/go-cache" GOTOOLCHAIN=local GOTELEMETRY=off
export DOTNET_CLI_HOME="$out/dotnet-home" DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_GENERATE_ASPNET_CERTIFICATE=false DOTNET_NOLOGO=1
export CARGO_HOME="$out/cargo"
{
    uname -smr
    grep -m1 'model name' /proc/cpuinfo || true
    echo "max_map_count=$(cat /proc/sys/vm/max_map_count)"
    echo "warmup_leaves=1000 timeout_s=$limit"
    if git rev-parse --verify HEAD 2>/dev/null; then git status --short; fi
    sha256sum "$luthr" "$clock" run.sh luthr/skynet.lua go/main.go dotnet/Program.cs \
        dotnet/Skynet.csproj rust/src/main.rs rust/Cargo.toml rust/Cargo.lock python3/skynet.py
    for runtime in "${runtimes[@]}"; do
        case $runtime in
            luthr) "$luthr" -v ;;
            go) go version; go build -p 1 -o "$out/skynet-go" go/main.go ;;
            dotnet)
                dotnet --version
                dotnet --list-runtimes
                dotnet build dotnet/Skynet.csproj -c Release -m:1 --disable-build-servers \
                    -p:UseSharedCompilation=false --artifacts-path "$out/dotnet" ;;
            rust)
                rustc --version
                cargo build --locked --release --jobs 1 --manifest-path rust/Cargo.toml \
                    --target-dir "$out/rust" ;;
            python3)
                command -v python3 >/dev/null || fail "missing python3 (need 3.11+)"
                python3 -I -B -c 'import sys
if sys.version_info < (3, 11):
    sys.exit("Skynet requires Python 3.11+ for asyncio.TaskGroup")
print(sys.implementation.name, sys.version)
print("asyncio_event_loops=1")' ;;
        esac
    done
} | tee "$run/environment.txt"

table="$run/samples.tsv"
printf 'runtime\tleaves\ttasks\troot_batch\tslots\tcpus\tsample\tstatus\tsum\twork_ns\ttasks_per_s\tprocess_s\tuser_s\tsystem_s\tpeak_kib\n' | tee "$table"
tasks=$(( (10*leaves-1)/9 ))
expected=$(( leaves*(leaves-1)/2 ))
failed=0
for width in "${widths[@]}"; do
    mask=$(IFS=,; echo "${cpus[*]:0:width}")
    for ((sample=1;sample<=samples;sample++)); do
        # Rotate the first runtime to distribute order effects.
        for ((i=0;i<${#runtimes[@]};i++)); do
            runtime=${runtimes[(i+sample-1)%${#runtimes[@]}]}
            args=("$leaves" "$width" "$batch")
            case $runtime in
                luthr) cmd=("$luthr" -E -W --max-threads "$((width+1))" luthr/skynet.lua "${args[@]}" "$clock") ;;
                go) cmd=("$out/skynet-go" "${args[@]}") ;;
                dotnet) cmd=(dotnet "$out/dotnet/bin/Skynet/release/Skynet.dll" "${args[@]}") ;;
                rust) cmd=("$out/rust/release/skynet" "${args[@]}") ;;
                python3) cmd=(python3 -I -B python3/skynet.py "${args[@]}") ;;
            esac
            base="$run/$runtime-$width-$sample"
            status=0
            /usr/bin/time -q -f '%e\t%U\t%S\t%M' -o "$base.time" \
                timeout -k 5 "$limit" taskset -c "$mask" "${cmd[@]}" \
                >"$base.out" 2>"$base.err" || status=$?
            sum=- ns=- rate=-
            result=$(<"$base.out")
            if ((status == 0)) && [[ $result =~ ^([0-9]+)$'\t'([1-9][0-9]*)$ && ${BASH_REMATCH[1]} == "$expected" ]]; then
                sum=$expected
                ns=${BASH_REMATCH[2]}
                rate=$(( tasks*1000000000/ns ))
            else
                if ((status == 0)); then status=invalid; fi
                echo "Skynet $runtime width=$width sample=$sample failed ($status), see $base.err and $base.out" >&2
                head -3 "$base.err" >&2
                failed=1
            fi
            printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
                "$runtime" "$leaves" "$tasks" "$batch" "$width" "$mask" "$sample" \
                "$status" "$sum" "$ns" "$rate" "$(<"$base.time")" | tee -a "$table"
        done
    done
done
{
    printf 'runtime\tslots\tcompleted\tattempted\tmedian_ms\n'
    # Keep incomplete series visible without reporting a survivor-only median.
    tail -n +2 "$table" | sort -k5,5n -k1,1 -k10,10n | awk '
        function summarize(    m, median) {
            if (!total) return
            median = "-"
            if (passed == total) {
                m = int((total + 1) / 2)
                median = sprintf("%.6f", (times[m] + times[total+1-m]) / 2000000)
            }
            printf "%s\t%d\t%d\t%d\t%s\n", name, slots, passed, total, median
            passed = total = 0
        }
        name != $1 || slots != $5 { summarize(); name = $1; slots = $5 }
        { total++; if ($8 == "0") times[++passed] = $10 }
        END { summarize() }'
} | tee "$run/summary.tsv"
exit "$failed"
