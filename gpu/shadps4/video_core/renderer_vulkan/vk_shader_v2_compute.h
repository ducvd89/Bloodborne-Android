// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, compute (BB_SHADER_V2=on): after upstream's render/v2_bind_compute.cpp.
//
// The old path binds the dispatch's resources as always (HLE, barriers, invalidation, texture
// cache). This builds the v2 module of the same program and re-addresses those descriptors to the
// module's bindings: each of the module's resources must name the same V#/T#/S# as one the old
// path bound, or the dispatch keeps the old pipeline.
#pragma once

#include <memory>
#include <unordered_map>
#include <vector>

#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"

namespace AmdGpu {
struct ComputeProgram;
}

namespace VideoCore {
class StreamBuffer;
}

namespace Vulkan {

class ComputePipeline;

class ShaderV2Compute {
public:
    struct Bound {
        const Pipeline* pipeline{};
        Shader::PushData push_data{};
        Pipeline::DescriptorWrites writes;
        std::vector<vk::DescriptorImageInfo> image_infos;
        std::vector<vk::DescriptorBufferInfo> buffer_infos;
    };

    ShaderV2Compute(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                    const Shader::Profile& profile);
    ~ShaderV2Compute();

    /// The v2 pipeline and descriptors of this dispatch, from what the old path just bound
    /// (`writes`: the old layout, buffers, images, samplers in that order). Null: run the old
    /// pipeline. The result is valid until the next call.
    Bound* Prepare(const ComputePipeline& old_pipeline, const AmdGpu::ComputeProgram& cs,
                         const Pipeline::DescriptorWrites& writes,
                         const Shader::PushData& push_data, VideoCore::StreamBuffer& stream);

private:
    struct Program;
    struct Variant;

    const Instance& instance;
    Scheduler& scheduler;
    DescriptorHeap& desc_heap;
    const Shader::Profile& profile;
    std::unordered_map<u64, std::unique_ptr<Program>> programs; ///< by program hash
    std::unordered_map<u64, std::unique_ptr<Variant>> variants; ///< by permutation and state
    Bound bound;
};

} // namespace Vulkan
