#!/usr/bin/env bash
set -euo pipefail

make_program=$1 jobs=$2 lifecycle=$3 candidate=$4
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
export GIT_NO_REPLACE_OBJECTS=1
cmake "-DLUTHR_CANDIDATE_VERSION=$candidate" -P cmake/ReleaseCheck.cmake
revision=$(git rev-parse HEAD)
if [[ $(uname -s)-$(uname -m) != Linux-x86_64 ]]; then
  printf 'The release gate requires an x86_64 Linux workstation.\n' >&2
  exit 1
fi
unset MAKEFLAGS MFLAGS MAKEOVERRIDES
options=(JOBS="$jobs" LIFECYCLE_SCRIPTS_DIR="$lifecycle" CANDIDATE_VERSION=)
"$make_program" clean
"$make_program" release-matrix "${options[@]}"
"$make_program" format-check
"$make_program" test "${options[@]}" TARGET=x86_64-linux-gnu CONFIG=debug \
  BUILD_TESTING=ON PERFORMANCE_GATE=OFF TEST_RUNNER=
cmake "-DLUTHR_RELEASE_HEAD=$revision" -P cmake/ReleaseArtifacts.cmake
