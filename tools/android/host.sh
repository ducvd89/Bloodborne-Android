# Sourced by the Android build scripts: what differs between a Linux and a macOS build host.
# Linux keeps its former behaviour (taskset on cores 2-23, 22 jobs); macOS has no taskset and uses all cores.

# Bash 4.3+ (mapfile, wait -n): macOS's /bin/bash is 3.2, Homebrew's bash is found first by `#!/usr/bin/env bash`
# when /opt/homebrew/bin comes first on PATH (tools/android/macos/env.sh does that).
if (( BASH_VERSINFO[0] < 4 || (BASH_VERSINFO[0] == 4 && BASH_VERSINFO[1] < 3) )); then
    echo "These scripts need bash 4.3 or newer (this is $BASH_VERSION); on macOS: brew install bash, then source tools/android/macos/env.sh" >&2
    exit 1
fi

host_os=$(uname -s)

# ndk_llvm <ndk>: the NDK's LLVM toolchain directory (prebuilt/linux-x86_64 or, in the macOS NDK, darwin-x86_64,
# a universal binary that also runs natively on Apple Silicon).
ndk_llvm() {
    local d
    for d in linux-x86_64 darwin-x86_64; do
        [[ -d $1/toolchains/llvm/prebuilt/$d ]] && { echo "$1/toolchains/llvm/prebuilt/$d"; return; }
    done
    echo "$1/toolchains/llvm/prebuilt/linux-x86_64" # missing: the callers' own "No NDK" checks report it
}

# The default number of parallel jobs (BB_JOBS overrides it).
host_jobs() {
    if [[ $host_os == Darwin ]]; then sysctl -n hw.ncpu; else echo 22; fi
}

# run <command...>: a long build step at low priority, off the first two cores where taskset exists.
run() {
    if command -v taskset >/dev/null 2>&1; then taskset -c 2-23 nice -n 19 "$@"; else nice -n 19 "$@"; fi
}

# sed_inplace <sed args...> <file>: sed -i for GNU and BSD sed alike.
sed_inplace() {
    local file=${*: -1}
    sed -i.bb-bak "$@" && rm -f "$file.bb-bak"
}

# sha256sum: GNU coreutils' on Linux, macOS 14+ ships a compatible /sbin/sha256sum; older macOS has only shasum.
if ! command -v sha256sum >/dev/null 2>&1; then
    sha256sum() { shasum -a 256 "$@"; }
fi
