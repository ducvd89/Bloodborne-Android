# Source this in a shell on macOS before running the Android build scripts by hand:
#   source tools/android/macos/env.sh
# Puts Homebrew's bash (4.3+), JDK 17 and the project's Android SDK first; build.sh sources it itself.
_bb_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]:-${(%):-%x}}")/../../.." && pwd)
_bb_brew=$(brew --prefix 2>/dev/null || echo /opt/homebrew)
export JAVA_HOME=${BB_JAVA_HOME:-$_bb_brew/opt/openjdk@17/libexec/openjdk.jdk/Contents/Home}
export BB_ANDROID_SDK=${BB_ANDROID_SDK:-$_bb_root/.local-deps/android/sdk}
export ANDROID_HOME=$BB_ANDROID_SDK
export PATH="$_bb_brew/bin:$JAVA_HOME/bin:$BB_ANDROID_SDK/platform-tools:$PATH"
unset _bb_root _bb_brew
