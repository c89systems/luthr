#!/usr/bin/env bash
set -euo pipefail

resolver=$1
fixture=$(mktemp -d "$2.XXXXXX")
trap 'rm -rf -- "$fixture"' EXIT
git -C "$fixture" init -q --template=
git -C "$fixture" -c user.name='Version fixture' -c user.email=fixture@example.invalid \
  -c core.hooksPath=/dev/null -c commit.gpgsign=false commit -q --allow-empty -m fixture
cat > "$fixture/check.cmake" <<'EOF'
cmake_minimum_required(VERSION 3.25)
include("${resolver}")
luthr_version("${source}" version)
if(NOT version STREQUAL expected)
  message(FATAL_ERROR "Expected ${expected}, resolved ${version}")
endif()
EOF

check() {
  cmake "-Dresolver=$resolver" "-Dsource=$1" "-Dexpected=$2" \
    "-DLUTHR_CANDIDATE_VERSION=${3-}" -P "$fixture/check.cmake"
}
reject() {
  local reason=$1
  shift
  if check "$@" > "$fixture/error" 2>&1 || ! grep -F "$reason" "$fixture/error"; then
    cat "$fixture/error" >&2
    return 1
  fi
}
check "$fixture" 0.0.0
check "$fixture" 0.1.2 0.1.2
reject 'Invalid Luthr version' "$fixture" unused latest
git -C "$fixture" tag --no-sign v0.1.3
check "$fixture" 0.1.3
git -C "$fixture" tag --no-sign v0.1.4
reject 'Ambiguous exact Luthr release tags' "$fixture" unused
git -C "$fixture" tag -d v0.1.3 v0.1.4 >/dev/null
git -C "$fixture" -c user.name='Version fixture' -c user.email=fixture@example.invalid \
  tag --no-sign -a v0.1.5 -m fixture
reject 'must be lightweight' "$fixture" unused

mkdir "$fixture/extracted"
printf '%s\n' 0.1.6 > "$fixture/extracted/VERSION"
(cd "$fixture/extracted" && cmake -E sha256sum VERSION > RELEASE_MANIFEST)
check "$fixture/extracted" 0.1.6
printf '%s\n' 0.1.7 > "$fixture/extracted/VERSION"
reject 'VERSION does not match RELEASE_MANIFEST' "$fixture/extracted" unused
