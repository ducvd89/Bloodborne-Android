#!/usr/bin/env bash
# The MAKO-FG V1.34 model files the APK carries (assets/mako-fg/, build_frontend.sh) for Bloodframe 2.0's
# experimental MAKO-FG backend; the app copies them into bbport/mako-fg on start (MakoModel.java).
# "MAKO FG by Eugenio Segala", CC BY-NC 4.0 (non-commercial use only; the release also passes on the
# X4K1000FPS training data's non-commercial research-and-education condition). The files are unchanged;
# their LICENSE ships next to them and in THIRD_PARTY_LICENSES.txt.
# Pinned: the model's Hugging Face release at a fixed revision, every file checked against the SHA-256 of
# Bloodframe's mako/release.json (the same pin). A cached copy that does not match is downloaded again; a
# download that does not match fails the build.
# Output: .local-deps/android/mako-fg/{LICENSE,model/*}
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
out=$PWD/.local-deps/android/mako-fg
revision=4b14464d3608d07ec04bb8ce10106efdc5fda0cb
base=https://huggingface.co/eugeniosegala/MAKO-FG/resolve/$revision
mkdir -p "$out/model"

# path  sha256
files=(
"LICENSE 8518a8899e8e6ead3349f2bf09924aa446d85513d9b1eeacccc58ac34bd5ac1d"
"model/weights.bin 0169b959f5d09789fb920bd5c0fbade8df560afdf1f9b580d01770bdb0b4f85f"
"model/transport.spv e3538ff85fec5c4d2adb45964419e7960cb90456b2315fff26456d0506c94f9c"
"model/ops.spv 431ec6d0224111435a62e9e1235d844cc9180083e9e5c79461b47d46a2b950ea"
"model/mixture.spv df16a8b4391df3c0bb9e30cb688b5573ee6cec832fedc655ec2039a110cfab94"
)
for entry in "${files[@]}"; do
    read -r name sha <<< "$entry"
    file=$out/$name
    if [[ -f $file ]] && echo "$sha  $file" | sha256sum -c --quiet - 2>/dev/null; then
        echo "ok      $name"
        continue
    fi
    rm -f "$file"
    echo "fetch   $name"
    curl -sfL --retry 3 -o "$file.part" "$base/$name" || { rm -f "$file.part"; echo "Cannot download $base/$name" >&2; exit 1; }
    if ! echo "$sha  $file.part" | sha256sum -c --quiet - 2>/dev/null; then
        echo "sha256 mismatch for $name (expected $sha, got $(sha256sum "$file.part" | cut -d' ' -f1))" >&2
        rm -f "$file.part"; exit 1
    fi
    mv "$file.part" "$file"
done
echo "MAKO-FG model in $out"
