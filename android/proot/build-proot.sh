#!/usr/bin/env bash
# Builds PRoot (Termux's fork, which handles Android's seccomp filter and
# app restrictions) with the Android NDK, and installs it into the app as
#
#   app/src/main/jniLibs/<abi>/libproot.so          the proot executable
#   app/src/main/jniLibs/<abi>/libproot-loader.so   its loader
#
# They are executables named lib*.so so the package manager extracts them to
# nativeLibraryDir, the only place an app targeting API 29+ may exec from.
# talloc is linked statically, so they depend on nothing but the system libc.
#
# Usage: build-proot.sh [abi ...]     (default: arm64-v8a; also x86_64)
#        build-proot.sh --host OUTDIR  a native build for Linux tests
#                                      (needs libtalloc-dev), into OUTDIR
#   ANDROID_NDK_HOME  NDK to use (default: $ANDROID_NDK_LATEST_HOME, as on GitHub runners)
#   S2Q_PROOT_WORK    scratch directory (default: a temporary one)
#
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

PROOT_TAG=v5.1.107.104
PROOT_COMMIT=c0b2d098469a64a88c0a7e240b1a1dc252988cdb
TALLOC_VERSION=2.4.2
TALLOC_URL=http://archive.ubuntu.com/ubuntu/pool/main/t/talloc/talloc_${TALLOC_VERSION}.orig.tar.gz
TALLOC_SHA256=85ecf9e465e20f98f9950a52e9a411e14320bc555fa257d87697b7e7a9b1d8a6
API=32   # minSdk

here=$(cd "$(dirname "$0")" && pwd)
jnilibs="$here/../app/src/main/jniLibs"
host_out=""
if [ "${1:-}" = "--host" ]; then
    host_out=${2:?--host needs an output directory}
    shift 2
fi
ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_LATEST_HOME:-}}
if [ -z "$host_out" ]; then
    [ -n "$ndk" ] && [ -d "$ndk" ] || { echo "set ANDROID_NDK_HOME to an Android NDK" >&2; exit 1; }
fi
# proot's build calls awk with gawk's strtonum() (Debian/Ubuntu: apt install gawk)
awk 'BEGIN { exit !(strtonum("0x10") == 16) }' 2>/dev/null \
    || { echo "proot's build needs awk to be gawk" >&2; exit 1; }
tc="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin"
work=${S2Q_PROOT_WORK:-$(mktemp -d)}
mkdir -p "$work"
abis=("$@")
[ ${#abis[@]} -gt 0 ] || abis=(arm64-v8a)

# ------------------------------------------------------------------ sources
if [ ! -d "$work/proot/.git" ]; then
    git clone -q --depth 1 --branch "$PROOT_TAG" https://github.com/termux/proot.git "$work/proot"
fi
actual=$(git -C "$work/proot" rev-parse HEAD)
[ "$actual" = "$PROOT_COMMIT" ] || { echo "proot $PROOT_TAG is $actual, expected $PROOT_COMMIT" >&2; exit 1; }

build_host() {
    local b="$work/build-host"
    rm -rf "$b" && mkdir -p "$b/proot"
    git -C "$work/proot" archive --format=tar HEAD | tar -x -C "$b/proot"
    CPPFLAGS="-DVERSION=\\\"${PROOT_TAG#v}-steam2quest\\\"" \
    make -C "$b/proot/src" -j"$(nproc)" proot > "$b/proot-make.log" 2>&1 || { tail -40 "$b/proot-make.log"; exit 1; }
    mkdir -p "$host_out"
    cp "$b/proot/src/proot" "$host_out/proot"
    cp "$b/proot/src/loader/loader" "$host_out/loader"
    echo "== host: built $host_out/proot and $host_out/loader"
}
if [ -n "$host_out" ]; then
    build_host
    exit 0
fi

if [ ! -f "$work/talloc.tar.gz" ]; then
    curl -fsSL --retry 3 -o "$work/talloc.tar.gz.part" "$TALLOC_URL"
    mv "$work/talloc.tar.gz.part" "$work/talloc.tar.gz"
fi
echo "$TALLOC_SHA256  $work/talloc.tar.gz" | sha256sum -c --quiet

# Answers for talloc's waf configure, which can't run test programs when
# cross-compiling (the same answers Termux uses).
cross_answers() {
    cat <<'EOF'
Checking uname sysname type: "Linux"
Checking uname machine type: "dontcare"
Checking uname release type: "dontcare"
Checking uname version type: "dontcare"
Checking simple C program: OK
building library support: OK
Checking for large file support: OK
Checking for -D_FILE_OFFSET_BITS=64: OK
Checking for WORDS_BIGENDIAN: OK
Checking for C99 vsnprintf: OK
Checking for HAVE_SECURE_MKSTEMP: OK
rpath library support: OK
-Wl,--version-script support: FAIL
Checking correct behavior of strtoll: OK
Checking correct behavior of strptime: OK
Checking for HAVE_IFACE_GETIFADDRS: OK
Checking for HAVE_IFACE_IFCONF: OK
Checking for HAVE_IFACE_IFREQ: OK
Checking getconf LFS_CFLAGS: OK
Checking for large file support without additional flags: OK
Checking for working strptime: OK
Checking for HAVE_SHARED_MMAP: OK
Checking for HAVE_MREMAP: OK
Checking for HAVE_INCOHERENT_MMAP: OK
Checking getconf large file support flags work: OK
EOF
}

# Fixes for building with bionic's headers, which (unlike glibc's) don't pull
# in <string.h> indirectly; recent clang makes implicit declarations errors.
patch_proot() {
    local f="$1/src/extension/ashmem_memfd/ashmem_memfd.c"
    if [ -f "$f" ] && ! grep -q '#include <string.h>' "$f"; then
        sed -i '0,/^#include/s//#include <string.h>\n#include/' "$f"
    fi
}

build_abi() {
    local abi=$1 triple
    case "$abi" in
        arm64-v8a) triple=aarch64-linux-android ;;
        x86_64) triple=x86_64-linux-android ;;
        *) echo "unsupported ABI $abi" >&2; exit 1 ;;
    esac
    local cc="$tc/${triple}${API}-clang"
    local b="$work/build-$abi"
    rm -rf "$b" && mkdir -p "$b"
    echo "== $abi: talloc $TALLOC_VERSION"
    tar -xzf "$work/talloc.tar.gz" -C "$b"
    (
        cd "$b/talloc-$TALLOC_VERSION"
        cross_answers > cross-answers.txt
        CC="$cc" AR="$tc/llvm-ar" ./configure --prefix="$b/sysroot" --disable-rpath --disable-python \
            --cross-compile --cross-answers=cross-answers.txt > ../talloc-configure.log 2>&1 \
            || { tail -30 ../talloc-configure.log; exit 1; }
        make -j"$(nproc)" > ../talloc-make.log 2>&1 || { tail -30 ../talloc-make.log; exit 1; }
        mkdir -p "$b/sysroot/lib" "$b/sysroot/include"
        obj=$(ls bin/default/talloc.c.*.o | head -n1)
        "$tc/llvm-ar" rcs "$b/sysroot/lib/libtalloc.a" "$obj"
        cp talloc.h "$b/sysroot/include/"
    )

    echo "== $abi: proot $PROOT_TAG"
    mkdir -p "$b/proot"
    git -C "$work/proot" archive --format=tar HEAD | tar -x -C "$b/proot"
    patch_proot "$b/proot"
    # The makefile appends to CPPFLAGS/LDFLAGS with +=, so pass them through
    # the environment: on the command line they would replace its values.
    CPPFLAGS="-I$b/sysroot/include -DARG_MAX=131072 -DVERSION=\\\"${PROOT_TAG#v}-steam2quest\\\"" \
    LDFLAGS="-L$b/sysroot/lib -Wl,-z,max-page-size=16384" \
    make -C "$b/proot/src" -j"$(nproc)" proot \
        CC="$cc" LD="$cc" STRIP="$tc/llvm-strip" OBJCOPY="$tc/llvm-objcopy" OBJDUMP="$tc/llvm-objdump" \
        > "$b/proot-make.log" 2>&1 || { tail -40 "$b/proot-make.log"; exit 1; }

    mkdir -p "$jnilibs/$abi"
    "$tc/llvm-strip" -o "$jnilibs/$abi/libproot.so" "$b/proot/src/proot"
    "$tc/llvm-strip" -o "$jnilibs/$abi/libproot-loader.so" "$b/proot/src/loader/loader"
    chmod 755 "$jnilibs/$abi"/libproot*.so
    echo "== $abi: installed"
    "$tc/llvm-readelf" -h -d "$jnilibs/$abi/libproot.so" | grep -E 'Type:|Machine:|NEEDED'
    "$tc/llvm-readelf" -h "$jnilibs/$abi/libproot-loader.so" | grep -E 'Type:|Machine:'
}

for abi in "${abis[@]}"; do build_abi "$abi"; done
