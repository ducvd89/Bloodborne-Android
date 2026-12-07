#!/usr/bin/env bash
# One-time (and re-runnable) setup of a macOS build host, Apple Silicon or Intel:
#   bash tools/android/macos/setup.sh
# Installs with Homebrew: bash, JDK 17, cmake, ninja, pkgconf, glslang, ripgrep, coreutils and the header-only
# libraries (Boost 1.92, robin-map); Pillow for python3; the Android SDK pieces the scripts expect
# (NDK 29.0.14206865, build-tools 35.0.0, platform 35) into .local-deps/android/sdk; and the sources the build
# needs but does not fetch itself (magic_enum 0.9.7, VulkanMemoryAllocator, ps4-pkg-tools) into .local-deps/src.
# Then: bash tools/android/macos/build.sh
set -euo pipefail
cd -- "$(dirname -- "$0")/../../.."
root=$PWD
command -v brew >/dev/null || { echo "Homebrew is needed: https://brew.sh" >&2; exit 1; }
xcode-select -p >/dev/null 2>&1 || { echo "Xcode command line tools are needed: xcode-select --install" >&2; exit 1; }

echo "== Homebrew packages"
brew install -q bash openjdk@17 cmake ninja pkgconf glslang ripgrep coreutils boost robin-map
source tools/android/macos/env.sh

echo "== Pillow (the python3 on PATH after env.sh: Homebrew's when it has one)"
python3 -c 'import PIL' 2>/dev/null || brew install -q pillow || python3 -m pip install -q --user pillow
python3 -c 'import PIL' || { echo "No Pillow for $(command -v python3)" >&2; exit 1; }

echo "== Android SDK in $BB_ANDROID_SDK"
sdkmanager=$(command -v sdkmanager || true)
if [[ -z $sdkmanager ]]; then
    brew install -q --cask android-commandlinetools
    sdkmanager=$(command -v sdkmanager)
fi
mkdir -p "$BB_ANDROID_SDK"
yes | "$sdkmanager" --sdk_root="$BB_ANDROID_SDK" --licenses >/dev/null 2>&1 || true
need=()
[[ -d $BB_ANDROID_SDK/ndk/29.0.14206865 ]] || need+=("ndk;29.0.14206865")
[[ -d $BB_ANDROID_SDK/build-tools/35.0.0 ]] || need+=("build-tools;35.0.0")
[[ -f $BB_ANDROID_SDK/platforms/android-35/android.jar ]] || need+=("platforms;android-35")
[[ -d $BB_ANDROID_SDK/platform-tools ]] || need+=("platform-tools")
(( ${#need[@]} == 0 )) || "$sdkmanager" --sdk_root="$BB_ANDROID_SDK" "${need[@]}" | grep -v '^\[' || true

echo "== Header-only packages in .local-deps/root/usr (build_bionic.sh BB_ARM64_HEADERS)"
# Linked from Homebrew, and only these: the build's CMAKE_FIND_ROOT_PATH must not see the rest of Homebrew.
brew_prefix=$(brew --prefix)
headers=$root/.local-deps/root/usr
mkdir -p "$headers/include" "$headers/share/cmake" "$headers/lib/cmake"
boost_version=$(brew list --versions boost | awk '{print $2}' | sed 's/_.*//')
[[ $boost_version == 1.92.0 ]] || echo "warning: Homebrew has Boost $boost_version, build_bionic.sh expects 1.92.0" >&2
ln -sfn "$brew_prefix/opt/robin-map/include/tsl" "$headers/include/tsl"
ln -sfn "$brew_prefix/opt/robin-map/share/cmake/tsl-robin-map" "$headers/share/cmake/tsl-robin-map"
ln -sfn "$brew_prefix/opt/boost/include/boost" "$headers/include/boost"
for d in "Boost-$boost_version" "boost_headers-$boost_version"; do
    ln -sfn "$brew_prefix/opt/boost/lib/cmake/$d" "$headers/lib/cmake/$d"
done
src=$root/.local-deps/src
mkdir -p "$src"
# magic_enum 0.9.7 (Debian trixie's): Homebrew's 0.10 rejects gpu/'s enum_name(PM4ItOpcode) at compile time.
if [[ ! -f $headers/share/cmake/magic_enum/magic_enumConfigVersion.cmake ]] \
    || ! grep -q '"0.9.7"' "$headers/share/cmake/magic_enum/magic_enumConfigVersion.cmake"; then
    rm -rf "$headers/include/magic_enum" "$headers/share/cmake/magic_enum"
    [[ -d $src/magic_enum ]] || git -c advice.detachedHead=false clone -q --depth 1 --branch v0.9.7 \
        https://github.com/Neargye/magic_enum.git "$src/magic_enum"
    cmake -S "$src/magic_enum" -B "$src/magic_enum/build" -DCMAKE_INSTALL_PREFIX="$headers" \
        -DMAGIC_ENUM_OPT_BUILD_EXAMPLES=OFF -DMAGIC_ENUM_OPT_BUILD_TESTS=OFF >/dev/null
    cmake --install "$src/magic_enum/build" >/dev/null
fi
if [[ ! -d $headers/share/cmake/VulkanMemoryAllocator ]]; then
    [[ -d $src/VulkanMemoryAllocator ]] || git -c advice.detachedHead=false clone -q --depth 1 --branch v3.3.0 \
        https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git "$src/VulkanMemoryAllocator"
    cmake -S "$src/VulkanMemoryAllocator" -B "$src/VulkanMemoryAllocator/build" -DCMAKE_INSTALL_PREFIX="$headers" >/dev/null
    cmake --install "$src/VulkanMemoryAllocator/build" >/dev/null
fi

echo "== ps4-pkg-tools source (build_pkg_tool.sh)"
if [[ ! -f $src/ps4-pkg-tools/externals/cryptopp/cryptlib.h ]]; then
    [[ -d $src/ps4-pkg-tools/.git ]] || git clone -q https://github.com/xXJSONDeruloXx/ps4-pkg-tools.git "$src/ps4-pkg-tools"
    git -C "$src/ps4-pkg-tools" -c advice.detachedHead=false checkout -q 45baeda
    git -C "$src/ps4-pkg-tools" submodule update --init --recursive -q
fi

echo "== Submodules"
git submodule update --init --recursive -q

echo "Done. Build with: bash tools/android/macos/build.sh"
