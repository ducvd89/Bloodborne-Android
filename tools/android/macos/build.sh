#!/usr/bin/env bash
# Build the Android app on macOS (after tools/android/macos/setup.sh):
#   bash tools/android/macos/build.sh [deps|bionic|apk|release|all]   (default: all = deps, bionic, apk)
# deps:    build_bionic_deps.sh, the third-party libraries (once; later runs skip what is built)
# bionic:  build_bionic.sh, the game process, its libraries and tools (out/bionic)
# apk:     build_frontend.sh, a development APK signed with a development key (out/thor/frontend/Bloodborne-Thor.apk);
#          it carries no runtime archive. BB_SKIP_DRIVERS / BB_SKIP_MAKO / BB_SKIP_RECOMP=1 leave those parts out.
# release: build_release_apk.sh, the release APK (out/release). Needs out/eboot.elf, the game icon at
#          game/CUSA03173/sce_sys/icon0.dds and the release key: BB_KEYSTORE and BB_KEYSTORE_PASS_FILE, by default
#          bloodborne-release.keystore and keystore-password.txt in the repository root when they exist.
set -euo pipefail
cd -- "$(dirname -- "$0")/../../.."
[[ $(uname -s) == Darwin ]] || { echo "This is the macOS build; on Linux run the tools/android scripts directly" >&2; exit 1; }
source tools/android/macos/env.sh
[[ -d .local-deps/android/sdk/ndk/29.0.14206865 ]] || { echo "Run bash tools/android/macos/setup.sh first" >&2; exit 1; }
what=${1:-all}
step() { echo "== $*"; bash "$@"; }
case $what in
    deps) step tools/android/build_bionic_deps.sh ;;
    bionic) step tools/android/build_bionic.sh ;;
    apk) step tools/android/build_frontend.sh ;;
    release)
        [[ -z ${BB_KEYSTORE:-} && -f bloodborne-release.keystore ]] && export BB_KEYSTORE=$PWD/bloodborne-release.keystore
        [[ -z ${BB_KEYSTORE_PASS_FILE:-} && -f keystore-password.txt ]] && export BB_KEYSTORE_PASS_FILE=$PWD/keystore-password.txt
        step tools/android/build_release_apk.sh ;;
    all) step tools/android/build_bionic_deps.sh; step tools/android/build_bionic.sh; step tools/android/build_frontend.sh ;;
    *) echo 'usage: build.sh [deps|bionic|apk|release|all]' >&2; exit 2 ;;
esac
