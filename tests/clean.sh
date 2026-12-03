#!/usr/bin/env bash
set -euo pipefail
if [[ $# != 2 || ! -f "$1" || -z "$2" || "$2" == / ]]; then
  printf 'usage: clean.sh <Makefile> <owned-fixture-directory>\n' >&2
  exit 2
fi
fixture=$2
mkdir -p "$fixture"
cp "$1" "$fixture/Makefile"
mkdir -p "$fixture/cmake"
cp "$(dirname -- "$1")/cmake/OwnedPaths.cmake" "$fixture/cmake/"
mkdir -p "$fixture/build/.hidden" "$fixture/dist/.hidden" "$fixture/.cache/.hidden" "$fixture/shared-cache"
printf 'preserve\n' >"$fixture/shared-cache/marker"
other="$fixture/other-checkout"
for name in build dist .cache; do
  mkdir -p "$other/$name"
  printf 'preserve\n' >"$other/$name/marker"
done
CPKT_TOOLCHAIN_CACHE="$fixture/shared-cache" CPKT_DEPENDENCY_CACHE="$fixture/shared-cache" \
  make -C "$fixture" clean ROOT="$other"
for name in build dist .cache; do
  [[ ! -e "$fixture/$name" ]]
  [[ $(cat "$other/$name/marker") == preserve ]]
done
[[ $(cat "$fixture/shared-cache/marker") == preserve ]]
ln -s "$fixture/shared-cache" "$fixture/.cache"
make -C "$fixture" clean
[[ ! -e "$fixture/.cache" && ! -L "$fixture/.cache" ]]
[[ $(cat "$fixture/shared-cache/marker") == preserve ]]

reject_build() {
  if make -C "$fixture" configure "BUILD_DIR=$1" >"$fixture/error" 2>&1 ||
      ! grep -Fq 'Expected an owned path below' "$fixture/error"; then
    cat "$fixture/error" >&2
    return 1
  fi
  [[ ! -e "$1" ]]
}
reject_build "$other/build/outside"
cmake "-Dbuild_dir=$fixture/build/owned/" -P "$fixture/cmake/OwnedPaths.cmake"
ln -s "$other/build" "$fixture/build"
trap 'rm -f -- "$fixture/build"' EXIT
reject_build "$fixture/build/redirected"
[[ $(cat "$other/build/marker") == preserve ]]
