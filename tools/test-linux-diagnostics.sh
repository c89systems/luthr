#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 || ! ${1:-} =~ ^(x86_64|aarch64|armhf)-linux-(gnu|musl)$ ]]; then
  printf 'usage: %s <linux-target>\n' "$0" >&2
  exit 2
fi
target=$1
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
build_dir="$PWD/build/native-diagnostics/$target"

# The container user may have no writable home directory.
export CPKT_DEPENDENCY_CACHE="$PWD/.cache/cpkt/deps"
cmake -P cmake/LuaReference.cmake
CFLAGS="${CFLAGS:+$CFLAGS }-g1" \
  make build TARGET="$target" CONFIG=release JOBS=3 PERFORMANCE_GATE=ON \
  BUILD_DIR="$build_dir" TOOLCHAIN="$PWD/cmake/toolchains/native-linux.cmake"

ctest --test-dir "$build_dir" -LE '^performance_gate$' \
  --parallel 1 --stop-on-failure --output-on-failure --no-tests=error \
  --output-junit "$build_dir/correctness.xml"
ctest --test-dir "$build_dir" -L '^performance_gate$' \
  --parallel 1 --stop-on-failure --verbose --no-tests=error \
  --output-junit "$build_dir/performance.xml" || {
    status=$?
    bash tools/sample-linux-benchmarks.sh "$build_dir" ||
      printf 'Linux CPU sampling failed\n' >&2
    exit "$status"
  }
