#!/usr/bin/env bash
set -euo pipefail

make_program=$1 jobs=$2 lifecycle=$3 candidate=$4 mode=$5
case $mode in
  release|hardening) ;;
  *) printf 'Unknown release matrix mode: %s\n' "$mode" >&2; exit 2 ;;
esac
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
if [[ $(uname -s)-$(uname -m) != Linux-x86_64 ]]; then
  printf 'The release matrix requires the x86_64 Linux workstation.\n' >&2
  exit 1
fi

unset MAKEFLAGS MFLAGS MAKEOVERRIDES
run_make() {
  "$make_program" "$@" JOBS="$jobs" LIFECYCLE_SCRIPTS_DIR="$lifecycle" CANDIDATE_VERSION="$candidate"
}

if [[ $mode == release ]]; then
  run_make prepare TARGET=x86_64-linux-gnu
fi
mapfile -t targets < cmake/ReleaseTargets.txt
for target in "${targets[@]}"; do
  if [[ $mode == hardening && $target != armhf-* && $target != aarch64-* ]]; then
    continue
  fi
  printf '\n== %s ==\n' "$target"
  if [[ $target == arm64-apple-darwin ]]; then
    run_make package TARGET="$target" CONFIG=release BUILD_TESTING=OFF TEST_RUNNER=
    continue
  fi
  runner=
  case $target in
    armhf-*) emulator=qemu-arm ;;
    aarch64-*) emulator=qemu-aarch64 ;;
    *) emulator= ;;
  esac
  if [[ -n $emulator ]]; then
    if ! command -v "$emulator" >/dev/null; then
      printf 'Missing %s for %s.\n' "$emulator" "$target" >&2
      exit 1
    fi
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
  performance=ON
  build_args=()
  if [[ -n $runner && $mode == release ]]; then
    performance=OFF
    build_args=(--target qemu_smoke_build)
  fi
  options=(TARGET="$target" CONFIG=release BUILD_TESTING=ON PERFORMANCE_GATE="$performance" TEST_RUNNER="$runner")
  run_make configure "${options[@]}"
  cmake --build "$release_dir" --parallel "$jobs" "${build_args[@]}"
  if [[ $performance == ON ]]; then
    cmake "-Dbuild_dir=$release_dir" -Dperformance_gate=ON -Drelease_matrix=ON -P tests/RunTests.cmake
  else
    ctest --test-dir "$release_dir" -L '^qemu_smoke$' \
      --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
  fi
  if [[ $mode == release ]]; then
    cmake --build "$release_dir" --target package_sdk --parallel "$jobs"
  fi
done
if [[ $mode == release ]]; then
  run_make package-checksums
fi
