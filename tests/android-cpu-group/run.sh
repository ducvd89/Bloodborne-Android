#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host-JDK test of the app's wait for Android's fast cores before the game starts (CpuGroup.java).
#   tests/android-cpu-group/run.sh
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
jdk=$PWD/.local-deps/android/jdk/usr/lib/jvm/java-27-openjdk
[[ -x $jdk/bin/javac ]] || jdk=$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")
out=${BB_TEST_OUT:-$PWD/out/android-cpu-group-test}
rm -rf "$out"; mkdir -p "$out/classes"
"$jdk/bin/javac" --release 8 -Xlint:-options -d "$out/classes" \
    tools/android/frontend/src/com/ducvd89/bloodborne/CpuGroup.java tests/android-cpu-group/CpuGroupTest.java
"$jdk/bin/java" -cp "$out/classes" com.ducvd89.bloodborne.CpuGroupTest
