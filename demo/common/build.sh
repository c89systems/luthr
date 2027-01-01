# Build only selected runtimes. The workloads other than Skynet share binaries.
export GOCACHE="$build/go-cache" GOTOOLCHAIN=local GOTELEMETRY=off
export DOTNET_CLI_HOME="$build/dotnet-home" DOTNET_CLI_TELEMETRY_OPTOUT=1
export DOTNET_GENERATE_ASPNET_CERTIFICATE=false DOTNET_NOLOGO=1
export CARGO_HOME="$build/cargo"
mkdir -p "$build"
{
    uname -smr
    grep -m1 'model name' /proc/cpuinfo || true
    echo "max_map_count=$(cat /proc/sys/vm/max_map_count)"
    echo "$warmup timeout_s=$limit"
    if git rev-parse --verify HEAD 2>/dev/null; then git status --short; fi
    sha256sum "$luthr" "$clock" common/{run.sh,build.sh,summary.awk} common/python3/rendezvous.py \
        go.mod "$src"/{go/*.go,dotnet/*.cs,dotnet/*.csproj,rust/Cargo.toml,rust/Cargo.lock,rust/src/main.rs} \
        "$src/luthr/$program.lua" "$src/python3/$program.py" "$workload/run.sh"
    library=${luthr%/*}/libluthr.so.0
    if [[ ${luthr##*/} == luthr_test_host ]]; then
        library=${luthr%/*}/../libluthr.so.0
    fi
    if [[ -f $library ]]; then
        sha256sum "$library"
    fi
    if [[ $src == common ]]; then
        sha256sum common/{luthr/rounds.lua,go/rounds/rounds.go,rust/src/rounds.rs,python3/rounds.py}
        sha256sum {big,thread_ring,ping_pong,bounded_buffer,snapshot,mandelbrot,policy_engine,fairness,wakeup_storm,allocation_churn}/{luthr/*.lua,go/*.go,dotnet/*.cs,rust/*.rs,python3/*.py}
    fi
    for runtime in "${runtimes[@]}"; do
        case $runtime in
            luthr) "$luthr" -v ;;
            go) go version; go build -p 1 -o "$build/$program-go" "./$src/go" ;;
            dotnet)
                dotnet --version
                dotnet --list-runtimes
                dotnet build "$src/dotnet/$project.csproj" -c Release -m:1 --disable-build-servers \
                    -p:UseSharedCompilation=false --artifacts-path "$build/dotnet" ;;
            rust)
                rustc --version
                cargo build --locked --release --jobs 1 --manifest-path "$src/rust/Cargo.toml" \
                    --target-dir "$build/rust" ;;
            python3)
                command -v python3 >/dev/null || fail "missing python3 (need 3.11+)"
                python3 -I -B -c 'import sys
if sys.version_info < (3, 11):
    sys.exit("Python 3.11+ is required for asyncio.TaskGroup")
print(sys.implementation.name, sys.version)
print("asyncio_event_loops=1")' ;;
        esac
    done
} | tee "$run/environment.txt"
