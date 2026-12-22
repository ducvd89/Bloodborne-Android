#!/usr/bin/env bash
# Builds and runs shader translator v2's host tools on the build machine (no GPU, no game run),
# with SPIRV-Tools' validator. Needs clang++, boost, fmt, magic_enum, spirv-tools, zlib (Homebrew
# or system packages; extra include directories in BB_HOST_INCLUDES, space separated).
#   run_v2_host.sh test                 tests/test_gcn_spirv.cpp
#   run_v2_host.sh check <dir>...       tools/spirv_check.cpp over the shader programs in the
#                                       files of each directory (the game folder, read only)
# Objects go to out/shader-host (BB_HOST_OUT).
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
out=${BB_HOST_OUT:-$root/out/shader-host}
jobs=${BB_HOST_JOBS:-4}
prefix=${BB_HOST_PREFIX:-$(brew --prefix 2>/dev/null || echo /usr)}
sirit=$root/gpu/third_party/sirit
flags=(-std=c++23 -O2 -DBB_HAVE_SPIRV_TOOLS=1 -Wno-deprecated-declarations
    -I"$root/gpu/shader/v2_compat" -I"$root/gpu" -I"$root/gpu/shim" -I"$root/gpu/shadps4"
    -I"$root/gpu/third_party/gcn/include" -I"$sirit/include" -I"$sirit/src"
    -I"$sirit/externals/SPIRV-Headers/include" -isystem "$prefix/include")
for dir in ${BB_HOST_INCLUDES:-}; do flags+=(-isystem "$dir"); done
mkdir -p "$out"
compile() { # <object name> <source> [flags...]
    local object=$out/$1.o source=$2; shift 2
    [[ $object -nt $source ]] || clang++ "${flags[@]}" "$@" -c "$source" -o "$object"
}

sources=("$root"/tools/shader_scan/host/stubs.cpp "$root"/gpu/shader/v2/*.cpp "$root"/gpu/shader/v2/*/*.cpp "$root"/gpu/shader/v2_compat/shim/*.cpp "$sirit"/src/*.cpp
    "$sirit"/src/instructions/*.cpp)
case ${1:-test} in
test)
    sources+=("$root/tests/test_gcn_spirv.cpp"
        "$root/gpu/shadps4/video_core/renderer_vulkan/vk_shader_v2_shadow.cpp")
    program=$out/gcn-spirv-test ;;
check)
    shift
    sources+=("$root/tools/spirv_check.cpp" "$root"/tools/shader_scan/render/*.cpp)
    flags+=(-I"$root/tools/shader_scan" -I"$root/tools/shader_scan/host")
    program=$out/spirv-check ;;
*) echo "usage: $0 test | check <dir>..." >&2; exit 2 ;;
esac

objects=()
pids=()
for source in "${sources[@]}"; do
    name=${source#"$root/"}; name=${name//\//_}
    compile "$name" "$source" & pids+=($!)
    objects+=("$out/$name.o")
    if (( ${#pids[@]} >= jobs )); then wait "${pids[0]}"; pids=("${pids[@]:1}"); fi
done
for pid in ${pids[@]+"${pids[@]}"}; do wait "$pid"; done
weak=()
if [[ $(uname) == Darwin ]]; then
    # inject.cpp's weak references to the runtime's mod list: null here, as on ELF.
    for name in count root enabled usable locked folder; do weak+=("-Wl,-U,_runtime_mods_$name"); done
fi
clang++ "${objects[@]}" ${weak[@]+"${weak[@]}"} -L"$prefix/lib" -lSPIRV-Tools-shared -lfmt -lz -o "$program"
if [[ $program == */spirv-check ]]; then
    "$program" "$@"
else
    "$program"
fi
