# Kept in sync with the Rebuild Tool

These sources (the game folder check and the game image builder, `bb-prepare`) exist twice in this repository: here, where the Android app runs
them on the phone, and in the Rebuild Tool (`tools/recomp/shared/prepare/`), which compiles the same image. The image hash in `libbbaot.so` depends
on them being the same code: **change both, or neither.**

    bash tools/android/check_prepare_sync.sh        # diffs this directory with tools/recomp/shared/prepare (ignoring SPDX header lines)

The check exits 0 when they are the same, 1 with the differing files when not, 2 when the tool's directory is missing.
