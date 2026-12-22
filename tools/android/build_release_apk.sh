#!/usr/bin/env bash
# The release APK: the app (build_frontend.sh) with the runtime archive (build_release_runtime.py) inside.
# Prerequisites: build_bionic.sh (the game process, bb-prepare), build_pkg_tool.sh android (ps4-pkg-tool),
# out/eboot.elf (for the patch files; not packaged) and the user-owned game icon (see build_frontend.sh).
# Also needs the pinned GPU drivers (fetch_bundled_drivers.sh, run here) and the Rebuild Tool's Android package (fetch_recomp_android.sh, run by
# build_frontend.sh; BB_RECOMP_ANDROID_TARBALL=<file> takes a local tarball of it, e.g. a test build of the tool).
# BB_APK_NAME=<name>: the file name (without .apk) in out/release/, default Bloodborne-<versionName>.
# BB_TEST_BUILD=1: a test build of the current commit: versionName "<manifest version>-test.<short commit>" (for example 2.0.0-test.a1b2c3d), which
# the in-app update checker reads as the manifest version (text after the leading number is ignored: never a downgrade offer), same versionCode.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
. tools/android/host.sh
version=$(sed -n 's/.*android:versionName="\([^"]*\)".*/\1/p' tools/android/frontend/AndroidManifest.xml)
if [[ ${BB_TEST_BUILD:-0} == 1 ]]; then
    version=$version-test.$(git rev-parse --short=7 HEAD)
    export BB_VERSION_NAME=$version
    export BB_DEBUGGABLE=1 # adb shell run-as reads its logs (build_frontend.sh)
fi
apk=out/release/${BB_APK_NAME:-Bloodborne-$version}.apk
# The three GPU drivers the app carries (build_frontend.sh puts them in the APK): downloaded and checked here so a
# release build never goes without them.
bash tools/android/fetch_bundled_drivers.sh
python3 tools/android/build_release_runtime.py
BB_RUNTIME_ARCHIVE="$PWD/out/release/runtime.tar.gz" bash tools/android/build_frontend.sh
cp out/thor/frontend/Bloodborne-Thor.apk "$apk"
"${BB_ANDROID_SDK:-$PWD/.local-deps/android/sdk}/build-tools/35.0.0/apksigner" verify --verbose "$apk"
# Nothing of the PC that built it: no home folder path in any file of the APK, the runtime archive and the driver zips included.
python3 -I - "$apk" <<'PY'
import io, pathlib, sys, tarfile, zipfile
home = str(pathlib.Path.home()).encode() + b'/'
bad = []
def look(name, data):
    if home in data: bad.append(name)
    if data[:2] == b'\x1f\x8b':
        with tarfile.open(fileobj=io.BytesIO(data)) as tar:
            for m in tar:
                if m.isfile(): look(name + '!' + m.name, tar.extractfile(m).read())
    elif data[:4] == b'PK\x03\x04':
        with zipfile.ZipFile(io.BytesIO(data)) as z:
            for n in z.namelist(): look(name + '!' + n, z.read(n))
look('apk', open(sys.argv[1], 'rb').read())
if bad: sys.exit('The APK names the home folder of this PC in: ' + ', '.join(bad))
PY
(cd out/release && sha256sum "$(basename "$apk")" > "$(basename "$apk").sha256")
echo "Release APK: $apk"
