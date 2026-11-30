#!/usr/bin/env bash
set -euo pipefail
if [[ $# != 4 ]]; then
  printf 'usage: exports.sh <nm> <shared-library> <export-map> <system>\n' >&2
  exit 2
fi
if [[ $4 == Darwin ]]; then
  actual=$("$1" -gUj "$2" | sort -u)
  expected=$(sort -u "$3")
else
  actual=$("$1" -D --defined-only "$2" | awk '{ print $NF }' | sort -u)
  expected=$(sed -n 's/^[[:space:]]*\([A-Za-z_][A-Za-z0-9_]*\);$/\1/p' "$3" | sort -u)
fi
if [[ "$actual" != "$expected" ]]; then
  printf 'Public export mismatch.\nExpected:\n%s\nActual:\n%s\n' "$expected" "$actual" >&2
  exit 1
fi
