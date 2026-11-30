#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cache="$root/.cache/vendor"

verify_archive() {
  local actual
  actual=$(cmake -E sha256sum "$1")
  if [[ "${actual%% *}" != "$2" ]]; then
    printf 'Lua reference checksum mismatch: %s\n' "$1" >&2
    return 1
  fi
}

while read -r name digest source; do
  archive="$cache/$name"
  if [[ -f "$archive" ]]; then
    verify_archive "$archive" "$digest"
    continue
  fi
  mkdir -p -- "$cache"
  pending=$(mktemp "$cache/$name.download.XXXXXX")
  trap 'rm -- "$pending"' EXIT
  curl --fail --location --proto '=https' --tlsv1.2 --retry 2 \
    --connect-timeout 15 --max-time 120 --output "$pending" "$source"
  verify_archive "$pending" "$digest"
  mv -- "$pending" "$archive"
  trap - EXIT
done <<'ARCHIVES'
lua-5.5.1.tar.gz 1c4b4068d67061f2a2231ad2b5422e77acea1487ea9890f6320af614f4373dce https://www.lua.org/ftp/lua-5.5.1.tar.gz
lua-5.5.1-tests.tar.gz da07b543872dc0bb2ff12aabd0c248578d78df3eb6b67efdc537a46d455c7f31 https://www.lua.org/tests/lua-5.5.1-tests.tar.gz
ARCHIVES
