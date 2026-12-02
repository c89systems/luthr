#!/usr/bin/env bash
set -euo pipefail
cmake=$1 python=$2 source_dir=$3 work=$4
mkdir -p "$work/origin"
work=$(cd "$work" && pwd -P)
cd "$work"
printf 'Lua archive fixture\n' > origin/lua.tar.gz
printf 'invalid archive\n' > origin/bad.tar.gz
digest=$("$cmake" -E sha256sum origin/lua.tar.gz)
digest=${digest%% *}
bad_digest=$("$cmake" -E sha256sum origin/bad.tar.gz)
bad_digest=${bad_digest%% *}

# Serve fixture bytes on a dynamically assigned port. Bash drives the test.
unset http_proxy HTTP_PROXY all_proxy ALL_PROXY
"$python" -u -m http.server 0 --bind 127.0.0.1 --directory origin > requests.log 2>&1 &
server=$!
trap 'kill "$server" 2>/dev/null || true; wait "$server" 2>/dev/null || true' EXIT
port=
for _ in {1..100}; do
  port=$(sed -n 's/^Serving HTTP on .* port \([0-9][0-9]*\) .*/\1/p' requests.log)
  [[ -z "$port" ]] || break
  kill -0 "$server"
  sleep 0.05
done
[[ "$port" =~ ^[0-9]+$ ]]

cat > drive.cmake <<'CMAKE'
cmake_minimum_required(VERSION 3.25)
include("${source_dir}/cmake/DependencyArchive.cmake")
luthr_dependency_cache(cache)
if(verify)
  luthr_verify_archive("${cache}/archives/sha256/${digest}/${name}" "${digest}")
else()
  luthr_acquire_archive("${cache}" "${name}" "${digest}" "${url}")
endif()
CMAKE

export XDG_CACHE_HOME="$work/host-cache"
export CPKT_DEPENDENCY_CACHE="$work/environment-cache"
cache="$work/explicit-cache"
entry="$cache/archives/sha256/$digest"
url="http://127.0.0.1:$port/lua.tar.gz"
run() {
  "$cmake" "-Dsource_dir=$source_dir" "-DCPKT_DEPENDENCY_CACHE:PATH=$cache" \
    "-Ddigest=$digest" "-Dname=lua.tar.gz" "-Durl=$url" "$@" -P drive.cmake
}
requests() {
  awk '/"(GET|HEAD) / { count++ } END { print count + 0 }' requests.log
}

# Start every test in an empty cache, leaving other fixture paths alone.
rm -rf -- "$cache" "$CPKT_DEPENDENCY_CACHE" "$XDG_CACHE_HOME"
run
cmp origin/lua.tar.gz "$entry/lua.tar.gz"
[[ $(requests) == 1 && ! -e "$CPKT_DEPENDENCY_CACHE" && ! -e "$XDG_CACHE_HOME" ]]
run -Dverify=ON
run
run -Dname=renamed.tar.gz
cmp "$entry/lua.tar.gz" "$entry/renamed.tar.gz"
[[ $(requests) == 1 ]]

# Discovery rejects corrupt, missing and redirected entries without repair.
printf 'corrupt\n' > "$entry/lua.tar.gz"
if run -Dverify=ON > error.log 2>&1; then exit 1; fi
grep -q 'SHA-256 mismatch' error.log
if run -Dverify=ON -Dname=missing.tar.gz > error.log 2>&1; then exit 1; fi
grep -q 'Missing pinned archive' error.log
ln -s "$entry/renamed.tar.gz" "$entry/redirected.tar.gz"
if run -Dverify=ON -Dname=redirected.tar.gz > error.log 2>&1; then exit 1; fi
grep -q 'must not be redirected' error.log
[[ $(requests) == 1 ]]

rm -- "$entry/renamed.tar.gz" "$entry/redirected.tar.gz"
run
cmp origin/lua.tar.gz "$entry/lua.tar.gz"
source_cache="$cache/archives/sha256/$bad_digest"
if run "-Ddigest=$bad_digest" > error.log 2>&1; then exit 1; fi
grep -q 'SHA-256 mismatch' error.log
[[ -z $(ls -A "$source_cache") && $(requests) == 3 ]]

run -DCPKT_DEPENDENCY_CACHE:PATH=
cmp origin/lua.tar.gz "$CPKT_DEPENDENCY_CACHE/archives/sha256/$digest/lua.tar.gz"
unset CPKT_DEPENDENCY_CACHE
run -DCPKT_DEPENDENCY_CACHE:PATH=
cmp origin/lua.tar.gz "$XDG_CACHE_HOME/cpkt/deps/archives/sha256/$digest/lua.tar.gz"
[[ $(requests) == 5 ]]
