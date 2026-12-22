// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <deque>
#include <functional>
#include <mutex>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>

#include <tsl/robin_set.h>
#include <unistd.h>
#include <xxhash.h>

#include "bb_host_fpenv.h"
#include "common/elf_info.h"
#include "common/hash.h"
#include "common/thread.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/motion_history.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/vk_gpl_precompile.h"
#include "video_core/renderer_vulkan/vk_shader_v2.h"
#include "video_core/renderer_vulkan/vk_shader_v2_shadow.h"
#include "video_core/renderer_vulkan/vk_shader_v2_state.h"
#include "bbport_display.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "bbport_guest_memory.h"
#include "bbport_settings.h"
#include "game_profile.h"
#include "bbport_toggles.h"

namespace Vulkan {

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 8192}, // bbport: constant buffers (BB_UBO)
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(PipelineSelection& sel, HwStage stage,
                                                             SwStage l_stage) {
    auto& info = sel.runtime_infos[u32(l_stage)];
    const auto& regs = (*sel.regs);
    const auto BuildCommon = [&](const auto& program) {
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = sel.infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        info.hw.vs.motion_vectors = sel.motion;
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        info.hw.fs.motion_vectors = sel.motion;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u8(ps_inputs[i].input_offset),
                .is_default = bool(ps_inputs[i].use_default),
                .is_flat = bool(ps_inputs[i].flat_shade),
                .default_value = u8(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = sel.graphics_key.color_buffers[i];
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->GetCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = sel.draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = sel.draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

/// bbport: worker threads creating graphics pipelines (the driver's compile, vkCreateGraphicsPipelines,
/// with its own VkPipelineCache synchronization): BB_ASYNC_PIPELINES' new pipelines and the warm-up's
/// background preloads. Jobs a frame waits for go first: urgent ones before background ones, and a
/// background one a draw asks for is promoted. Stopping drops what is still queued.
class PipelineCompiler {
public:
    explicit PipelineCompiler(u32 threads) {
        for (u32 i = 0; i < threads; ++i) {
            workers.emplace_back([this] { Run(); });
        }
    }
    ~PipelineCompiler() {
        {
            std::scoped_lock lk{mutex};
            stop = true;
        }
        cv.notify_all();
        for (auto& worker : workers) {
            worker.join();
        }
    }
    void Submit(std::function<void()> job, bool background = false) {
        {
            std::scoped_lock lk{mutex};
            (background ? background_jobs : jobs).push_back(std::move(job));
        }
        cv.notify_one();
    }

private:
    void Run() {
        Common::SetCurrentThreadName("bb:PsoCompile"); // host FP environment (bb_host_fpenv.h)
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lk{mutex};
                cv.wait(lk, [&] { return stop || !jobs.empty() || !background_jobs.empty(); });
                if (stop) {
                    return; // what is left is not needed any more
                }
                auto& queue = !jobs.empty() ? jobs : background_jobs;
                job = std::move(queue.front());
                queue.pop_front();
            }
            job();
        }
    }
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> jobs;
    std::deque<std::function<void()>> background_jobs;
    std::vector<std::thread> workers;
    bool stop = false;
};

/// A graphics pipeline being built off the GPU thread. Whoever claims it first builds it: a
/// compiler worker, a warm-up thread, or the GPU thread when a draw cannot go without it (it then
/// does not wait behind the queue).
struct PipelineCache::PendingPipeline {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    std::atomic<bool> claimed{false};
    std::atomic<bool> promoted{false};
    bool preloaded = false; ///< from the shader store (WarmUp): already registered there
    /// Builds the pipeline; `sdata` is the store's for a preloaded one, filled in for a new one.
    std::function<std::unique_ptr<GraphicsPipeline>(GraphicsPipeline::SerializationSupport&)> build;
    std::unique_ptr<GraphicsPipeline> pipeline; ///< null when done: the driver rejected it
    GraphicsPipeline::SerializationSupport sdata{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};

    bool IsDone() {
        std::scoped_lock lk{mutex};
        return done;
    }
    /// Builds it on this thread unless another one has claimed it. True: built here.
    bool TryRun() {
        if (claimed.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        std::unique_ptr<GraphicsPipeline> built;
        try {
            built = build(sdata);
        } catch (const std::exception& e) {
            // A preloaded pipeline the driver rejects (Serialization::CorruptData).
            LOG_WARNING(Render_Vulkan, "Preloaded pipeline rejected: {}", e.what());
        }
        build = nullptr; // its captures
        {
            std::scoped_lock lk{mutex};
            pipeline = std::move(built);
            done = true;
        }
        cv.notify_all();
        return true;
    }
    void Wait() {
        std::unique_lock lk{mutex};
        cv.wait(lk, [&] { return done; });
    }
};

namespace {
/// The driver's pipeline cache file: this header, then vkGetPipelineCacheData's bytes. A file of
/// another driver, GPU or driver version is not given to the driver (it would refuse it anyway,
/// but a driver update may not change the header Vulkan puts in the data).
struct DriverCacheHeader {
    u32 magic;   ///< DriverCacheMagic
    u32 version; ///< DriverCacheVersion
    u32 vendor_id;
    u32 device_id;
    u32 driver_version;
    u8 uuid[VK_UUID_SIZE];
    u64 size; ///< of the data after the header
    u64 hash; ///< XXH3 of the data
};
constexpr u32 DriverCacheMagic = 0x43444242u; // "BBDC"
// 1: the first one. Made with the host's FP environment (bb_host_fpenv.h) throughout.
constexpr u32 DriverCacheVersion = 1;
constexpr u32 RecentMagic = 0x52504242u; // "BBPR": u32 magic, u32 count, u64 hashes[count]
constexpr size_t MaxRecent = 4096;

std::filesystem::path CacheFile(const char* suffix) {
    const auto& game_info = Common::ElfInfo::Instance();
#if defined(__x86_64__)
    std::string name{game_info.GameSerial()};
#else
    std::string name = std::string{game_info.GameSerial()} + "-arm64";
#endif
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / (name + suffix);
}

std::vector<u8> ReadWholeFile(const std::filesystem::path& path) {
    std::vector<u8> data;
    FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) {
        return data;
    }
    if (std::fseek(f, 0, SEEK_END) == 0) {
        const long size = std::ftell(f);
        if (size > 0 && std::fseek(f, 0, SEEK_SET) == 0) {
            data.resize(size_t(size));
            if (std::fread(data.data(), 1, data.size(), f) != data.size()) {
                data.clear();
            }
        }
    }
    std::fclose(f);
    return data;
}

/// Writes `path` whole or not at all: a temporary file, flushed to the disk, renamed over it.
bool WriteFileAtomically(const std::filesystem::path& path, std::span<const u8> head,
                         std::span<const u8> body) {
    const auto tmp = std::filesystem::path{path}.concat(".tmp");
    FILE* f = std::fopen(tmp.string().c_str(), "wb");
    if (!f) {
        return false;
    }
    bool ok = std::fwrite(head.data(), 1, head.size(), f) == head.size() &&
              std::fwrite(body.data(), 1, body.size(), f) == body.size() && std::fflush(f) == 0;
#if !defined(_WIN32)
    ok = ok && fsync(fileno(f)) == 0;
#endif
    ok = std::fclose(f) == 0 && ok;
    std::error_code ec;
    if (ok) {
        std::filesystem::rename(tmp, path, ec);
        ok = !ec;
    }
    if (!ok) {
        std::filesystem::remove(tmp, ec);
    }
    return ok;
}

DriverCacheHeader HeaderFor(const Instance& instance, std::span<const u8> data) {
    const auto& props = instance.GetPhysicalDevice().getProperties();
    DriverCacheHeader header{
        .magic = DriverCacheMagic,
        .version = DriverCacheVersion,
        .vendor_id = props.vendorID,
        .device_id = props.deviceID,
        .driver_version = props.driverVersion,
        .uuid = {},
        .size = data.size(),
        .hash = XXH3_64bits(data.data(), data.size()),
    };
    std::memcpy(header.uuid, props.pipelineCacheUUID.data(), VK_UUID_SIZE);
    return header;
}

bool DriverCacheEnabled() {
    static const bool enabled = [] {
        // BB_DRIVER_PCACHE=0 is upstream's name for the same switch.
        for (const char* name : {"BB_DRIVER_PIPELINE_CACHE", "BB_DRIVER_PCACHE"}) {
            if (const char* env = std::getenv(name); env && env[0] == '0') {
                return false;
            }
        }
        return true;
    }();
    return enabled;
}

/// bbport (upstream 0.8, from bine): BB_DRIVER_PIPELINE_CACHE_MAX_MB (512; 0 = no limit) bounds
/// the driver's data loaded and saved: a runaway file is not read into memory at every start.
u64 DriverCacheMaxBytes() {
    static const u64 max_bytes = [] {
        long long mb = 512;
        const char* env = std::getenv("BB_DRIVER_PIPELINE_CACHE_MAX_MB");
        if (!env) {
            env = std::getenv("BB_DRIVER_PCACHE_MAX_MB");
        }
        if (env && *env) {
            char* end = nullptr;
            const long long parsed = std::strtoll(env, &end, 10);
            if (end != env && *end == '\0' && parsed >= 0 && parsed <= (1ll << 20)) {
                mb = parsed;
            }
        }
        return mb == 0 ? u64{0} : u64(mb) << 20;
    }();
    return max_bytes;
}

/// Whether vkGetPipelineCacheData's bytes begin with this device's Vulkan pipeline cache header
/// (VkPipelineCacheHeaderVersionOne: size, version, vendor, device, UUID). Upstream 0.8 checks the
/// snapshot before writing it: a torn or foreign one is not saved.
bool DriverDataMatches(const Instance& instance, std::span<const u8> data) {
    constexpr size_t HeaderSize = 16 + VK_UUID_SIZE;
    if (data.size() < HeaderSize) {
        return false;
    }
    u32 fields[4];
    std::memcpy(fields, data.data(), sizeof(fields));
    const auto& props = instance.GetPhysicalDevice().getProperties();
    return fields[0] >= HeaderSize && fields[0] <= data.size() &&
           fields[1] == u32(VK_PIPELINE_CACHE_HEADER_VERSION_ONE) && fields[2] == props.vendorID &&
           fields[3] == props.deviceID &&
           std::memcmp(data.data() + 16, props.pipelineCacheUUID.data(), VK_UUID_SIZE) == 0;
}

/// The data of the driver's pipeline cache file when it fits this driver, else nothing.
std::vector<u8> LoadDriverCache(const Instance& instance) {
    if (!DriverCacheEnabled()) {
        std::printf("GPU: driver pipeline cache off (BB_DRIVER_PIPELINE_CACHE=0)\n");
        return {};
    }
    const auto path = CacheFile("-driver.vkpc");
    std::vector<u8> file = ReadWholeFile(path);
    if (file.empty()) {
        std::printf("GPU: no driver pipeline cache yet (%s)\n", path.string().c_str());
        return {};
    }
    const char* refused = nullptr;
    DriverCacheHeader header{};
    if (file.size() < sizeof(header)) {
        refused = "cut short";
    } else {
        std::memcpy(&header, file.data(), sizeof(header));
        const std::span<const u8> data{file.data() + sizeof(header), file.size() - sizeof(header)};
        const auto expected = HeaderFor(instance, data);
        if (header.magic != DriverCacheMagic || header.version != DriverCacheVersion) {
            refused = "another format";
        } else if (header.vendor_id != expected.vendor_id || header.device_id != expected.device_id ||
                   header.driver_version != expected.driver_version ||
                   std::memcmp(header.uuid, expected.uuid, VK_UUID_SIZE) != 0) {
            refused = "another GPU or driver";
        } else if (header.size != data.size() || header.hash != expected.hash) {
            refused = "damaged";
        } else if (DriverCacheMaxBytes() != 0 && data.size() > DriverCacheMaxBytes()) {
            refused = "over BB_DRIVER_PIPELINE_CACHE_MAX_MB";
        }
    }
    if (refused) {
        std::printf("GPU: driver pipeline cache not used (%s), it is made again\n", refused);
        return {};
    }
    std::printf("GPU: driver pipeline cache: %zu KiB\n", (file.size() - sizeof(header)) / 1024);
    file.erase(file.begin(), file.begin() + sizeof(header));
    return file;
}

std::vector<u64> LoadRecent() {
    const std::vector<u8> file = ReadWholeFile(CacheFile("-recent.bin"));
    u32 head[2]{};
    if (file.size() < sizeof(head)) {
        return {};
    }
    std::memcpy(head, file.data(), sizeof(head));
    if (head[0] != RecentMagic || head[1] > MaxRecent ||
        file.size() != sizeof(head) + size_t(head[1]) * sizeof(u64)) {
        return {};
    }
    std::vector<u64> hashes(head[1]);
    std::memcpy(hashes.data(), file.data() + sizeof(head), hashes.size() * sizeof(u64));
    return hashes;
}
} // namespace

/// bbport: writes the driver's pipeline cache and the recent list on its own thread (the data can
/// be megabytes, and the disk is slow), when the GPU thread asks, and once more when it stops.
class DriverCacheSaver {
public:
    DriverCacheSaver(const Instance& instance_, vk::PipelineCache cache_)
        : instance{instance_}, cache{cache_}, thread{[this] { Run(); }} {}
    ~DriverCacheSaver() {
        {
            std::scoped_lock lk{mutex};
            stop = true;
        }
        cv.notify_all();
        thread.join();
    }
    void RequestSave(std::vector<u64>&& recent) {
        {
            std::scoped_lock lk{mutex};
            pending_recent = std::move(recent);
            requested = true;
        }
        cv.notify_all();
    }

private:
    void Run() {
        Common::SetCurrentThreadName("bb:PsoSave");
        for (;;) {
            std::vector<u64> recent;
            {
                std::unique_lock lk{mutex};
                cv.wait(lk, [&] { return stop || requested; });
                if (!requested) {
                    return;
                }
                requested = false;
                recent = std::move(pending_recent);
            }
            Save(recent);
        }
    }
    void Save(const std::vector<u64>& recent) {
        const auto start = std::chrono::steady_clock::now();
        size_t driver_bytes = 0;
        if (DriverCacheEnabled()) {
            BbFpEnv::HostFpEnv fp_env;
            auto [result, data] = instance.GetDevice().getPipelineCacheData(cache);
            // bbport (upstream 0.8): not a torn or foreign snapshot, not over the limit, and not
            // the same bytes again (a session whose compiles all hit the cache adds nothing).
            const u64 max_bytes = DriverCacheMaxBytes();
            if (result != vk::Result::eSuccess || data.empty()) {
                // nothing to save
            } else if (!DriverDataMatches(instance, data)) {
                std::printf("GPU: the driver's pipeline cache data has no usable header; not "
                            "saved\n");
            } else if (max_bytes != 0 && data.size() > max_bytes) {
                if (!std::exchange(oversize_reported, true)) {
                    std::printf("GPU: driver pipeline cache %zu MiB is over "
                                "BB_DRIVER_PIPELINE_CACHE_MAX_MB; not saved\n",
                                data.size() >> 20);
                }
            } else if (const u64 hash = XXH3_64bits(data.data(), data.size());
                       hash != last_driver_hash) {
                const auto header = HeaderFor(instance, data);
                if (WriteFileAtomically(CacheFile("-driver.vkpc"),
                                        {reinterpret_cast<const u8*>(&header), sizeof(header)},
                                        data)) {
                    driver_bytes = data.size();
                    last_driver_hash = hash;
                }
            }
        }
        if (!recent.empty()) {
            const u32 head[2]{RecentMagic, u32(recent.size())};
            WriteFileAtomically(CacheFile("-recent.bin"),
                                {reinterpret_cast<const u8*>(head), sizeof(head)},
                                {reinterpret_cast<const u8*>(recent.data()),
                                 recent.size() * sizeof(u64)});
        }
        std::printf("GPU: saved the driver pipeline cache (%zu KiB) and %zu recent pipelines in "
                    "%lld ms\n",
                    driver_bytes / 1024, recent.size(),
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count());
        std::fflush(stdout);
    }

    const Instance& instance;
    vk::PipelineCache cache;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<u64> pending_recent;
    bool requested = false;
    bool stop = false;
    u64 last_driver_hash = 0;       ///< of the data last written (saver thread)
    bool oversize_reported = false; ///< saver thread
    std::thread thread; ///< last: started once the rest is set up
};

namespace {
/// Compile threads by default: one on Turnip (several at once lose the device there), else a
/// quarter of the cores (2 on an 8-core phone), at most 4. BB_ASYNC_PIPELINE_THREADS sets it.
u32 CompileThreads(const Instance& instance) {
    if (const char* env = std::getenv("BB_ASYNC_PIPELINE_THREADS"); env && *env) {
        return std::max(u32(std::strtoul(env, nullptr, 10)), 1u);
    }
    if (instance.GetDriverID() == vk::DriverId::eMesaTurnip) {
        return 1;
    }
    return std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
}
/// Warm-up threads (the game waits for these): one on Turnip, else all cores but two, at most 6.
/// BB_WARMUP_THREADS sets it.
u32 WarmupThreads(const Instance& instance) {
    if (const char* env = std::getenv("BB_WARMUP_THREADS"); env && *env) {
        return std::max(u32(std::strtoul(env, nullptr, 10)), 1u);
    }
    if (instance.GetDriverID() == vk::DriverId::eMesaTurnip) {
        return 1;
    }
    const u32 cores = std::thread::hardware_concurrency();
    return std::clamp(cores > 2 ? cores - 2 : 1u, 1u, 6u);
}
} // namespace

PipelineCompiler& PipelineCache::Compiler() {
    if (!compiler) {
        const u32 threads = CompileThreads(instance);
        compiler = std::make_unique<PipelineCompiler>(threads);
        std::printf("GPU: pipelines compile in the background on %u thread%s%s "
                    "(BB_ASYNC_PIPELINE_THREADS)\n",
                    threads, threads == 1 ? "" : "s",
                    serialize_compiles ? ", one compile at a time (Turnip)" : "");
    }
    return *compiler;
}

void PipelineCache::NoteCompiled(std::chrono::steady_clock::duration took) {
    compiled_since_save.fetch_add(1, std::memory_order_relaxed);
    if (took > std::chrono::seconds(1)) {
        slow_compile.store(true, std::memory_order_relaxed);
    }
}

void PipelineCache::NoteFrameForCache() {
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    if (frame == cache_check_frame) {
        return;
    }
    cache_check_frame = frame;
    // Replaced linked pipelines: 600 frames on, nothing recorded can still use them.
    while (!retired.empty() && frame - retired.front().first > 600) {
        retired.pop_front();
    }
    if (gpl && gpl->Enabled() && (frame % 1800) == 0) {
        const u64 links = gpl->links.load(std::memory_order_relaxed);
        if (links != gpl_logged_links) {
            gpl_logged_links = links;
            std::printf("GPU: pipeline libraries: %zu parts, %llu pipelines linked, %llu lookups "
                        "missed a part\n",
                        gpl->Count(), (unsigned long long)links,
                        (unsigned long long)gpl->link_misses.load(std::memory_order_relaxed));
            std::fflush(stdout);
        }
    }
    if (!driver_cache_saver) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!save_scheduled) {
        if (compiled_since_save.load(std::memory_order_relaxed) == 0) {
            return;
        }
        // New pipelines: saved 10 s on (more may follow in the same area), at most every 30 s;
        // 2 s on after one that took more than a second (that one is the one worth keeping).
        const bool slow = slow_compile.exchange(false, std::memory_order_relaxed);
        save_at = std::max(now + std::chrono::seconds(slow ? 2 : 10),
                           slow ? now : last_save + std::chrono::seconds(30));
        save_scheduled = true;
        return;
    }
    if (now < save_at) {
        return;
    }
    RequestCacheSave();
}

void PipelineCache::RequestCacheSave() {
    save_scheduled = false;
    last_save = std::chrono::steady_clock::now();
    compiled_since_save.store(0, std::memory_order_relaxed);
    // This session's pipelines first, then the last session's that were not drawn with (yet).
    std::vector<u64> recent;
    tsl::robin_set<u64> seen;
    for (const auto& [key, pipeline] : graphics_pipelines) {
        if (pipeline && pipeline->bb_used && recent.size() < MaxRecent) {
            const u64 hash = std::hash<GraphicsPipelineKey>{}(key);
            if (seen.insert(hash).second) {
                recent.push_back(hash);
            }
        }
    }
    for (const u64 hash : previous_recent) {
        if (recent.size() >= MaxRecent) {
            break;
        }
        if (seen.insert(hash).second) {
            recent.push_back(hash);
        }
    }
    driver_cache_saver->RequestSave(std::move(recent));
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    sel.regs = &liverpool->regs;
    InitRememberedSelection(); // BB_PIPELINE_MEMO
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        // bbport: older NVIDIA (Pascal) has no barycentrics; BB_INTERP_INT_FIX=0/1 overrides.
        .needs_integer_interpolation_fix = [&] {
            if (const char* env = std::getenv("BB_INTERP_INT_FIX")) {
                return env[0] == '1';
            }
            return !instance.IsFragmentShaderBarycentricSupported() &&
                   instance.GetDriverID() == vk::DriverId::eNvidiaProprietary;
        }(),
        .needs_lds_barriers = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
        // bbport BB_LAYER_MEMORY: buffers over nearly all memory go through the page table.
        .paged_buffers = VideoCore::BufferCache::LayerPagedActive(),
        // The game's buffer copy shader, from its profile (games/).
        .buffer_copy_shader_hash = Game::BufferCopyShader(),
        // bbport: another aspect ratio than 16:9 (part of the profile the shader cache is checked against).
        .ui_edge_stretch = BbDisplay::NonNative(),
        // bbport BB_FS_CONTRACT=0: fragment shaders exact as before (part of the cache's profile).
        .fragment_contraction = [] {
            const char* env = std::getenv("BB_FS_CONTRACT");
            return !(env && env[0] == '0');
        }(),
    };
    // bbport BB_UBO=1: constant buffers as uniform buffers. Uniform buffers need std430 blocks,
    // a 64 KiB range, and an offset alignment the storage alignment the bindings use already
    // satisfies; never with paged buffers (their descriptor is a storage page table record).
    // The uniform offset alignment is met by binding at it and adding the rest in the shader
    // (DefineBufferProperties): a power of two under 256, the push data's 8 bits per offset.
    const vk::DeviceSize uniform_align = instance.UniformMinAlignment();
    const vk::DeviceSize storage_align = instance.StorageMinAlignment();
    const char* why_not_uniform = [&]() -> const char* {
        // Off unless BB_UBO=1: on the Thor (Turnip, Adreno 740) it cost frames standing at one
        // spot (32.8 against 34.5 FPS with storage buffers).
        const char* env = std::getenv("BB_UBO");
        if (!(env && env[0] == '1')) {
            return "BB_UBO=1 turns it on";
        }
        if (!instance.IsUniformBufferStandardLayoutSupported()) {
            return "no uniformBufferStandardLayout";
        }
        if (instance.MaxUniformBufferRange() < 65536) {
            return "uniform range under 64 KiB";
        }
        if (uniform_align == 0 || uniform_align >= 256 || (uniform_align & (uniform_align - 1))) {
            return "uniform offset alignment";
        }
        if (profile.paged_buffers) {
            return "paged buffers (BB_LAYER_MEMORY)";
        }
        return nullptr;
    }();
    profile.uniform_constant_buffers = why_not_uniform == nullptr;
    std::printf("GPU: constant buffers as uniform buffers: %s%s (BB_UBO; uniform range %llu, "
                "alignment uniform %llu storage %llu); fragment FMA fusion %s (BB_FS_CONTRACT)\n",
                profile.uniform_constant_buffers ? "on" : "off: ",
                why_not_uniform ? why_not_uniform : "",
                (unsigned long long)instance.MaxUniformBufferRange(),
                (unsigned long long)uniform_align, (unsigned long long)storage_align,
                profile.fragment_contraction ? "on" : "off");

    // bbport: several pipeline compiles at once lose the device on Turnip: one at a time there.
    serialize_compiles = instance.GetDriverID() == vk::DriverId::eMesaTurnip;
    gpl = std::make_unique<GplLibraries>(instance.IsGraphicsPipelineLibrarySupported());
    if (gpl->Enabled()) {
        std::printf("GPU: pipeline libraries on (BB_GPL): new pipelines link from parts of earlier ones\n");
    }
    gpl_precompile = std::make_unique<GplPrecompile>(GplPrecompileConfig::FromEnv());
    if (gpl_precompile->Config().enabled && !gpl->Enabled()) {
        std::printf("GPU: shader precompilation (BB_SHADER_PRECOMPILE) off: it needs pipeline "
                    "libraries (BB_GPL=1 on a driver that has them)\n");
        gpl_precompile = std::make_unique<GplPrecompile>(GplPrecompileConfig{});
    }

    // bbport: the driver's pipeline cache is made first, with what the last session saved, so the
    // preloads below (WarmUp) and every later compile find the driver's work in it. Upstream made
    // it empty after WarmUp: preloads went without a cache, and the vendor driver compiled every
    // pipeline anew at every start.
    {
        const std::vector<u8> initial = LoadDriverCache(instance);
        BbFpEnv::HostFpEnv fp_env;
        auto [cache_result, cache] = instance.GetDevice().createPipelineCacheUnique(
            {.initialDataSize = initial.size(), .pInitialData = initial.data()});
        if (cache_result != vk::Result::eSuccess && !initial.empty()) {
            std::printf("GPU: the driver refused the saved pipeline cache (%s), starting empty\n",
                        vk::to_string(cache_result).c_str());
            auto empty = instance.GetDevice().createPipelineCacheUnique({});
            cache_result = empty.result;
            cache = std::move(empty.value);
        }
        ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
                   vk::to_string(cache_result));
        pipeline_cache = std::move(cache);
    }
    WarmUp();
    if (EmulatorSettings.IsPipelineCacheEnabled()) {
        driver_cache_saver = std::make_unique<DriverCacheSaver>(instance, *pipeline_cache);
    }
}


PipelineCache::~PipelineCache() {
    // bbport: the compilers stop first (each finishes the pipeline it is on); then what was made
    // since the last save is saved (the saver handles a waiting request before it stops).
    if (gpl_precompile) {
        gpl_precompile->Stop(); // its next job is not queued again
    }
    compiler.reset();
    if (driver_cache_saver &&
        (save_scheduled || compiled_since_save.load(std::memory_order_relaxed) > 0)) {
        RequestCacheSave();
    }
}

void PipelineCache::ResetDriverCache() {
    std::error_code ec;
    std::filesystem::remove(CacheFile("-driver.vkpc"), ec);
    BbFpEnv::HostFpEnv fp_env;
    auto [result, cache] = instance.GetDevice().createPipelineCacheUnique({});
    if (result == vk::Result::eSuccess) {
        pipeline_cache = std::move(cache);
    }
}

// bbport: shader/pipeline compile time on the GPU thread, reported by BB_FRAME_STATS.
std::atomic<u64> g_bb_compile_ns;
std::atomic<u32> g_bb_compiles;
namespace {
struct CompileTimer {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CompileTimer() {
        g_bb_compile_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - start)
                                   .count());
        ++g_bb_compiles;
    }
};
} // namespace

// bbport: programs that are not whole in the CPU's view (upstream bloodborne_pc 0.6, #144, #165):
// the game copies some programs into place with the GPU (DMA), which in copy mode reaches the
// game's memory only when read back, or the memory was reused. The header search found the next
// program's header (or none: an assertion) and the translator decoded garbage (decode.cpp
// assertions): the game ended with code 23 while areas streamed in. Now what the GPU wrote there is
// read back once, and a draw whose program still is not one is skipped.
bool PipelineCache::SyncProgramMemory(VAddr address, u64 size) {
    if (!program_memory_sync) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (const auto tried = program_sync_tried.find(address);
        tried != program_sync_tried.end() && now - tried->second < std::chrono::milliseconds(100)) {
        return false;
    }
    if (program_sync_tried.size() >= 4096) {
        program_sync_tried.clear();
    }
    program_sync_tried[address] = now;
    program_memory_sync(address, size);
    return true;
}

bool PipelineCache::LooksLikeProgram(const u32* code, Shader::HwStage stage, bool may_sync) {
    // Its header where its first instruction says: a header found further on (the search) may be
    // the next program's while this one is still being copied in.
    if (AmdGpu::DirectBinaryInfo(code)) {
        return true;
    }
    const u32 first = code[0];
    if (may_sync && SyncProgramMemory(reinterpret_cast<VAddr>(code), 0x10000)) {
        if (AmdGpu::DirectBinaryInfo(code)) {
            static std::atomic<u32> told{0};
            if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_INFO(Render_Vulkan, "stage {} program at {} arrived from the GPU's writes",
                         u32(stage), fmt::ptr(code));
            }
            return true;
        }
        // Read back and still no header in place: a program laid out differently (the header
        // searched for, as before), else not a program.
        if (first == 0xBEEB03FF && code[0] == 0xBEEB03FF && AmdGpu::FindBinaryInfo(code)) {
            return true;
        }
    }
    static std::atomic<u32> reported{0};
    if (may_sync && reported.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_WARNING(Render_Vulkan,
                    "stage {} program at {} is not a whole program ({:#010x} {:#010x} {:#010x} "
                    "{:#010x}): draw skipped",
                    u32(stage), fmt::ptr(code), code[0], code[1], code[2], code[3]);
    }
    return false;
}

bool PipelineCache::ProgramDecodes(const Shader::ShaderParams& params, Shader::HwStage stage) {
    size_t bad = 0;
    if (Shader::Gcn::ProgramDecodes(params.code, &bad)) {
        return true;
    }
    const u32 word = params.code[bad];
    const bool synced = SyncProgramMemory(params.Base(), params.code.size_bytes());
    const bool decodes = synced && Shader::Gcn::ProgramDecodes(params.code, &bad);
    static std::atomic<u32> reported{0};
    if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_WARNING(Render_Vulkan,
                    "stage {} program {:#x} at {:#x} ({} bytes): word {:#010x} at dword {} does not "
                    "decode; {}",
                    u32(stage), params.hash, params.Base(), params.code.size_bytes(), word, bad,
                    decodes ? "decodes after reading back what the GPU wrote"
                            : "draw skipped");
    }
    return decodes;
}

bool PipelineCache::PrepareGraphicsPipeline(PipelineSelection& worker_sel) {
    // Tessellation stages read constant buffers from memory at selection time: not prepared.
    if (worker_sel.regs->stage_enable.hs_en) {
        return false;
    }
    return RefreshGraphicsKey(worker_sel) && !worker_sel.worker->failed;
}

const GraphicsPipeline* PipelineCache::TryPreparedPipeline(const PreparedDraw& prepared) {
    if (prepared.state.load(std::memory_order_acquire) != PreparedDraw::Ready ||
        prepared.reg_checksum != liverpool->gfx_reg_checksum) {
        return nullptr;
    }
    // Same registers; the stage programs and their flattened user data (which also covers
    // everything read from guest memory for the specialization) must match as well. This is
    // the per-stage work GetProgram does on the regular path.
    const auto& regs = liverpool->regs;
    for (u32 i = 0; i < prepared.num_stages; ++i) {
        const auto& stage = prepared.stages[i];
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(stage.hw_stage));
        // bbport: not a whole program now: the regular path decides (LooksLikeProgram).
        if (!pgm || !pgm->Address<u32*>() || !AmdGpu::DirectBinaryInfo(pgm->Address<u32*>())) {
            return nullptr;
        }
        const auto params = AmdGpu::GetParams(*pgm);
        if (params.hash != stage.hash) {
            return nullptr;
        }
        auto& info = const_cast<Program*>(stage.program)->info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        if (info.pgm_base != stage.pgm_base || info.flattened_ud_buf.size() != stage.flat_size ||
            std::memcmp(info.flattened_ud_buf.data(), stage.flat,
                        stage.flat_size * sizeof(u32)) != 0) {
            return nullptr;
        }
    }
    auto it = graphics_pipelines.find(prepared.key);
    // 332a775: a pipeline the driver rejected has no handle; the draw is skipped.
    if (it == graphics_pipelines.end() || !it->second || !it->second->Handle()) {
        return nullptr;
    }
    if (it->second->bb_fast_linked) {
        ResolveLinked(prepared.key, it.value());
    }
    it->second->bb_used = true;
    return it->second.get();
}

namespace {
/// bbport BB_ASYNC_PIPELINES: per render target (its address), how many frames in a row draws
/// went to it. Only the GPU thread (pipeline selection) touches it.
struct TargetStreak {
    u32 last_frame = ~0u;
    u32 frames = 0;
};
std::unordered_map<u64, TargetStreak> target_streaks;

/// The draw's render target: its first color buffer written, else its depth buffer, else 0.
u64 DrawTarget(const AmdGpu::Regs& regs) {
    if (regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable) {
        for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
            if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) {
                return regs.color_buffers[cb].Address();
            }
        }
    }
    return regs.depth_buffer.DepthValid() ? regs.depth_buffer.DepthAddress() : 0;
}

/// Counts the frames in a row a target is drawn to (once per frame and target).
void NoteDrawTarget(const AmdGpu::Regs& regs) {
    static u64 last_target = 0;
    static u32 last_frame = ~0u;
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 target = DrawTarget(regs);
    if (target == 0 || (target == last_target && frame == last_frame)) {
        return;
    }
    last_target = target;
    last_frame = frame;
    auto& streak = target_streaks[target];
    if (streak.last_frame != frame) {
        streak.frames = streak.last_frame + 1 == frame ? streak.frames + 1 : 1;
        streak.last_frame = frame;
    }
}
} // namespace

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params,
                                                           const PreparedDraw* prepared,
                                                           bool indirect) {
    used_prepared = nullptr;
    NoteFrameForCache();
    NoteDrawTarget(liverpool->regs);
    if (prepared) {
        if (const auto* pipeline = TryPreparedPipeline(*prepared)) {
            used_prepared = prepared;
            return pipeline;
        }
    }
    // bbport BB_PIPELINE_MEMO (upstream 0.8, from bine): the previous selection for these
    // registers while it holds (vk_pipeline_select_memo.cpp); =2 makes the full one too and
    // compares. Without dynamic vertex input the key is specialized on the vertex attributes'
    // formats read through user data (the specialization check does not compare them), so there
    // the full selection is used; indirect draws take it too (their parameters are in the key).
    const bool remember = select_regs && !indirect && instance.IsVertexInputDynamicState();
    sel.draw_indirect_params = params;
    const GraphicsPipeline* fast = remember ? TryRememberedSelection() : nullptr;
    if (fast && RegsState::Mode() != 2) {
        return fast;
    }
    if (!RefreshGraphicsKey(sel)) {
        if (fast && remembered_mismatches++ < 16) {
            std::printf("Pipeline selection check: remembered %p, the full selection none\n",
                        (const void*)fast);
        }
        return nullptr;
    }
    if (auto found = graphics_pipelines.find(sel.graphics_key); found != graphics_pipelines.end()) {
        // A pipeline the driver rejected has no handle: the draw is skipped. It stays in the
        // map, so the key is not compiled again (upstream 0.8, 332a775 by Pablo Souza).
        if (!found->second->Handle()) {
            return nullptr;
        }
        if (found->second->bb_fast_linked) {
            ResolveLinked(sel.graphics_key, found.value());
        }
        found->second->bb_used = true;
        if (fast && fast != found->second.get() && remembered_mismatches++ < 16) {
            std::printf("Pipeline selection check: remembered %p, full selection %p\n",
                        (const void*)fast, (const void*)found->second.get());
        }
        if (remember) {
            RememberSelection(found->second.get());
        }
        return found->second.get();
    }
    // bbport BB_ASYNC_PIPELINES: being compiled on a worker, or to be; or a background preload.
    const bool skippable = AsyncSkippable(sel, indirect);
    if (const auto pending = pending_graphics.find(sel.graphics_key); pending != pending_graphics.end()) {
        const std::shared_ptr<PendingPipeline> job = pending->second;
        if (!job->IsDone()) {
            if (skippable) {
                // A background preload still queued behind others goes to the front.
                if (job->preloaded && !job->claimed.load(std::memory_order_relaxed) &&
                    !job->promoted.exchange(true, std::memory_order_relaxed)) {
                    Compiler().Submit([job] { job->TryRun(); });
                }
                ++async_skipped;
                return nullptr; // drawn from the frame its pipeline is ready
            }
            // A pass that is not drawn every frame needs it now: built here unless a worker has
            // started it (then the wait is that compile's rest, not the queue before it).
            const auto start = std::chrono::steady_clock::now();
            if (!job->TryRun()) {
                job->Wait();
            }
            g_bb_compile_ns += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - start)
                                       .count());
            ++async_waited;
        }
        pending_graphics.erase(sel.graphics_key);
        if (const auto* pipeline = FinishPipeline(sel.graphics_key, *job)) {
            return pipeline;
        }
        if (graphics_pipelines.contains(sel.graphics_key)) {
            return nullptr; // rejected by the driver (332a775): kept without a handle, skipped
        }
        // A preload the driver rejected: compiled anew below.
    }
    // bbport: linked from libraries when its parts exist; else their libraries are built for the
    // pipelines that will share them (vk_gpl.h).
    if (gpl->Enabled() &&
        GraphicsPipeline::GplEligible(instance, sel.graphics_key, sel.infos)) {
        if (const auto* linked = TryFastLink()) {
            return linked;
        }
        QueueLibraries();
    }
    if (skippable) {
        auto job = std::make_shared<PendingPipeline>();
        job->modules = sel.modules;
        job->build = [this, key = sel.graphics_key, infos = sel.infos,
                      runtime_infos = sel.runtime_infos, fetch = sel.fetch_shader,
                      modules = sel.modules,
                      image_bindings = GraphicsPipeline::ImageBindingCounts(sel.infos)](
                         GraphicsPipeline::SerializationSupport& sdata) mutable {
            const auto start = std::chrono::steady_clock::now();
            std::unique_ptr<GraphicsPipeline> pipeline;
            {
                CompileGuard guard{*this};
                pipeline = std::make_unique<GraphicsPipeline>(
                    instance, scheduler, desc_heap, profile, key, *pipeline_cache, infos,
                    runtime_infos, fetch, modules, sdata, false, image_bindings);
            }
            NoteCompiled(std::chrono::steady_clock::now() - start);
            return pipeline;
        };
        pending_graphics.emplace(sel.graphics_key, job);
        ++async_started;
        ++g_bb_compiles;
        Compiler().Submit([job] { job->TryRun(); });
        sel.fetch_shader.reset();
        return nullptr;
    }
    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
        CompileTimer timer;
        const auto start = std::chrono::steady_clock::now();

        GraphicsPipeline::SerializationSupport sdata{};
        {
            CompileGuard guard{*this};
            it.value() = std::make_unique<GraphicsPipeline>(
                instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache,
                sel.infos, sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, false);
        }
        NoteCompiled(std::chrono::steady_clock::now() - start);
        if (!it->second->Handle()) {
            // Rejected by the driver (332a775): not written to the pipeline store, so the next
            // start does not preload it; kept in the map, so its draws are skipped at once.
            sel.fetch_shader.reset();
            return nullptr;
        }

        RegisterPipelineData(sel.graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (sel.infos[stage]) {
                    auto& m = sel.modules[stage];
                    module_related_pipelines[m].emplace_back(sel.graphics_key);
                }
            }
        }
        sel.fetch_shader.reset();
    }
    if (!it->second->Handle()) {
        return nullptr; // rejected by the driver (332a775)
    }
    it->second->bb_used = true;
    return it->second.get();
}

const GraphicsPipeline* PipelineCache::FinishPipeline(const GraphicsPipelineKey& key,
                                                      PendingPipeline& job) {
    if (!job.pipeline) {
        return nullptr;
    }
    if (!job.pipeline->Handle()) {
        // Rejected by the driver (332a775): kept without a handle, not stored, draws skipped.
        graphics_pipelines[key] = std::move(job.pipeline);
        return nullptr;
    }
    if (!job.preloaded) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(key);
        RegisterPipelineData(key, pipeline_hash, job.sdata);
        ++num_new_pipelines;
        if (EmulatorSettings.IsShaderCollect()) {
            for (const vk::ShaderModule module : job.modules) {
                if (module) {
                    module_related_pipelines[module].emplace_back(key);
                }
            }
        }
    }
    auto& slot = graphics_pipelines[key];
    if (slot) {
        ForgetRemembered(); // replaced: remembered selections may name the old pipeline
    }
    slot = std::move(job.pipeline);
    slot->bb_used = true;
    return slot.get();
}

void PipelineCache::AddWarmJob(GraphicsPipeline::SerializationSupport&& sdata) {
    if (graphics_pipelines.contains(sel.graphics_key) ||
        pending_graphics.contains(sel.graphics_key)) {
        return; // the same pipeline twice in the store
    }
    // bbport BB_SHADER_PRECOMPILE=1: its libraries too (vk_gpl_precompile.h), from the store's state.
    if (gpl_precompile->Collecting() && gpl->Enabled() &&
        GraphicsPipeline::GplEligible(instance, sel.graphics_key, sel.infos)) {
        gpl_precompile->Add(std::hash<GraphicsPipelineKey>{}(sel.graphics_key),
                            [build = SelectionBuild(true, GplMode::Libraries), sd = sdata]() mutable {
                                build(sd);
                            });
    }
    auto job = std::make_shared<PendingPipeline>();
    job->preloaded = true;
    job->sdata = std::move(sdata);
    job->modules = sel.modules;
    job->build = [this, key = sel.graphics_key, infos = sel.infos,
                  runtime_infos = sel.runtime_infos, fetch = sel.fetch_shader,
                  modules = sel.modules,
                  image_bindings = GraphicsPipeline::ImageBindingCounts(sel.infos)](
                     GraphicsPipeline::SerializationSupport& sd) mutable {
        const auto start = std::chrono::steady_clock::now();
        std::unique_ptr<GraphicsPipeline> pipeline;
        {
            CompileGuard guard{*this};
            pipeline = std::make_unique<GraphicsPipeline>(instance, scheduler, desc_heap, profile,
                                                          key, *pipeline_cache, infos,
                                                          runtime_infos, fetch, modules, sd, true,
                                                          image_bindings);
        }
        NoteCompiled(std::chrono::steady_clock::now() - start);
        return pipeline;
    };
    pending_graphics.emplace(sel.graphics_key, job);
    warm_jobs.push_back({sel.graphics_key, std::move(job),
                         std::hash<GraphicsPipelineKey>{}(sel.graphics_key)});
}

void PipelineCache::DiscardPreloaded() {
    gpl_precompile->Clear();
    warm_jobs.clear();
    pending_graphics.clear(); // only preloads exist while warming up
}

bool PipelineCache::StartWarmJobs() {
    if (warm_jobs.empty()) {
        return true;
    }
    // The pipelines drawn with in the last session, in that order, are built now; the rest go to
    // the background compiler, and a draw that needs one before it is done gets it at once
    // (GetGraphicsPipeline). Without such a list (the first start), all are built now, as before.
    previous_recent = LoadRecent();
    tsl::robin_map<u64, size_t> rank;
    for (size_t i = 0; i < previous_recent.size(); ++i) {
        rank.emplace(previous_recent[i], i);
    }
    std::vector<WarmJob*> now_jobs, later;
    for (auto& warm : warm_jobs) {
        (previous_recent.empty() || rank.contains(warm.hash) ? now_jobs : later).push_back(&warm);
    }
    if (!rank.empty()) {
        std::ranges::sort(now_jobs, {}, [&](const WarmJob* w) { return rank.at(w->hash); });
    }

    const auto start = std::chrono::steady_clock::now();
    const u32 threads = std::clamp<u32>(WarmupThreads(instance), 1u,
                                        u32(std::max<size_t>(now_jobs.size(), 1)));
    std::atomic<size_t> next{0};
    const auto work = [&] {
        for (;;) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= now_jobs.size()) {
                return;
            }
            now_jobs[i]->job->TryRun();
        }
    };
    std::vector<std::thread> helpers;
    for (u32 t = 1; t < threads; ++t) {
        helpers.emplace_back([&] {
            Common::SetCurrentThreadName("bb:PsoWarm");
            work();
        });
    }
    {
        BbFpEnv::HostFpEnv fp_env;
        work();
    }
    for (auto& helper : helpers) {
        helper.join();
    }

    u32 rejected = 0;
    for (WarmJob* warm : now_jobs) {
        pending_graphics.erase(warm->key);
        if (!warm->job->pipeline) {
            ++rejected;
            continue;
        }
        graphics_pipelines[warm->key] = std::move(warm->job->pipeline);
        ForgetRemembered();
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    if (rejected) {
        LOG_WARNING(Render, "Pipeline cache: the driver rejected {} preloaded pipelines", rejected);
        return false;
    }
    for (WarmJob* warm : later) {
        Compiler().Submit([job = warm->job] { job->TryRun(); }, true);
    }
    std::printf("GPU: warm-up built %zu pipelines in %lld ms on %u thread%s%s; %zu more in the "
                "background (BB_WARMUP_THREADS)\n",
                now_jobs.size(), (long long)ms, threads, threads == 1 ? "" : "s",
                previous_recent.empty() ? " (no recent list yet: all of them)" : "", later.size());
    std::fflush(stdout);
    warm_jobs.clear();
    StartGplPrecompile();
    return true;
}

void PipelineCache::StartGplPrecompile() {
    // bbport BB_SHADER_PRECOMPILE=1 (vk_gpl_precompile.h): after the warm-up, so the pipelines the
    // game draws first are whole before any library is built.
    if (!gpl_precompile->Collecting() || !gpl->Enabled()) {
        return;
    }
    if (gpl_precompile->Plan(previous_recent) == 0) {
        std::printf("GPU: shader precompilation (BB_SHADER_PRECOMPILE): no stored pipeline can be "
                    "made of libraries\n");
        std::fflush(stdout);
        gpl_precompile->Clear();
        return;
    }
    GplPrecompile::Hooks hooks{};
    hooks.library_count = [this] { return gpl->Count(); };
    hooks.valid = [this, generation = gpl->Generation()] {
        return gpl->Enabled() && gpl->Generation() == generation;
    };
    if (gpl_precompile->Config().sync) {
        // Before the game starts; on Turnip still one compile at a time (CompileGuard).
        BbFpEnv::HostFpEnv fp_env;
        gpl_precompile->RunSync(serialize_compiles ? 1u : WarmupThreads(instance), std::move(hooks));
        return;
    }
    // One pipeline per background job: never ahead of a compile a draw waits for.
    hooks.submit = [compiler = &Compiler()](std::function<void()> job) {
        compiler->Submit(std::move(job), true);
    };
    gpl_precompile->StartAsync(std::move(hooks));
}

PipelineCache::SelectionBuildFn PipelineCache::SelectionBuild(bool preloading, GplMode mode) {
    return [this, key = sel.graphics_key, infos = sel.infos, runtime_infos = sel.runtime_infos,
            fetch = sel.fetch_shader, modules = sel.modules,
            image_bindings = GraphicsPipeline::ImageBindingCounts(sel.infos), preloading,
            mode](GraphicsPipeline::SerializationSupport& sdata) mutable {
        const auto start = std::chrono::steady_clock::now();
        std::unique_ptr<GraphicsPipeline> pipeline;
        {
            CompileGuard guard{*this};
            pipeline = std::make_unique<GraphicsPipeline>(
                instance, scheduler, desc_heap, profile, key, *pipeline_cache, infos, runtime_infos,
                fetch, modules, sdata, preloading, image_bindings, mode, gpl.get());
        }
        NoteCompiled(std::chrono::steady_clock::now() - start);
        return pipeline;
    };
}

void PipelineCache::ResolveLinked(const GraphicsPipelineKey& key,
                                  std::unique_ptr<GraphicsPipeline>& slot) {
    // The optimized build of a linked pipeline replaces it once it is done; the linked one is
    // kept a while for draws recorded with it (NoteFrameForCache frees it).
    const auto opt = optimizing.find(key);
    if (opt == optimizing.end()) {
        slot->bb_fast_linked = false;
        return;
    }
    if (!opt->second->IsDone()) {
        return;
    }
    const std::shared_ptr<PendingPipeline> job = opt->second;
    optimizing.erase(opt);
    if (!job->pipeline || !job->pipeline->Handle()) {
        slot->bb_fast_linked = false; // the linked one stays
        return;
    }
    retired.emplace_back(BbStats::frame_number.load(std::memory_order_relaxed), std::move(slot));
    slot = std::move(job->pipeline);
    ForgetRemembered();
}

const GraphicsPipeline* PipelineCache::TryFastLink() {
    GraphicsPipeline::SerializationSupport sdata{};
    std::unique_ptr<GraphicsPipeline> linked;
    {
        // Linking is a pipeline creation too: on Turnip not while a compile runs (the gate), but
        // the GPU thread does not wait for one either: then the regular path takes the draw.
        std::unique_lock gate{compile_gate, std::defer_lock};
        if (serialize_compiles && !gate.try_lock()) {
            return nullptr;
        }
        BbFpEnv::HostFpEnv fp_env;
        linked = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
            sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, false, std::span<const u32>{},
            GplMode::FastLink, gpl.get());
    }
    if (!linked->IsLinked()) {
        return nullptr;
    }
    const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
    RegisterPipelineData(sel.graphics_key, pipeline_hash, sdata);
    ++num_new_pipelines;
    if (EmulatorSettings.IsShaderCollect()) {
        for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
            if (sel.infos[stage]) {
                module_related_pipelines[sel.modules[stage]].emplace_back(sel.graphics_key);
            }
        }
    }
    // The optimized one, built like any new pipeline (a frame would otherwise wait for it).
    auto job = std::make_shared<PendingPipeline>();
    job->preloaded = true; // registered above
    job->modules = sel.modules;
    job->build = SelectionBuild(false, GplMode::None);
    optimizing.insert_or_assign(sel.graphics_key, job);
    Compiler().Submit([job] { job->TryRun(); });

    linked->bb_fast_linked = true;
    linked->bb_used = true;
    auto& slot = graphics_pipelines[sel.graphics_key];
    if (slot) {
        ForgetRemembered();
    }
    slot = std::move(linked);
    sel.fetch_shader.reset();
    return slot.get();
}

void PipelineCache::QueueLibraries() {
    Compiler().Submit(
        [build = SelectionBuild(false, GplMode::Libraries)]() mutable {
            GraphicsPipeline::SerializationSupport sdata{};
            build(sdata);
        },
        true);
}

bool PipelineCache::AsyncSkippable(const PipelineSelection& selection, bool indirect) {
    // Only a pass drawn every frame may go without a draw for a frame or two (its render target
    // drawn to in each of the last frames, below). A one-time render compiles at once, as during
    // loading screens (a frame of fewer than 300 draws before this one). The pipeline must not
    // depend on the draw's vertex buffers (VK_EXT_vertex_input_dynamic_state). A size rule (the
    // scene's, the output's) missed most passes: many set a 16384 scissor.
    static const bool enabled = [] {
        const char* env = std::getenv("BB_ASYNC_PIPELINES");
        return !(env && env[0] == '0');
    }();
    if (!enabled || !instance.IsVertexInputDynamicState() || !selection.regs) {
        return false;
    }
    static u32 frame_seen = ~0u;
    static u64 draws_at_start = 0, last_frame_draws = 0;
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 draws = BbStats::draws.load(std::memory_order_relaxed);
    if (frame != frame_seen) {
        last_frame_draws = draws - draws_at_start;
        draws_at_start = draws;
        frame_seen = frame;
        static u32 printed = 0;
        const u32 second = BbStats::coarse_second.load(std::memory_order_relaxed);
        if (async_started != 0 && second - printed >= 5) {
            printed = second;
            std::printf("GPU: %llu pipelines compiled in the background, %llu draws went without "
                        "theirs meanwhile, %llu waited for one\n",
                        (unsigned long long)async_started, (unsigned long long)async_skipped,
                        (unsigned long long)async_waited);
            async_started = async_skipped = async_waited = 0;
        }
    }
    if (last_frame_draws < 300) {
        return false;
    }
    // A full-screen pass (one triangle or quad: lighting, fog, post-processing) waits for its
    // pipeline: going without one for a frame left whole frames grey. So does an indirect draw
    // (its size unknown here). What may go without is geometry, which shows a frame later.
    constexpr u32 FullScreenIndices = 12;
    if (indirect || selection.regs->num_indices <= FullScreenIndices) {
        return false;
    }
    // A pass drawn every frame: its render target drawn to in each of the last 8 frames (the
    // scene, the output, shadow maps, half-size and depth-only passes alike). A one-time render
    // (a face baked for a character, a texture made once) goes to a target new or used now and
    // then: compiled at once, as before.
    constexpr u32 PerFrameStreak = 8;
    const u64 target = DrawTarget(*selection.regs);
    const auto streak = target_streaks.find(target);
    return target != 0 && streak != target_streaks.end() && streak->second.frames >= PerFrameStreak;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);
        CompileTimer timer;

        ComputePipeline::SerializationSupport sdata{};
        const auto start = std::chrono::steady_clock::now();
        {
            CompileGuard guard{*this};
            it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                           *pipeline_cache, compute_key,
                                                           *sel.infos[0], sel.modules[0], sdata,
                                                           false);
        }
        NoteCompiled(std::chrono::steady_clock::now() - start);
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = sel.modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    if (ShaderV2::ComputeOn(instance) && it->second->v2_code.empty()) {
        const auto params = AmdGpu::GetParams(liverpool->GetCsRegs());
        it->second->v2_code.assign(params.code.begin(), params.code.end());
    }
    return it->second.get();
}

bool PipelineCache::RefreshGraphicsKey(PipelineSelection& sel) {
    std::memset(&sel.graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // First pass to fill render target information needed by shader recompiler
    // (FillColorTargets; the remembered selection makes the same).
    const u32 num_bound = FillColorTargets(regs, key);

    // Only potentially animated G-buffer draws may use the extra motion attachment. The
    // ordinary stage variant is needed first to inspect the vertex shader's resources.
    const bool motion_possible = MotionPossible(regs, num_bound);
    sel.motion = false;

    // Compile and bind shader stages
    if (!RefreshGraphicsStages(sel)) {
        return false;
    }
    if (motion_possible) {
        const auto* vs = sel.infos[static_cast<u32>(Shader::SwStage::Vertex)];
        // Shaders with a bone palette, or BB_OBJECT_MOTION_ALL=1 (MotionWanted).
        sel.motion = MotionWanted(vs);
        // BB_MOTION_SELECT_LOG=1: each G-buffer vertex shader once, with its buffer sizes
        // and the selection, to find animated models that the size rule leaves out.
        static const bool select_log = [] {
            const char* value = std::getenv("BB_MOTION_SELECT_LOG");
            return value && value[0] == '1';
        }();
        if (select_log && vs) {
            std::string sizes;
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                sizes += fmt::format(" {}/{}", buffer.GetSize(), buffer.GetStride());
            }
            static std::mutex log_mutex;
            static std::unordered_set<u64> logged;
            std::scoped_lock lock{log_mutex};
            if (logged.insert(vs->pgm_hash ^ std::hash<std::string>{}(sizes)).second) {
                std::printf("Motion select: vs %016llx %s, buffers (size/stride):%s\n",
                            static_cast<unsigned long long>(vs->pgm_hash),
                            sel.motion ? "ON " : "off", sizes.c_str());
            }
        }
        if (sel.motion && !RefreshGraphicsStages(sel)) {
            return false;
        }
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    if (sel.motion) {
        constexpr u32 mv = Shader::MotionVectors::Output;
        key.motion_vectors = 1;
        key.mrt_mask |= 1u << mv;
        key.num_color_attachments = mv + 1;
        auto& color_buffer = key.color_buffers[mv];
        color_buffer.data_format = AmdGpu::DataFormat::Format32_32_32_32;
        color_buffer.num_format = AmdGpu::NumberFormat::Float;
        color_buffer.swizzle = AmdGpu::IdentityMapping;
        key.write_masks[mv] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        key.color_samples[mv] = 1;
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages(PipelineSelection& sel) {
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;
    sel.fetch_shader = std::nullopt;

    Shader::Backend::Bindings binding{};
    bool not_a_program = false; // bbport: a stage's program is not one (yet): the draw is skipped
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        // bbport: a whole program (and, for a geometry stage, the copy shader its runtime info
        // reads); new ones decode whole. A worker leaves such a draw to the GPU command thread.
        const auto not_one = [&] {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            not_a_program = true;
            if (sel.worker) {
                sel.worker->failed = true;
            }
            return false;
        };
        if (!LooksLikeProgram(pgm->Address<u32*>(), stage_in, !sel.worker) ||
            (stage_in == HwStage::Geometry &&
             (!regs.vs_program.Address<u32*>() ||
              !LooksLikeProgram(regs.vs_program.Address<u32*>(), HwStage::Vertex, !sel.worker)))) {
            return not_one();
        }
        const auto params = AmdGpu::GetParams(*pgm);
        if (!sel.worker && program_cache.find(params.hash) == program_cache.end() &&
            !ProgramDecodes(params, stage_in)) {
            return not_one();
        }
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader_;
        std::tie(sel.infos[stage_out_idx], sel.modules[stage_out_idx], fetch_shader_,
                 key.stage_hashes[stage_out_idx]) =
            GetProgram(sel, stage_in, stage_out, params, binding);
        if (!sel.infos[stage_out_idx]) {
            return not_one(); // its fetch shader is not one (GetProgram)
        }
        if (fetch_shader_) {
            sel.fetch_shader = fetch_shader_;
        }
        return true;
    };

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);

    const auto* fs_info = sel.infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }

    if (not_a_program) {
        return false;
    }
    const auto* vs_info = sel.infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && sel.fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : sel.fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    // bbport: as for the graphics stages (LooksLikeProgram, ProgramDecodes): skipped otherwise.
    if (!cs_pgm.Address<u32*>() || !LooksLikeProgram(cs_pgm.Address<u32*>(), HwStage::Compute, true)) {
        return false;
    }
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    if (program_cache.find(cs_params.hash) == program_cache.end() &&
        !ProgramDecodes(cs_params, HwStage::Compute)) {
        return false;
    }
    std::tie(sel.infos[0], sel.modules[0], sel.fetch_shader, compute_key.value) =
        GetProgram(sel, HwStage::Compute, SwStage::Compute, cs_params, binding);
    return sel.infos[0] != nullptr;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");
    CompileTimer timer;

    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");
    // bbport BB_SHADER_V2=shadow (upstream 0.8): the same program through translator v2, whose
    // module is validated and dropped. Off (the default): one cached flag test per compile.
    if (ShaderV2Shadow::Enabled()) {
        TryShaderV2Shadow(info, runtime_info, code);
    }

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    BbFpEnv::HostFpEnv fp_env; // bbport: drivers may compile at module creation already
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice());
    } else {
        module = CompileSPV(spv, instance.GetDevice());
    }

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::RegisterModuleSpirv(module, is_patched ? std::span<const u32>{*patch} : std::span<const u32>{spv},
                                name);
    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);

    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    return module;
}

void PipelineCache::TryShaderV2Shadow(const Shader::Info& info,
                                      const Shader::RuntimeInfo& runtime_info,
                                      std::span<const u32> code) {
    ShaderV2Shadow::StageState state;
    GcnV2::Spirv::VertexStageInfo vertex;
    GcnV2::Spirv::FragmentStageInfo fragment;
    if (info.hw_stage == HwStage::Vertex) {
        if (ShaderV2::BuildVertexStageInfo(
                info, runtime_info, profile,
                ShaderV2Shadow::ExportMapFromRuntimeInfo(runtime_info), vertex, state.refusal)) {
            state.vertex = &vertex;
            state.hash = ShaderV2::VertexStageHash(vertex);
        }
    } else if (info.hw_stage == HwStage::Fragment) {
        if (ShaderV2::BuildFragmentStageInfo(info, runtime_info, profile, fragment,
                                             state.refusal)) {
            state.fragment = &fragment;
            state.hash = ShaderV2::FragmentStageHash(fragment);
        }
    }
    const auto ops = instance.SubgroupSupportedStages();
    ShaderV2Shadow::Try(
        info.pgm_hash, runtime_info, code, state,
        {
            .min_subgroup_size = instance.MinSubgroupSize(),
            .max_subgroup_size = instance.MaxSubgroupSize(),
            .vertex_size64 = instance.IsSubgroupSize64Supported(vk::ShaderStageFlagBits::eVertex),
            .fragment_size64 =
                instance.IsSubgroupSize64Supported(vk::ShaderStageFlagBits::eFragment),
            .vertex_subgroup_ops = bool(ops & vk::ShaderStageFlagBits::eVertex),
            .fragment_subgroup_ops = bool(ops & vk::ShaderStageFlagBits::eFragment),
        });
}

PipelineCache::Result PipelineCache::GetProgram(PipelineSelection& sel, HwStage hw_stage,
                                                SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    auto runtime_info = BuildRuntimeInfo(sel, hw_stage, sw_stage);
    if (sel.worker) {
        // bbport: draw-preparation worker: look up only, with the worker's own Info copy.
        auto& worker = *sel.worker;
        std::shared_lock lk{programs_mutex};
        const auto found_program = program_cache.find(params.hash);
        if (found_program == program_cache.end() || !found_program->second->info_template) {
            worker.failed = true;
            return {};
        }
        const Program* program = found_program->second.get();
        auto [it_info, new_info] = worker.infos.try_emplace(program, *program->info_template);
        auto& info = it_info->second;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        // The walk of resource tables and the fetch shader parse read guest memory through
        // pointers in the registers; ahead of the GPU thread that memory may already be
        // reused. A fault returns here (runtime_fault_recover) and the draw is left to the GPU
        // thread. A jump out of the specialization leaks its partial allocations (rare).
        sigjmp_buf recover;
        if (sigsetjmp(recover, 0)) {
            worker.failed = true;
            return {};
        }
        runtime_fault_recover = &recover;
        info.RefreshFlatBuf();
        // bbport: a fetch shader that does not decode: the GPU command thread reads back what
        // the GPU wrote there, or skips the draw.
        if (info.has_fetch_shader &&
            !Shader::Gcn::FetchShaderDecodes(
                Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base))) {
            runtime_fault_recover = nullptr;
            worker.failed = true;
            return {};
        }
        auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
        runtime_fault_recover = nullptr;
        const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
        if (it == program->modules.end()) {
            worker.failed = true;
            return {};
        }
        info.AddBindings(binding);
        const size_t perm_idx = std::distance(program->modules.begin(), it);
        worker.stages.push_back(
            {program, params.hash, hw_stage, info.pgm_base, &info.flattened_ud_buf});
        return std::make_tuple(&info, it->module, it->spec.fetch_shader_data,
                               HashCombine(params.hash, perm_idx));
    }

    auto it_pgm = program_cache.find(params.hash); // this thread is the only writer
    if (it_pgm == program_cache.end()) {
        auto new_program = std::make_unique<Program>(hw_stage, sw_stage, params);
        auto start = binding;
        const auto module =
            CompileModule(new_program->info, runtime_info, params.code, 0, binding);
        auto spec = Shader::StageSpecialization(new_program->info, runtime_info, profile, start);
        const auto perm_hash = HashCombine(params.hash, 0);

        RegisterShaderMeta(new_program->info, spec.fetch_shader_data, spec, perm_hash, 0);
        new_program->AddPermut(module, std::move(spec));
        new_program->info_template = std::make_unique<Shader::Info>(new_program->info);
        Program* program = new_program.get();
        {
            std::unique_lock lk{programs_mutex};
            program_cache.emplace(params.hash, std::move(new_program));
        }
        return std::make_tuple(&program->info, module, program->modules[0].spec.fetch_shader_data,
                               perm_hash);
    }

    auto& program = it_pgm.value();
    if (!program->info_template) {
        // Programs loaded by the pipeline cache warm-up get their template on first use.
        std::unique_lock lk{programs_mutex};
        program->info_template = std::make_unique<Shader::Info>(program->info);
    }
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    info.RefreshFlatBuf();
    // bbport: the fetch shader it calls (through a pointer in its user data) decodes up to its
    // s_setpc_b64, or the draw is skipped (memory the game is still filling, or reused: the parse
    // asserted, or indexed past its table). Read back once first (LooksLikeProgram).
    if (info.has_fetch_shader) {
        const u32* fetch = Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base);
        if (!Shader::Gcn::FetchShaderDecodes(fetch)) {
            if (!fetch || !SyncProgramMemory(reinterpret_cast<VAddr>(fetch), 4096) ||
                !Shader::Gcn::FetchShaderDecodes(fetch)) {
                static std::atomic<u32> reported{0};
                if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan,
                                "program {:#x}: its fetch shader at {} does not decode: draw "
                                "skipped",
                                params.hash, fmt::ptr(fetch));
                }
                return {};
            }
        }
    }
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    // bbport: consecutive draws of a program almost always use the same permutation.
    auto it = program->last_used < program->modules.size() &&
                      program->modules[program->last_used].spec == spec
                  ? program->modules.begin() + program->last_used
                  : std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (it != program->modules.end()) {
        program->last_used = std::distance(program->modules.begin(), it);
    }
    if (it == program->modules.end()) {
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        module = CompileModule(new_info, runtime_info, params.code, perm_idx, binding);

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        std::unique_lock lk{programs_mutex};
        program->AddPermut(module, std::move(spec));
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    return std::make_tuple(&program->info, module,
                           program->modules[perm_idx].spec.fetch_shader_data, perm_hash);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    std::optional<vk::ShaderModule> new_module{};
    if (gpl) {
        if (gpl_precompile) {
            gpl_precompile->Stop(); // its builds hold module handles
        }
        gpl->Clear(); // libraries are keyed by module handle (vk_gpl.h)
        optimizing.clear(); // linked pipelines then stay as they are
    }
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
                ForgetRemembered();
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan
