#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

sdk=$1 target=$2 version=$3 inspect=$4 nm=$5 exports=$6
checkout=$7 toolchain=$8 sysroot=$9
bindir=${10} libdir=${11} includedir=${12} docdir=${13} cli_rpath=${14}
interpreter="$bindir/luthr" compiler="$bindir/luthrc" static="$libdir/libluthr.a"
pkgconfig="$libdir/pkgconfig/luthr.pc" config="$libdir/cmake/luthr"
root=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
cd "$sdk"

fail() { printf 'SDK %s: %s\n' "$target" "$*" >&2; exit 1; }
for path in "$interpreter" "$compiler"; do
  [[ -f "$path" && -x "$path" ]] || fail "missing executable $path"
done
for path in "$static" "$config/luthrConfig.cmake" "$config/luthrConfigVersion.cmake" \
  "$pkgconfig" "$includedir/lua.h" "$includedir/lauxlib.h" "$includedir/lualib.h" \
  "$includedir/luaconf.h" "$includedir/lua.hpp" "$includedir/luthr/lua.h" \
  "$includedir/luthr/lua_runtime.h" "$includedir/luthr/tasks.h" \
  "$docdir/README.md" "$docdir/LICENSE" "$docdir/NOTICES"; do
  [[ -s "$path" ]] || fail "missing $path"
done
cmp -s "$root/NOTICES" "$docdir/NOTICES" || fail 'upstream notices differ from the source'
grep -Fxq "Version: $version" "$pkgconfig" || fail "pkg-config version mismatch"
grep -Fxq "target=$target" "$pkgconfig" || fail "pkg-config target mismatch"

if [[ "$target" == arm64-apple-darwin ]]; then
  shared="$libdir/libluthr.$version.dylib"
  abi=libluthr.0.dylib
  system=Darwin
  [[ "$libdir/libluthr.dylib" -ef "$shared" && "$libdir/$abi" -ef "$shared" ]] ||
    fail "invalid dylib links"
  for image in "$interpreter" "$compiler" "$static" "$shared"; do
    "$inspect" -hv "$image" | awk '
      $1 ~ /^MH_MAGIC/ { seen++; if ($2 != "ARM64") exit 1 }
      END { if (!seen) exit 1 }
    ' || fail "wrong Mach-O architecture in $image"
  done
  "$inspect" -D "$shared" | grep -Fx "@rpath/$abi" >/dev/null || fail "wrong dylib identity"
  "$inspect" -L "$interpreter" | awk -v abi="@rpath/$abi" '$1 == abi { found=1 } END { exit !found }' ||
    fail "interpreter is missing its dylib dependency"
  for image in "$interpreter" "$compiler" "$shared"; do
    "$inspect" -L "$image" | awk 'NR > 1 && $1 !~ /^(@rpath\/libluthr[.]0[.]dylib|\/usr\/lib\/|\/System\/Library\/)/ { exit 1 }' ||
      fail "unrelocatable dylib dependency in $image"
    "$inspect" -l "$image" | awk '
      $1 == "minos" { floor++; if ($2 != "15.0") exit 1 }
      $1 == "cmd" { rpath = $2 == "LC_RPATH" }
      rpath && $1 == "path" && $2 !~ /^@(loader_path|executable_path)(\/|$)/ { exit 1 }
      END { if (!floor) exit 1 }
    ' || fail "wrong deployment floor or runtime path in $image"
  done
else
  shared="$libdir/libluthr.so.$version"
  abi=libluthr.so.0
  system=Linux
  case "$target" in
    x86_64-*) machine='Advanced Micro Devices X86-64'; class=ELF64; glibc=lib64/ld-linux-x86-64.so.2 ;;
    aarch64-*) machine=AArch64; class=ELF64; glibc=lib/ld-linux-aarch64.so.1 ;;
    armhf-*) machine=ARM; class=ELF32; glibc=lib/ld-linux-armhf.so.3 ;;
  esac
  loader=$glibc
  [[ "$target" != *-musl ]] || loader="lib/ld-musl-${target%%-*}.so.1"
  [[ "$libdir/libluthr.so" -ef "$shared" && "$libdir/$abi" -ef "$shared" ]] ||
    fail "invalid shared library links"
  for image in "$interpreter" "$compiler" "$static" "$shared"; do
    "$inspect" -h "$image" | awk -v machine="$machine" -v class="$class" '
      /Class:/ { seen++; if ($2 != class) exit 1 }
      /Machine:/ { sub(/^.*Machine:[[:space:]]*/, ""); if ($0 != machine) exit 1 }
      END { if (!seen) exit 1 }
    ' || fail "wrong ELF architecture in $image"
  done
  for image in "$interpreter" "$compiler"; do
    "$inspect" -Wl "$image" | grep -F "interpreter: /$loader]" >/dev/null ||
      fail "wrong ELF interpreter in $image"
  done
  if [[ "$target" == armhf-* ]]; then
    for image in "$interpreter" "$compiler" "$shared"; do
      "$inspect" -h "$image" | grep -F 'hard-float ABI' >/dev/null ||
        fail "wrong ARM floating-point ABI in $image"
    done
  fi
  for image in "$interpreter" "$compiler" "$shared"; do
    rpath='$ORIGIN'
    if [[ "$image" == "$interpreter" ]]; then rpath=$cli_rpath; fi
    "$inspect" -d "$image" | awk -v rpath="$rpath" '
      /(RPATH|RUNPATH)/ && !index($0, "[" rpath "]") { exit 1 }
      /NEEDED/ && $0 ~ /\[([^]]*\/|lib(asan|tsan|ubsan|lsan|msan)[.])/ { exit 1 }
    ' || fail "unrelocatable ELF metadata in $image"
  done
  "$inspect" -d "$shared" | grep -E "SONAME.*\[$abi\]" >/dev/null || fail "wrong SONAME"
  "$inspect" -d "$interpreter" | grep -E "NEEDED.*\[$abi\]" >/dev/null ||
    fail "interpreter is missing its shared runtime dependency"
fi
bash "$root/tests/exports.sh" "$nm" "$shared" "$exports" "$system"

for private in "$checkout" "$toolchain" "$sysroot"; do
  [[ -n "$private" ]] || continue
  matches=$(find . -type f -exec grep -aFl -- "$private" {} + || :)
  [[ -z "$matches" ]] || fail "private path in $matches"
done
printf 'Verified %s %s SDK binaries, public exports, and relocation metadata\n' "$target" "$version"
