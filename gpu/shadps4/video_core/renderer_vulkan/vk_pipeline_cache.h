// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <deque>
#include <chrono>
#include <mutex>
#include <vector>
#include <functional>
#include <memory>
#include <unordered_map>
#include <shared_mutex>
#include <variant>
#include <boost/container/static_vector.hpp>
#include <tsl/robin_map.h>
#include "bb_host_fpenv.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_pipeline_select_memo.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
}

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Vulkan {

class Instance;
class Scheduler;
class ShaderCache;

struct Program {
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};
    size_t last_used = 0; ///< bbport: permutation of the previous lookup, compared first
    /// bbport: `info` as translated, for draw-preparation workers (they must not read `info`,
    /// whose user data the GPU thread rewrites every draw). Guarded by programs_mutex.
    std::unique_ptr<Shader::Info> info_template;

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec) {
        modules.emplace_back(module, std::move(spec));
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        modules[perm_idx] = {module, std::move(spec)};
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

} // namespace Vulkan

namespace AmdGpu {
union Regs;
}

namespace Vulkan {

/// bbport: state of one graphics/compute pipeline selection. The GPU thread owns one
/// (PipelineCache::sel); draw-preparation workers use their own with their register copies.
struct PipelineSelection {
    const AmdGpu::Regs* regs{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    GraphicsPipelineKey graphics_key{};
    bool motion = false;
    DrawIndirectParams draw_indirect_params{};
    struct PrepWorker* worker{}; ///< set: read-only selection for a draw-preparation worker
};

/// bbport: a draw-preparation worker's own program state (see vk_draw_prep.h).
struct PrepWorker {
    struct Stage {
        const Program* program;
        u64 hash;
        Shader::HwStage hw_stage;
        VAddr pgm_base;
        const std::vector<u32>* flat;
    };
    // Node-based: stages keep pointers to these Infos while later stages are inserted.
    std::unordered_map<const Program*, Shader::Info> infos;
    boost::container::static_vector<Stage, MaxShaderStages> stages;
    bool failed = false;
};

struct PreparedDraw;

class PipelineCompiler;
class DriverCacheSaver;
class GplPrecompile;

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    void WarmUp();
    void Sync();

    bool LoadComputePipeline(Serialization::Archive& ar);
    bool LoadGraphicsPipeline(Serialization::Archive& ar);
    bool LoadPipelineStage(Serialization::Archive& ar, size_t stage);

    /// `indirect`: the draw's arguments are in memory (bbport: never skipped while compiling).
    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {},
                                                const PreparedDraw* prepared = nullptr,
                                                bool indirect = false);

    /// bbport: worker side of draw preparation: selects the pipeline key for `sel.regs` without
    /// creating anything. False when a program or permutation does not exist yet.
    bool PrepareGraphicsPipeline(PipelineSelection& sel);

    /// bbport: GPU-thread side: the pipeline for a prepared draw after checking that registers
    /// and flattened user data match; null to take the regular path.
    const GraphicsPipeline* TryPreparedPipeline(const PreparedDraw& prepared);

    /// bbport: the prepared draw the last GetGraphicsPipeline used, or null (regular path).
    [[nodiscard]] const PreparedDraw* UsedPrepared() const noexcept {
        return used_prepared;
    }

    const ComputePipeline* GetComputePipeline();

    /// bbport BB_PIPELINE_MEMO: register blocks a packet carried to the recording thread (before
    /// it clears them): what the remembered selection compares (vk_pipeline_select_memo.h).
    void NoteRegsSent(const AmdGpu::RegDirty& dirty);
    /// The recording thread's registers were resynchronized: every register counts as changed.
    void ForgetSelection();

    using Result = std::tuple<const Shader::Info*, vk::ShaderModule,
                              std::optional<Shader::Gcn::FetchShaderData>, u64>;
    Result GetProgram(PipelineSelection& sel, Shader::HwStage stage, Shader::SwStage l_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    /// bbport: for the pipelines the rasterizer builds itself (vk_shader_v2_compute.h).
    DescriptorHeap& GetDescriptorHeap() {
        return desc_heap;
    }

    auto& GetProfile() const {
        return profile;
    }

    /// bbport: makes what the GPU wrote to [address, address + size) visible to the CPU (the
    /// rasterizer's: drain, finish, read back). Called on the GPU command thread for a program
    /// that is not whole in the CPU's view (a copy into place by the GPU).
    std::function<void(VAddr, u64)> program_memory_sync;

private:
    /// bbport: whether `code` is a whole program (its header where its first instruction says);
    /// `may_sync` (GPU command thread): what the GPU wrote there is read back once first.
    bool LooksLikeProgram(const u32* code, Shader::HwStage stage, bool may_sync);
    /// bbport: whether a new program decodes whole (else read back once and tried again).
    bool ProgramDecodes(const Shader::ShaderParams& params, Shader::HwStage stage);
    /// bbport: program_memory_sync, at most once per address every 100 ms. False: not tried.
    bool SyncProgramMemory(VAddr address, u64 size);
    std::unordered_map<VAddr, std::chrono::steady_clock::time_point> program_sync_tried;

    bool RefreshGraphicsKey(PipelineSelection& sel);
    bool RefreshGraphicsStages(PipelineSelection& sel);
    bool RefreshComputeKey();
    /// The key's color targets from the registers (what the fragment stage's runtime info
    /// takes); returns how many are bound.
    static u32 FillColorTargets(const AmdGpu::Regs& regs, GraphicsPipelineKey& key);
    /// Whether a G-buffer draw with these registers may write motion vectors, and whether its
    /// vertex stage `vs` (user data current) has a bone palette (RefreshGraphicsKey).
    static bool MotionPossible(const AmdGpu::Regs& regs, u32 num_bound);
    static bool MotionWanted(const Shader::Info* vs);

    /// bbport BB_PIPELINE_MEMO (upstream 0.8, from bine): direct draws' selections by the key of
    /// their registers, reused while their programs and specializations still hold
    /// (vk_pipeline_select_memo.cpp).
    struct RememberedSelection {
        struct Stage {
            Program* program;
            size_t perm;
            u64 hash;
            Shader::HwStage hw;
            Shader::SwStage sw;
        };
        RegsState::Key key{};
        GraphicsPipeline* pipeline = nullptr; ///< null: an empty slot
        u64 epoch = 0;                        ///< pipelines_epoch when it was remembered
        boost::container::static_vector<Stage, 2> stages;
        bool motion = false;
    };
    static constexpr size_t RememberedSlots = 4096;
    void InitRememberedSelection();
    const GraphicsPipeline* TryRememberedSelection();
    void RememberSelection(GraphicsPipeline* pipeline);
    /// A graphics pipeline was replaced or dropped: no remembered selection holds any more.
    void ForgetRemembered();
    void PrintRememberedStats();
    std::unique_ptr<RememberedSelection[]> remembered;
    std::unique_ptr<RegsState> select_regs;
    RegsState::Key select_key{}; ///< the key of the draw being selected
    u64 pipelines_epoch = 1;
    u64 remembered_hits = 0, remembered_misses = 0, remembered_mismatches = 0;
    std::array<u64, 11> remembered_why{}; ///< statistics: misses and refusals by reason

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    /// bbport BB_SHADER_V2=shadow (vk_shader_v2_shadow.h): the compiled program through
    /// translator v2; the result is dropped.
    void TryShaderV2Shadow(const Shader::Info& info, const Shader::RuntimeInfo& runtime_info,
                           std::span<const u32> code);
    const Shader::RuntimeInfo& BuildRuntimeInfo(PipelineSelection& sel, Shader::HwStage stage,
                                                Shader::SwStage l_stage);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

private:
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    /// bbport: exclusive for program/permutation insertions, shared for worker lookups.
    std::shared_mutex programs_mutex;
    u64 prepared_hits = 0, prepared_misses = 0;
    const PreparedDraw* used_prepared = nullptr;
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    PipelineSelection sel{}; ///< GPU thread selection state
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;

    /// bbport BB_ASYNC_PIPELINES: a new graphics pipeline of a pass drawn every frame is compiled
    /// on worker threads (PipelineCompiler) while its draws go without it for a frame or two,
    /// instead of the game standing still for the driver (18 ms a pipeline on a GTX 1060, 1-4 s
    /// hitches on a first session). Other passes (one-time renders) compile at once, as before.
    struct PendingPipeline;
    bool AsyncSkippable(const PipelineSelection& sel, bool indirect);
    const GraphicsPipeline* FinishPipeline(const GraphicsPipelineKey& key, PendingPipeline& job);
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<PendingPipeline>> pending_graphics;
    u64 async_started = 0, async_skipped = 0, async_waited = 0; ///< statistics
    PipelineCompiler& Compiler();

    /// bbport: pipeline creation (the driver's compile) on any thread: the host's FP environment,
    /// and one at a time where concurrent compiles lose the device (Turnip).
    class CompileGuard;
    bool serialize_compiles = false;
    std::mutex compile_gate;

    /// bbport: preloaded graphics pipelines (WarmUp): the ones drawn with in the last session are
    /// built before the game starts, on several threads; the rest in the background.
    struct WarmJob {
        GraphicsPipelineKey key;
        std::shared_ptr<PendingPipeline> job;
        u64 hash;
    };
    std::vector<WarmJob> warm_jobs; ///< collected while the store is read
    void AddWarmJob(GraphicsPipeline::SerializationSupport&& sdata); ///< `sel`'s pipeline
    bool StartWarmJobs(); ///< false: the driver rejected a preloaded pipeline (the cache is damaged)
    void DiscardPreloaded();

    /// bbport: the driver's own pipeline cache (vkGetPipelineCacheData) kept on disk next to the
    /// shader store, and the list of pipelines drawn with (the next warm-up's order). Saved by a
    /// worker some seconds after new pipelines were made (sooner after a slow one), checked once a
    /// frame by the GPU thread.
    void NoteFrameForCache();
    void RequestCacheSave();
    /// A damaged store is rebuilt: the driver's cache, which may be what the driver rejected,
    /// starts empty as well (and its file goes).
    void ResetDriverCache();
    void NoteCompiled(std::chrono::steady_clock::duration took);
    std::atomic<u32> compiled_since_save{0};
    std::atomic<bool> slow_compile{false};
    std::chrono::steady_clock::time_point save_at{}, last_save{};
    bool save_scheduled = false;
    u32 cache_check_frame = ~0u;
    std::vector<u64> previous_recent; ///< last session's list, kept below this session's
    std::unique_ptr<DriverCacheSaver> driver_cache_saver; ///< before the compiler: joined after it

    /// bbport: pipeline libraries (vk_gpl.h, BB_GPL=1). A new pipeline whose parts exist is linked
    /// from them (TryFastLink) and drawn at once; its optimized build replaces it when done.
    using SelectionBuildFn =
        std::function<std::unique_ptr<GraphicsPipeline>(GraphicsPipeline::SerializationSupport&)>;
    SelectionBuildFn SelectionBuild(bool preloading, GplMode mode);
    const GraphicsPipeline* TryFastLink();
    void ResolveLinked(const GraphicsPipelineKey& key, std::unique_ptr<GraphicsPipeline>& slot);
    void QueueLibraries();
    std::unique_ptr<GplLibraries> gpl; ///< before the compiler: its jobs use it
    /// bbport BB_SHADER_PRECOMPILE=1 (vk_gpl_precompile.h): the libraries of stored pipelines.
    std::unique_ptr<GplPrecompile> gpl_precompile; ///< before the compiler: its jobs use it
    void StartGplPrecompile();
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<PendingPipeline>> optimizing;
    /// Replaced fast-linked pipelines, kept until no recorded draw can still use them.
    std::deque<std::pair<u32, std::unique_ptr<GraphicsPipeline>>> retired;
    u64 gpl_logged_links = 0;

    std::unique_ptr<PipelineCompiler> compiler; ///< last: its threads are joined first
};

class PipelineCache::CompileGuard {
public:
    explicit CompileGuard(PipelineCache& cache)
        : lock{cache.compile_gate, std::defer_lock} {
        if (cache.serialize_compiles) {
            lock.lock();
        }
    }

private:
    BbFpEnv::HostFpEnv fp_env;
    std::unique_lock<std::mutex> lock;
};

} // namespace Vulkan
