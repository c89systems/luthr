#!/usr/bin/env bash
set -euo pipefail

ref=$(git log -1 --format='%(trailers:key=Performance-Baseline,valueonly)')
if [[ -z $ref && ${PERFORMANCE_OUTCOME:-} == failure ]]; then
  ref=${PREVIOUS_SHA:-}
fi
if [[ -n $ref && $ref != 0000000000000000000000000000000000000000 ]]; then
  [[ $ref =~ ^[0-9a-f]{40}$ ]]
  printf 'ref=%s\n' "$ref" >> "$GITHUB_OUTPUT"
fi
