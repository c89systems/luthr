#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
luthr=${LUTHR_BIN:-"$root/build/release/luthr"}
if [[ -z ${LUTHR_BIN:-} && ! -x "$luthr" ]]; then luthr=luthr; fi
client=${1:-"$luthr"}
if (($# > 0)); then shift; fi
seed=${STACK_SIX_SEED:-42}
pieces=${STACK_SIX_PIECES:-8}
delay=${STACK_SIX_STALL_MS:-5000}

if [[ ! "$seed" =~ ^[0-9]{1,15}$ || ! "$pieces" =~ ^[1-9][0-9]?$ ||
      ! "$delay" =~ ^[0-9]{1,5}$ ]] || (( pieces < 2 )); then
    printf 'Set a numeric STACK_SIX_SEED, STACK_SIX_PIECES (2–99), and STACK_SIX_STALL_MS.\n' >&2
    exit 2
fi
command -v "$client" >/dev/null
"$luthr" -e 'assert(type(os.sleep) == "function", "the piece feeder requires Luthr")'

mkdir -p -- "$root/build"
directory=$(mktemp -d "$root/build/stack-six-feed.XXXXXXXXXX")
feeder=
cleanup() {
    if [[ -n "$feeder" ]]; then
        kill "$feeder" 2>/dev/null || true
        wait "$feeder" 2>/dev/null || true
    fi
    rm -rf -- "$directory"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

mkfifo "$directory"/board-{1..6} "$directory/next"
"$luthr" "$root/demo/stack_six_feeder.lua" "$directory" "$seed" "$pieces" "$delay" &
feeder=$!
"$client" "$root/demo/stack_six.lua" --seed "$seed" --pieces "$pieces" "$@" --feed "$directory"
