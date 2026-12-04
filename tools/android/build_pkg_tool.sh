#!/usr/bin/env bash
# ps4-pkg-tool (github.com/xXJSONDeruloXx/ps4-pkg-tools at 45baeda: shadPS4's PKG/PFS code, GPL-2.0),
# the CLI that unpacks PS4 fake PKGs for the app's mod installer (PkgInstaller in the frontend; before: mods_android.py install-pkg).
# Built out of tree from the (read-only) source:
#   android -> out/bionic/bin/ps4-pkg-tool    (NDK, API 30, static libc++/zlib/cryptopp: NEEDED only Bionic's
#            libc/libm/libdl; build_release_runtime.py bundles it, the app's PKG installs run it from
#            files/bbport/bionic/bin/; build_bionic.sh builds it)
#   host  -> out/host/pkg-tool/ps4-pkg-tool   (tests/test_mods_android.py, tests/android-mods)
# (The Rebuild Tool's own copy for Linux and Windows is built by the tool repository: tools/recomp/shared/pkg-tool/build_pkg_tool.sh.)
# Usage: tools/android/build_pkg_tool.sh [android|host|all]   (default: all)
# Our patches (tools/android/pkg-tool-patches: byte progress, 64-bit offsets for multi-GB PKGs) are
# applied to a copy of the source in out/pkg-tool-src; the original is never touched.
# Source: $BB_PKG_TOOL_SRC, else .local-deps/src/ps4-pkg-tools (here or in the main checkout).
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
. tools/android/host.sh
root=$PWD
which=${1:-all}
jobs=${BB_JOBS:-$(host_jobs)}
src=${BB_PKG_TOOL_SRC:-}
if [[ -z $src ]]; then
    common=$(cd -- "$(git rev-parse --git-common-dir)/.." && pwd)
    for candidate in "$root/.local-deps/src/ps4-pkg-tools" "$common/.local-deps/src/ps4-pkg-tools"; do
        [[ -f $candidate/CMakeLists.txt ]] && { src=$candidate; break; }
    done
fi
[[ -f $src/CMakeLists.txt && -f $src/externals/cryptopp/cryptlib.h ]] \
    || { echo "No ps4-pkg-tools source (set BB_PKG_TOOL_SRC): ${src:-.local-deps/src/ps4-pkg-tools}" >&2; exit 1; }
# The patched copy: src/ and CMakeLists.txt copied (the patches change them; 0000-system-zlib.patch is the Rebuild
# Tool's, tools/recomp/shared/pkg-tool/patches), everything else (the big vendored externals) linked.
copy=$root/out/pkg-tool-src
rm -rf "$copy"
mkdir -p "$copy"
for entry in "$src"/*; do
    [[ ${entry##*/} == src || ${entry##*/} == CMakeLists.txt ]] || ln -s "$entry" "$copy/${entry##*/}"
done
cp -a "$src/src" "$copy/src"; cp -a "$src/CMakeLists.txt" "$copy/CMakeLists.txt"
for patch in "$root"/tools/android/pkg-tool-patches/*.patch; do
    patch -d "$copy" -p1 -s < "$patch" || { echo "Patch failed: $patch" >&2; exit 1; }
done
src=$copy
# The tool prints "Progress: N / M files" with plain "\n": linked into a pipe, stdout would be
# block-buffered and the app would see nothing until the end. This object (linked into the
# executable, run before main) makes stdout line-buffered.
shim() {   # <build dir> <compiler command...> -> prints the object path
    local dir=$1; shift
    mkdir -p "$dir"
    cat > "$dir/linebuf.c" <<'C'
#include <stdio.h>
__attribute__((constructor)) static void bb_line_buffered_stdout(void) { setvbuf(stdout, NULL, _IOLBF, 0); }
C
    "$@" -O2 -c "$dir/linebuf.c" -o "$dir/linebuf.o"
    echo "$dir/linebuf.o"
}

# Android (Bionic): the NDK toolchain as build_bionic.sh, libc++ linked statically (a standalone tool,
# no libc++_shared.so beside it), the NDK's own libz.a, the vendored cryptopp.
build_android() {
    local ndk=${BB_NDK:-$root/.local-deps/android/sdk/ndk/29.0.14206865} api=${BB_ANDROID_API:-30}
    local llvm=$(ndk_llvm "$ndk")
    [[ -f $ndk/build/cmake/android.toolchain.cmake ]] || { echo "No NDK: $ndk (tools/android/build_bionic_deps.sh)" >&2; exit 1; }
    local out=$root/out/bionic/bin build=$root/out/bionic/pkg-tool-build
    local object; object=$(shim "$build" "$llvm/bin/aarch64-linux-android$api-clang")
    # pkg.cpp includes zlib by an absolute host path (the host build uses the host's header): the NDK's own.
    sed_inplace 's|</usr/include/zlib.h>|<zlib.h>|' "$src/src/core/file_format/pkg.cpp"
    local zlib=$llvm/sysroot/usr/lib/aarch64-linux-android/libz.a
    [[ -f $zlib ]] || { echo "No libz.a in the NDK: $zlib" >&2; exit 1; }
    run cmake -S "$src" -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-$api -DANDROID_STL=c++_static \
        -DCMAKE_BUILD_TYPE=Release -DBUILD_PKG_QT_GUI=OFF -DCRYPTOPP_BUILD_TESTING=OFF \
        -DZLIB_LIBRARY="$zlib" -DZLIB_INCLUDE_DIR="$llvm/sysroot/usr/include" \
        "-DCMAKE_EXE_LINKER_FLAGS=-Wl,-z,max-page-size=16384 $object" \
        >"$build/cmake.log" 2>&1 || { tail -30 "$build/cmake.log" >&2; exit 1; }
    run ninja -C "$build" -j "$jobs" ps4-pkg-tool >"$build/build.log" 2>&1 || { tail -40 "$build/build.log" >&2; exit 1; }
    mkdir -p "$out"
    cp "$build/ps4-pkg-tool" "$out/ps4-pkg-tool"
    "$llvm/bin/llvm-strip" --strip-all "$out/ps4-pkg-tool"
    echo "Built $out/ps4-pkg-tool (Android arm64)"
}

build_host() {
    local out=$root/out/host/pkg-tool build=$root/out/host/pkg-tool-build
    local object; object=$(shim "$build" cc)
    run cmake -S "$src" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_PKG_QT_GUI=OFF \
        -DCRYPTOPP_BUILD_TESTING=OFF "-DCMAKE_EXE_LINKER_FLAGS=$object" \
        >"$build/cmake.log" 2>&1 || { tail -30 "$build/cmake.log" >&2; exit 1; }
    run ninja -C "$build" -j "$jobs" ps4-pkg-tool >"$build/build.log" 2>&1 || { tail -40 "$build/build.log" >&2; exit 1; }
    mkdir -p "$out"
    cp "$build/ps4-pkg-tool" "$out/ps4-pkg-tool"
    echo "Built $out/ps4-pkg-tool (host)"
}

case $which in
    android) build_android ;;
    host) build_host ;;
    all) build_android; build_host ;;
    *) echo 'usage: build_pkg_tool.sh [android|host|all]' >&2; exit 2 ;;
esac
