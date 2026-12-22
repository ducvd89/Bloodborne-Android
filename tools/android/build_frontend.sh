#!/usr/bin/env bash
# Build the Bloodborne Android app (Java UI + libbbpresent.so, the frame path of the Bionic game process).
# With BB_RUNTIME_ARCHIVE (build_release_runtime.py) the runtime archive goes inside the APK as an asset.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
. tools/android/host.sh
sdk=${BB_ANDROID_SDK:-"$PWD/.local-deps/android/sdk"}
build_tools="$sdk/build-tools/35.0.0"
android_jar="$sdk/platforms/android-35/android.jar"
local_jdk="$PWD/.local-deps/android/jdk/usr/lib/jvm/java-27-openjdk"
if [[ -x $local_jdk/bin/javac ]]; then
    export JAVA_HOME="$local_jdk" PATH="$local_jdk/bin:$PATH"
fi
out="$PWD/out/thor/frontend"
rm -rf "$out/classes" "$out/dex" "$out/res" "$out/assets" "$out/lib"
mkdir -p "$out/classes" "$out/dex" "$out/res/drawable" "$out/assets"
cp -r tools/android/frontend/res/. "$out/res/"
if [[ -n ${BB_RUNTIME_ARCHIVE:-} ]]; then
    cp "$BB_RUNTIME_ARCHIVE" "$out/assets/runtime.payload"
    cp "${BB_RUNTIME_ARCHIVE%.tar.gz}.sha256" "$out/assets/runtime.sha256"
fi
# Use the user's own Bloodborne icon locally; game art is not committed to this repository.
python3 - "$out" <<'PY'
import os, sys
from pathlib import Path
from PIL import Image
out = Path(sys.argv[1])
icon = Path('game/CUSA03173/sce_sys/icon0.dds')
if os.environ.get('BB_RUNTIME_ARCHIVE') and not icon.exists():
    raise SystemExit('Release build needs the user-owned game icon at game/CUSA03173/sce_sys/icon0.dds')
if icon.exists():
    (out/'res/drawable/icon.xml').unlink(missing_ok=True)
    Image.open(icon).save(out/'res/drawable/icon.png')
PY
# The GPU drivers inside the APK (assets/drivers/, installed by the app's Automatic GPU driver choice:
# AutoDriver.java, BundledDrivers.java) with their licence notices appended to THIRD_PARTY_LICENSES.txt.
# fetch_bundled_drivers.sh downloads and checks the pinned zips (BB_SKIP_DRIVERS=1: a development build
# without them, which uses the phone's own driver when Automatic cannot install one).
drivers=$PWD/.local-deps/android/drivers
if [[ ${BB_SKIP_DRIVERS:-} != 1 ]]; then
    bash tools/android/fetch_bundled_drivers.sh >/dev/null \
        || { echo "The bundled GPU drivers are missing or do not match their sha256: bash tools/android/fetch_bundled_drivers.sh (BB_SKIP_DRIVERS=1 builds without them)" >&2; exit 1; }
    mkdir -p "$out/assets/drivers"
    cp "$drivers"/Turnip_Gen8_V41_patched.zip "$drivers"/PanVK-android-v3.2-universal-2a9358a.zip "$out/assets/drivers/"
    # Our Turnip 26.3.0 zip is not packed (V41 Patched is the Adreno driver); it gives the Mesa license text.
    { cat tools/android/frontend/THIRD_PARTY_LICENSES.txt tools/android/frontend/DRIVERS_NOTICE.txt
      unzip -p "$drivers/Turnip-android-main-26.3.0-35b085c.zip" LICENSE-mesa.txt
      printf '\n--------------------------------------------------------------------------------\nGNU General Public License, version 3 (StevenMXZ/Adreno-Tools-Drivers)\n--------------------------------------------------------------------------------\n\n'
      cat "$drivers/GPL-3.0.txt"
    } > "$out/assets/THIRD_PARTY_LICENSES.txt"
else
    cp tools/android/frontend/THIRD_PARTY_LICENSES.txt "$out/assets/"
fi
# The MAKO-FG model inside the APK (assets/mako-fg/, copied into bbport/mako-fg by MakoModel.java) for
# Bloodframe 2.0's experimental MAKO-FG backend, unchanged, with its licence appended to THIRD_PARTY_LICENSES.txt.
# fetch_mako_model.sh downloads and checks the pinned files (BB_SKIP_MAKO=1: a development build without them;
# MAKO-FG then stays off).
mako=$PWD/.local-deps/android/mako-fg
if [[ ${BB_SKIP_MAKO:-} != 1 ]]; then
    bash tools/android/fetch_mako_model.sh >/dev/null \
        || { echo "The MAKO-FG model files are missing or do not match their sha256: bash tools/android/fetch_mako_model.sh (BB_SKIP_MAKO=1 builds without them)" >&2; exit 1; }
    mkdir -p "$out/assets/mako-fg/model"
    cp "$mako/LICENSE" "$out/assets/mako-fg/"
    cp "$mako"/model/{weights.bin,transport.spv,ops.spv,mixture.spv} "$out/assets/mako-fg/model/"
    { printf '\n--------------------------------------------------------------------------------\nMAKO FG by Eugenio Segala: the MAKO-FG V1.24 model files in assets/mako-fg (unchanged)\nCC BY-NC 4.0, https://creativecommons.org/licenses/by-nc/4.0/ (non-commercial use only)\nSource: https://huggingface.co/eugeniosegala/MAKO-FG\n--------------------------------------------------------------------------------\n\n'
      cat "$mako/LICENSE"
    } >> "$out/assets/THIRD_PARTY_LICENSES.txt"
fi
# The libraries of the Steam sign-in that downloads Lossless.dll (SteamDllDialog.java: JavaSteam and its
# dependencies, ZXing, zstd-jni) and of the Mods menu (ModArchive.java: Commons Compress and xz).
steam_libs=$PWD/.local-deps/android/steam-libs
[[ -f $steam_libs/jars.txt ]] || bash tools/android/fetch_steam_libs.sh
mapfile -t lib_jars < <(sed "s|^|$steam_libs/jars/|" "$steam_libs/jars.txt")
mkdir -p "$out/lib/arm64-v8a" && cp "$steam_libs"/jni/*.so "$out/lib/arm64-v8a/"
# The Rebuild Tool's Android package (fetch_recomp_android.sh, pinned): libbbrecomp.so, the static AArch64 program that builds the game's native code on the
# phone (AotBuildService runs it from the native library folder: it is extracted, extractNativeLibs is true), and its bundle/ files (assets/recomp,
# copied out to files by RecompAssets) with its licenses appended to the notices. The hook and variant catalogs are not the package's: they come from
# tools/recomp/variants (with their CATALOG_HASH), so the lists belong to the source being built. BB_SKIP_RECOMP=1: a development build without all of
# it (the app then only imports a ready aot/ pair).
if [[ ${BB_SKIP_RECOMP:-} != 1 ]]; then
    bash tools/android/fetch_recomp_android.sh >/dev/null \
        || { echo "The Rebuild Tool package is missing or does not match its sha256: bash tools/android/fetch_recomp_android.sh (BB_RECOMP_ANDROID_TARBALL=<file> uses a local one; BB_SKIP_RECOMP=1 builds without it)" >&2; exit 1; }
    recomp=$PWD/.local-deps/android/recomp/android
    # The package names a home folder of the PC that built it (the default helpers folder, unused: --bundle is always given): blanked, same length.
    python3 -I - "$recomp/libbbrecomp.so" "$out/lib/arm64-v8a/libbbrecomp.so" <<'PY'
import re, sys
data = open(sys.argv[1], 'rb').read()
clean = re.sub(rb'/home/([a-z][a-z0-9_-]*)/', lambda m: b'/home/' + b'x' * len(m.group(1)) + b'/', data)
assert len(clean) == len(data)
open(sys.argv[2], 'wb').write(clean)
PY
    chmod 755 "$out/lib/arm64-v8a/libbbrecomp.so"
    mkdir -p "$out/assets/recomp/variants" && cp -r "$recomp/bundle" "$recomp/VERSION" "$out/assets/recomp/"
    cp tools/recomp/variants/*.txt "$out/assets/recomp/variants/"
    python3 -I tools/recomp/variants/catalog_hash.py "$out/assets/recomp/variants" > "$out/assets/recomp/variants/CATALOG_HASH"
    [[ -d $recomp/manifest ]] && cp -r "$recomp/manifest" "$out/assets/recomp/" # optional: the PC-made shard manifest
    # The PC-made shard manifest (bb-recomp --manifest-out; hashes and keys only, no game bytes) of Bloodborne 1.09 (CUSA03173), bundled as manifest/<name>.json
    # (RecompAssets picks the first *.json): tools/android/recomp-manifest/CUSA03173-01.09.json, written by the release tool. BB_RECOMP_MANIFEST=<file> bundles another one.
    manifest=${BB_RECOMP_MANIFEST:-$PWD/tools/android/recomp-manifest/CUSA03173-01.09.json}
    if [[ -f $manifest ]]; then
        mkdir -p "$out/assets/recomp/manifest" && cp "$manifest" "$out/assets/recomp/manifest/$(basename "${manifest%.*}").json"
    elif [[ -n ${BB_RECOMP_MANIFEST:-} ]]; then
        echo "BB_RECOMP_MANIFEST: no such file: $BB_RECOMP_MANIFEST" >&2; exit 1
    fi
    { printf '\n--------------------------------------------------------------------------------\nBloodborne Android Rebuild Tool (libbbrecomp.so), GPL-3.0-or-later; what it links in\n--------------------------------------------------------------------------------\n\n'
      printf 'Source: tools/recomp in https://github.com/ducvd89/Bloodborne-Android (the program is the v1.3.0 build, commit 6ebb33b, of\nthe archived repository ducvd89/Bloodborne-android-rebuild-tool; where the notices below name that repository as the source, see tools/recomp).\n\n'
      cat "$recomp/licenses/NOTICES.txt" "$recomp/licenses/ADDITIONAL_TERMS.md"
      for f in LLVM-Apache-2.0-with-LLVM-exception.txt FEX-MIT.txt x87-helpers-NOTICE.txt; do
          printf '\n--------------------------------------------------------------------------------\n%s\n--------------------------------------------------------------------------------\n\n' "$f"
          cat "$recomp/licenses/$f"
      done
    } >> "$out/assets/THIRD_PARTY_LICENSES.txt"
fi
# libbbpresent.so: the Bionic game's frame path (AHardwareBuffers -> ASurfaceControl), built with the
# NDK at minSdk 28 (the API 29 calls are looked up at run time). NEEDED: libandroid, liblog,
# libnativewindow and libc/libm/libdl only.
ndk=${BB_NDK:-$PWD/.local-deps/android/sdk/ndk/29.0.14206865}
ndk_host=$(basename "$(ndk_llvm "$ndk")")
[[ -x $ndk/toolchains/llvm/prebuilt/$ndk_host/bin/aarch64-linux-android28-clang ]] \
    || { echo "No NDK: $ndk (tools/android/build_bionic_deps.sh)" >&2; exit 1; }
"$ndk/toolchains/llvm/prebuilt/$ndk_host/bin/aarch64-linux-android28-clang" -fuse-ld=lld -std=c11 -O2 -g "-ffile-prefix-map=$HOME/=" "-ffile-prefix-map=$PWD/=" "-ffile-prefix-map=$PWD=." "-ffile-prefix-map=$(cd "$ndk" && pwd -P)/=ndk/" \
    -Wall -Wextra -Werror -fPIC -shared -Wl,-soname,libbbpresent.so -Wl,-z,max-page-size=16384 \
    -Itools/android/present tools/android/frontend/jni/bbpresent/bbpresent.c \
    -landroid -llog -lnativewindow -o "$out/lib/arm64-v8a/libbbpresent.so"
mapfile -t sources < <(rg --files tools/android/frontend/src -g '*.java')
javac --release 8 -classpath "$android_jar:$(IFS=:; echo "${lib_jars[*]}")" -d "$out/classes" "${sources[@]}"
mapfile -t classes < <(rg --files "$out/classes" -g '*.class')
"$build_tools/d8" --release --min-api 28 --lib "$android_jar" --output "$out/dex" "${classes[@]}" "${lib_jars[@]}"
# BB_VERSION_NAME overrides the manifest's versionName (build_release_apk.sh: test builds are "<version>-test.<commit>", which the app's update
# checker reads as <version>, never as a downgrade or a newer release than the one it is built from).
manifest=tools/android/frontend/AndroidManifest.xml
if [[ -n ${BB_VERSION_NAME:-} ]]; then
    manifest="$out/AndroidManifest.xml"
    sed "s/android:versionName=\"[^\"]*\"/android:versionName=\"$BB_VERSION_NAME\"/" tools/android/frontend/AndroidManifest.xml > "$manifest"
    grep -q "android:versionName=\"$BB_VERSION_NAME\"" "$manifest" || { echo "BB_VERSION_NAME did not apply to the manifest" >&2; exit 1; }
fi
# BB_DEBUGGABLE=1 (test builds, build_release_apk.sh): android:debuggable, so `adb shell run-as` can read
# the game's logs in the app's files. Never for a release.
debug_args=()
[[ ${BB_DEBUGGABLE:-0} == 1 ]] && debug_args=(--debug-mode)
"$build_tools/aapt" package -f -M "$manifest" "${debug_args[@]}" \
    -S "$out/res" -A "$out/assets" -I "$android_jar" -0 payload -0 zip -F "$out/unsigned.apk"
python3 - "$out" <<'PY'
import sys, zipfile
from pathlib import Path
out = Path(sys.argv[1])
with zipfile.ZipFile(out/'unsigned.apk','a',compression=zipfile.ZIP_DEFLATED) as z:
    for p in sorted((out/'dex').glob('*.dex')): z.write(p,p.name)
    for p in sorted((out/'lib').rglob('*.so')): z.write(p,str(p.relative_to(out)))
PY
"$build_tools/zipalign" -f 4 "$out/unsigned.apk" "$out/aligned.apk"
# Signing. BB_KEYSTORE (+ BB_KEYSTORE_PASS_FILE, a file holding its password, and BB_KEY_ALIAS) is the release key:
# every release must be signed with the same key, or Android refuses the update and players must reinstall.
# Keep that keystore and its password backed up outside this machine. Without BB_KEYSTORE a development key is
# made in .local-deps; a release build (BB_RUNTIME_ARCHIVE set) refuses that.
if [[ -n ${BB_KEYSTORE:-} ]]; then
    key=$BB_KEYSTORE
    [[ -f $key ]] || { echo "BB_KEYSTORE: no such file: $key" >&2; exit 1; }
    [[ -f ${BB_KEYSTORE_PASS_FILE:-} ]] || { echo "BB_KEYSTORE_PASS_FILE must name the file with the keystore's password" >&2; exit 1; }
    # The key's password is the keystore's (PKCS12): apksigner uses --ks-pass for both. Naming the same file
    # for --key-pass too would make it read a second line from it.
    sign_args=(--ks "$key" --ks-pass "file:$BB_KEYSTORE_PASS_FILE" --ks-key-alias "${BB_KEY_ALIAS:-bloodborne}")
else
    [[ -z ${BB_RUNTIME_ARCHIVE:-} ]] || { echo "A release build needs the release key: set BB_KEYSTORE and BB_KEYSTORE_PASS_FILE" >&2; exit 1; }
    key="$PWD/.local-deps/android/bloodborne-dev.keystore"
    if [[ ! -f $key ]]; then
        keytool -genkeypair -keystore "$key" -storepass android -keypass android \
            -alias dev -dname 'CN=Bloodborne-Android development build' -keyalg RSA -keysize 2048 -validity 10000
    fi
    sign_args=(--ks "$key" --ks-pass pass:android --key-pass pass:android)
fi
"$build_tools/apksigner" sign "${sign_args[@]}" --out "$out/Bloodborne-Thor.apk" "$out/aligned.apk"
"$build_tools/apksigner" verify --verbose "$out/Bloodborne-Thor.apk"
echo "Built $out/Bloodborne-Thor.apk"
