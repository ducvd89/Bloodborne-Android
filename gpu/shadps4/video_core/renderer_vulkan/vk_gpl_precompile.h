// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: pipeline-library precompilation (BB_SHADER_PRECOMPILE=1), after upstream bloodborne_pc
// 0.8's ShaderScanner GPL precompilation (upstream 0.8, from bine).
//
// Upstream scans the game's shader archives, translates every program with its own (v2) translator
// in a canonical state and builds a pre-rasterization or fragment library for each, keeping the
// SPIR-V in gpl_spirv_cache.bin. Our shaders are shadPS4's: a module depends on the draw's state
// (fetch shader, buffer and image sharps, export formats), so a program alone cannot be translated
// into the module a draw will ask for. What we have instead is the shader store: every pipeline
// drawn with before, with its modules' SPIR-V and its state (vk_pipeline_serialization.cpp). Those
// are the "observed states" (upstream's gpl_states.bin), and the store plays gpl_spirv_cache.bin.
//
// WarmUp builds the stored pipelines whole, so their parts never became libraries: a new pipeline
// made of known shaders (other blending, formats or topology) waited for a full compile. With this
// switch the four libraries of each stored pipeline that can be linked (vk_gpl.h) are built too:
// in the background on the compile queue, one at a time between the game's own compiles (default),
// or before the game starts (BB_SHADER_PRECOMPILE_SYNC=1). Parts shared by several pipelines are
// built once (GplLibraries::Claim). The driver's pipeline cache keeps the compiled libraries, so
// the next start builds them from it.
//
// Bounded for phones (8-16 GB shared by the CPU and the GPU): at most BB_SHADER_PRECOMPILE_MAX
// pipelines (most recently drawn first), BB_SHADER_PRECOMPILE_LIBS libraries in all, a time
// budget, and a floor on the system's available memory.
//
// This file has no Vulkan in it: the policy (order, caps, budget, statistics) is tested on the host
// (tests/test_gpl_precompile.cpp); vk_pipeline_cache.cpp gives it the builds and the hooks.

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace Vulkan {

struct GplPrecompileConfig {
    bool enabled = false;       ///< BB_SHADER_PRECOMPILE=1 (or upstream's BB_SHADER_PRECOMPILE_GPL=1)
    bool sync = false;          ///< BB_SHADER_PRECOMPILE_SYNC=1: before the game starts
    std::uint32_t max_pipelines = 1024; ///< BB_SHADER_PRECOMPILE_MAX (0: no cap)
    std::uint32_t max_libraries = 3072; ///< BB_SHADER_PRECOMPILE_LIBS (0: no cap)
    std::uint32_t seconds = 0;  ///< BB_SHADER_PRECOMPILE_SECONDS (0: 180 async, 30 sync)
    std::uint32_t min_free_mb = 1536; ///< BB_SHADER_PRECOMPILE_MIN_FREE_MB (0: no floor)

    using GetEnv = const char* (*)(const char*);
    static GplPrecompileConfig FromEnv(GetEnv get_env = nullptr);
    [[nodiscard]] std::uint32_t BudgetSeconds() const {
        return seconds != 0 ? seconds : (sync ? 30u : 180u);
    }
};

/// The system's available memory in MiB (/proc/meminfo MemAvailable), 0 when unknown.
std::uint64_t SystemAvailableMiB();
/// This process's resident memory in MiB (/proc/self/statm), 0 when unknown.
std::uint64_t ProcessResidentMiB();

class GplPrecompile {
public:
    using Build = std::function<void()>;

    enum class End : std::uint8_t { None, Done, Libraries, Time, Memory, Stopped };

    struct Hooks {
        std::function<std::size_t()> library_count; ///< libraries that exist now
        std::function<bool()> valid;                ///< false: stop (libraries off or cleared)
        std::function<std::uint64_t()> available_mib = SystemAvailableMiB;
        std::function<std::uint64_t()> resident_mib = ProcessResidentMiB;
        /// Async: queues a job behind the game's own compiles (the background queue).
        std::function<void(std::function<void()>)> submit;
        std::function<std::chrono::steady_clock::time_point()> now =
            [] { return std::chrono::steady_clock::now(); };
        std::function<void(const std::string&)> log; ///< null: stdout
    };

    struct Stats {
        std::size_t collected = 0; ///< eligible pipelines in the store
        std::size_t planned = 0;   ///< after the cap, recent first
        std::size_t recent = 0;    ///< of those, drawn in the last session
        std::size_t built = 0;     ///< pipelines whose libraries were made (or already existed)
        std::size_t libraries_before = 0, libraries_after = 0;
        std::uint64_t resident_before_mib = 0, resident_after_mib = 0;
        double ms = 0.0;
        End end = End::None;
    };

    explicit GplPrecompile(const GplPrecompileConfig& config_) : config{config_} {}

    [[nodiscard]] const GplPrecompileConfig& Config() const {
        return config;
    }
    [[nodiscard]] bool Collecting() const {
        return config.enabled && !started;
    }

    /// A stored pipeline whose libraries `build` makes; `hash` is its key's (the recent list's).
    void Add(std::uint64_t hash, Build build);
    /// The store was discarded: nothing collected is valid.
    void Clear();
    /// Orders by the last session's recent list (drawn ones first, in its order, then the rest in
    /// the store's order) and keeps max_pipelines. Returns the number kept.
    std::size_t Plan(std::span<const std::uint64_t> recent);

    /// Builds the plan now on `threads` threads (BB_SHADER_PRECOMPILE_SYNC=1).
    void RunSync(std::uint32_t threads, Hooks hooks);
    /// Starts building the plan one pipeline at a time through hooks.submit.
    void StartAsync(Hooks hooks);
    /// Stops at the next pipeline (shutdown, modules replaced). Safe from any thread.
    void Stop() {
        stop_requested.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool Finished() const {
        return finished.load(std::memory_order_acquire);
    }
    /// Valid once Finished().
    [[nodiscard]] Stats GetStats() const {
        std::scoped_lock lk{mutex};
        return stats;
    }
    [[nodiscard]] std::size_t Collected() const {
        return items.size();
    }

    static const char* EndName(End end);

private:
    struct Item {
        std::uint64_t hash;
        Build build;
        std::size_t rank; ///< position in the recent list, or SIZE_MAX
    };

    void Begin();
    /// The reason to stop before the next pipeline, or End::None.
    End Check();
    /// Builds the next pipeline's libraries; false when there is none or a limit is reached.
    bool Step();
    void Finish(End end);
    void AsyncStep();
    void Log(const std::string& line);

    GplPrecompileConfig config;
    Hooks hooks;
    std::vector<Item> items;
    std::atomic<std::size_t> next{0};
    std::atomic<std::size_t> built{0};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> finished{false};
    std::atomic<std::uint8_t> end_reason{0};
    bool started = false;
    std::chrono::steady_clock::time_point start{}, deadline{};
    mutable std::mutex mutex;
    Stats stats;
};

} // namespace Vulkan
