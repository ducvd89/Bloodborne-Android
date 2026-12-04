// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: VK_EXT_graphics_pipeline_library (BB_GPL=1).
//
// A graphics pipeline is made of four parts: vertex input (the topology here, vertex input is
// dynamic), pre-rasterization (the vertex/geometry shaders, rasterization state), fragment shader
// (the fragment shader, multisampling) and fragment output (attachment formats, blending). Each
// part is built once as a library, in the background, after a pipeline that has it was compiled.
// A new pipeline whose four parts all exist (the same shaders as an earlier one with other blending,
// formats or topology, the most common case of a new pipeline in a known scene) is linked from them
// on the GPU thread in about a millisecond, drawn at once, and the fully optimized pipeline replaces
// it when it is compiled in the background (PipelineCache::GetGraphicsPipeline).
//
// The parts depend on the whole descriptor set layout (the bindings of all stages are numbered in
// one set), so they are keyed by it as well; a library is only linked into a pipeline with an
// identically defined layout. Shader modules are keyed by handle: Clear() when modules are destroyed
// (PipelineCache::ReplaceShader).

#pragma once

#include <atomic>
#include <cstdio>
#include <mutex>
#include <shared_mutex>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

enum class GplMode : u8 {
    None,      ///< a whole pipeline, as without libraries
    FastLink,  ///< linked from existing libraries; no pipeline when one is missing
    Libraries, ///< builds the missing libraries only (a background job); no pipeline
};

enum class GplPart : u8 { VertexInput, PreRaster, FragmentShader, FragmentOutput, Count };

class GplLibraries {
public:
    explicit GplLibraries(bool enabled_) : enabled{enabled_} {}

    [[nodiscard]] bool Enabled() const {
        return enabled.load(std::memory_order_relaxed);
    }
    /// A library the driver refused: libraries stay off for the session.
    void Disable(const char* why) {
        if (enabled.exchange(false)) {
            std::printf("GPU: pipeline libraries off: %s\n", why);
            std::fflush(stdout);
        }
    }

    vk::Pipeline Find(u64 key) {
        std::shared_lock lk{mutex};
        const auto it = libraries.find(key);
        return it != libraries.end() ? *it->second : vk::Pipeline{};
    }
    /// Changes with Clear(): a library claimed before it is not kept (its module may be gone).
    [[nodiscard]] u64 Generation() const {
        return generation.load(std::memory_order_acquire);
    }
    /// True: the caller builds `key` (it neither exists nor is being built), then Put or Abandon.
    bool Claim(u64 key) {
        std::scoped_lock lk{mutex};
        if (libraries.contains(key) || building.contains(key)) {
            return false;
        }
        building.insert(key);
        return true;
    }
    /// `claimed_generation`: Generation() before the Claim.
    void Put(u64 key, vk::UniquePipeline library, u64 claimed_generation) {
        std::scoped_lock lk{mutex};
        building.erase(key);
        if (claimed_generation != generation.load(std::memory_order_relaxed)) {
            return; // cleared meanwhile: dropped
        }
        libraries.emplace(key, std::move(library));
        ++built;
    }
    void Abandon(u64 key) {
        std::scoped_lock lk{mutex};
        building.erase(key);
    }
    void Clear() {
        std::scoped_lock lk{mutex};
        generation.fetch_add(1, std::memory_order_acq_rel);
        libraries.clear();
        building.clear();
    }
    [[nodiscard]] size_t Count() {
        std::shared_lock lk{mutex};
        return libraries.size();
    }

    std::atomic<u64> links{0}, link_misses{0}, built{0}; ///< statistics

private:
    std::atomic<bool> enabled;
    std::atomic<u64> generation{0};
    std::shared_mutex mutex;
    tsl::robin_map<u64, vk::UniquePipeline> libraries;
    tsl::robin_set<u64> building;
};

} // namespace Vulkan
