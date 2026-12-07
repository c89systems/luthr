#!/usr/bin/env bash
set -euo pipefail

make=$1
requested=$2
config=$3
jobs=$4
lifecycle=$5
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."

fail() { printf 'luthr install: %s\n' "$*" >&2; exit 1; }

machine=$(uname -m)
case "$(uname -s):$machine" in
    Linux:x86_64|Linux:aarch64|Linux:arm64|Linux:armv7l|Linux:armv8l)
        case "$machine" in
            arm64) arch=aarch64 ;;
            armv*l) arch=armhf ;;
            *) arch=$machine ;;
        esac
        word_bits=$(getconf LONG_BIT)
        if [[ "$arch" == aarch64 && "$word_bits" == 32 ]]; then arch=armhf; fi
        if [[ $(getconf GNU_LIBC_VERSION 2>/dev/null || true) == glibc\ * ]]; then
            libc=gnu
        elif [[ $(ldd --version 2>&1 || true) == *musl* ]]; then
            libc=musl
        else
            fail 'could not identify the host Linux libc'
        fi
        if [[ "$arch" == armhf ]]; then
            case "$libc" in
                gnu) loader=ld-linux-armhf.so.3 ;;
                musl) loader=ld-musl-armhf.so.1 ;;
            esac
            [[ -f "/lib/$loader" ]] || fail 'the ARM host requires the hard-float ABI'
        elif [[ "$word_bits" != 64 ]]; then
            fail "$arch requires a 64-bit userspace"
        fi
        target=$arch-linux-$libc
        toolchain=$PWD/cmake/toolchains/bootlin.cmake ;;
    Darwin:arm64)
        target=arm64-apple-darwin
        toolchain=$PWD/cmake/toolchains/darwin.cmake ;;
    *) fail "$(uname -s) $machine has no Luthr runtime backend" ;;
esac

case "$requested" in
    auto|native|"$target") ;;
    *) fail "TARGET=$requested cannot run on $target. Use make stage-install for a cross-target SDK." ;;
esac

if [[ -z ${PREFIX:-} ]]; then
    if (( EUID == 0 )); then PREFIX=/usr/local
    else PREFIX=${HOME:?set HOME or PREFIX}/.local
    fi
fi
[[ "$PREFIX" == /* ]] || fail 'PREFIX must be an absolute path'
[[ -z ${DESTDIR:-} || "$DESTDIR" == /* ]] || fail 'DESTDIR must be an absolute path'

for name in BINDIR LIBDIR INCLUDEDIR DATADIR; do
    if [[ ${!name} == /* ]]; then
        base=${PREFIX%/}/
        [[ ${!name} == "$base"* ]] || fail "$name must be inside PREFIX to keep the SDK relocatable"
        printf -v "$name" '%s' "${!name#"$base"}"
    fi
done

# The product-only configuration uses its own build state, including when
# its install directories match those of the normal test build.
build_dir=$PWD/build/local-install/$target/$config
compiler_args=()
select_native() {
    local compiler
    compiler=$(command -v "${CC:-cc}") || fail 'a native C compiler is required for this host'
    toolchain=$PWD/cmake/toolchains/native-linux.cmake
    build_dir=$PWD/build/local-install/$target/native-$config
    compiler_args=(LUTHR_NATIVE_COMPILER="$compiler")
    printf 'Luthr local install uses native %s for %s\n' "$compiler" "$target"
}

# An explicit native install prefers a usable pin. Loader presence alone
# does not establish that the compiler can run against the host libc.
if [[ "$requested" == native && "$target" == *-linux-* ]]; then
    status=missing
    resolver=$lifecycle/cpkt-toolchains.sh
    if [[ -x "$resolver" ]]; then
        description=$("$resolver" discover "$target")
        status=$(sed -n 's/^status=//p' <<<"$description")
    fi
    case "$status" in
        ready)
            pinned_compiler=$(sed -n 's/^cc=//p' <<<"$description")
            [[ -x "$pinned_compiler" ]] || fail "toolchain discovery did not report a compiler for $target"
            if ! diagnostic=$("$pinned_compiler" -E -x c - </dev/null 2>&1); then
                printf '%s\n' "$diagnostic" >&2
                select_native
            fi ;;
        missing) select_native ;;
        *) fail "unexpected toolchain discovery result for $target: $status" ;;
    esac
fi
build_product() {
    "$make" configure TARGET="$target" CONFIG="$config" BUILD_DIR="$build_dir" \
        TOOLCHAIN="$toolchain" BUILD_TESTING=OFF TEST_RUNNER= \
        BINDIR="$BINDIR" LIBDIR="$LIBDIR" INCLUDEDIR="$INCLUDEDIR" DATADIR="$DATADIR" \
        "${compiler_args[@]}" &&
        cmake --build "$build_dir" --parallel "$jobs" --target luthr luthrc
}

check_host_runtime() {
    # Shipped binaries use the host ELF interpreter. Their build RPATH
    # locates the SDK library and does not include the compiler's sysroot.
    env -u LD_LIBRARY_PATH -u LD_PRELOAD -u LD_AUDIT LD_BIND_NOW=1 "$build_dir/luthr" -E -v &&
        env -u LD_LIBRARY_PATH -u LD_PRELOAD -u LD_AUDIT LD_BIND_NOW=1 "$build_dir/luthrc" -v
}

build_product
if [[ "$target" == *-linux-* ]] && ! diagnostic=$(check_host_runtime 2>&1); then
    printf '%s\n' "$diagnostic" >&2
    if [[ "$requested" != native ]]; then
        fail 'the SDK cannot run against the host libc. Try make install TARGET=native or use a compatible host libc.'
    fi
    if (( ${#compiler_args[@]} != 0 )); then
        fail 'the native build cannot run against the host libc'
    fi
    select_native
    build_product
    check_host_runtime || fail 'the native build cannot run against the host libc'
fi

printf 'Installing %s SDK under %s%s\n' "$target" "${DESTDIR:-}" "$PREFIX"
cmake --install "$build_dir" --prefix "$PREFIX"
