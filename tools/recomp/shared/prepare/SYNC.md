# Kept in sync with the Android app

These sources (the game folder check and the game image builder) exist twice in this repository: here (`tools/recomp/shared/prepare/`), where the
tool compiles the game image the native code is built from, and in `tools/android/prepare/`, where the app runs the same code on the phone
(`bb-prepare`). The image hash in `libbbaot.so` depends on them being the same code: **change both, or neither.**

    bash tools/android/check_prepare_sync.sh      # diffs the two directories (ignoring SPDX header lines)
