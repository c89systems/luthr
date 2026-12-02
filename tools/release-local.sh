#!/usr/bin/env bash
set -euo pipefail

make_program=$1 jobs=$2 lifecycle=$3 candidate=$4
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
cmake "-DLUTHR_CANDIDATE_VERSION=$candidate" -P cmake/ReleaseCheck.cmake
revision=$(git rev-parse HEAD)
if [[ $(uname -s)-$(uname -m) != Linux-x86_64 ]]; then
  printf 'The local release gate requires the x86_64 Linux workstation.\n' >&2
  exit 1
fi

unset MAKEFLAGS MFLAGS MAKEOVERRIDES
run_make() {
  "$make_program" "$@" JOBS="$jobs" LIFECYCLE_SCRIPTS_DIR="$lifecycle" CANDIDATE_VERSION=
}

run_make clean
run_make prepare TARGET=x86_64-linux-gnu
run_make format-check
run_make test TARGET=x86_64-linux-gnu CONFIG=debug
run_make memcheck TARGET=x86_64-linux-gnu CONFIG=debug
run_make racecheck TARGET=x86_64-linux-gnu

mapfile -t targets < cmake/ReleaseTargets.txt
for target in "${targets[@]}"; do
  if [[ $target == arm64-apple-darwin ]]; then
    run_make package TARGET="$target" CONFIG=release BUILD_TESTING=OFF
    continue
  fi
  runner=
  case $target in
    armhf-*) emulator=qemu-arm ;;
    aarch64-*) emulator=qemu-aarch64 ;;
    *) emulator= ;;
  esac
  if [[ -n $emulator ]]; then
    command -v "$emulator" >/dev/null
    toolchain=$("$lifecycle/cpkt-toolchains.sh" discover "$target")
    sysroot=$(sed -n 's/^sysroot=//p' <<< "$toolchain")
    if [[ ! -d $sysroot ]]; then
      printf 'Pinned sysroot missing for %s.\n' "$target" >&2
      exit 1
    fi
    runner="$emulator;-cpu;max;-L;$sysroot"
  fi
  release_dir="build/$target/release"
  [[ $target != x86_64-linux-gnu ]] || release_dir=build/release
  options=(TARGET="$target" CONFIG=release BUILD_TESTING=ON PERFORMANCE_GATE=ON TEST_RUNNER="$runner")
  run_make build "${options[@]}"
  ctest --test-dir "$release_dir" -LE '^(install|lifecycle)$' \
    --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
  run_make package "${options[@]}"
done

cmake "-DLUTHR_RELEASE_HEAD=$revision" -P cmake/ReleaseArtifacts.cmake
