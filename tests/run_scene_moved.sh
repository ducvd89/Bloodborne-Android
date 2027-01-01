#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The upscalers' guard against trails on a real GPU, offscreen (on a Mac: MoltenVK). Needs glslang, the Vulkan headers and
# loader (on a Mac with Homebrew also molten-vk).
#   tests/run_scene_moved.sh
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
out=${BB_TEST_OUT:-out/scene-moved-test}
mkdir -p "$out"
for s in camera_motion scene_moved gsr2_convert gsr2_upscale; do
    glslangValidator --target-env vulkan1.2 -o "$out/$s.spv" "gpu/shadps4/video_core/host_shaders/$s.comp" >/dev/null
done
brew=${HOMEBREW_PREFIX:-/opt/homebrew}; paths=()
[[ -d $brew/include/vulkan ]] && paths=(-I"$brew/include" -L"$brew/lib" -Wl,-rpath,"$brew/lib")
c++ -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers tests/test_scene_moved.cpp ${paths[@]+"${paths[@]}"} -lvulkan -o "$out/test"
"$out/test" "$out"
