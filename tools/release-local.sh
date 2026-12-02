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
"$make_program" clean
"$make_program" prerelease JOBS="$jobs" LIFECYCLE_SCRIPTS_DIR="$lifecycle" CANDIDATE_VERSION=
cmake "-DLUTHR_RELEASE_HEAD=$revision" -P cmake/ReleaseArtifacts.cmake
