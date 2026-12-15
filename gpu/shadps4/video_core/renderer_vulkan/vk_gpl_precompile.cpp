// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: pipeline-library precompilation (vk_gpl_precompile.h), after upstream bloodborne_pc 0.8's
// ShaderScanner (upstream 0.8, from bine).

#include "video_core/renderer_vulkan/vk_gpl_precompile.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace Vulkan {

namespace {

const char* DefaultGetEnv(const char* name) {
    return std::getenv(name);
}

bool EnvOn(GplPrecompileConfig::GetEnv get_env, const char* name) {
    const char* v = get_env(name);
    return v && v[0] == '1' && v[1] == '\0';
}

void EnvU32(GplPrecompileConfig::GetEnv get_env, const char* name, std::uint32_t& out) {
    const char* v = get_env(name);
    if (!v || !*v) {
        return;
    }
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(v, &end, 10);
    if (end == v || *end != '\0') {
        return; // not a number: the default stays
    }
    out = std::uint32_t(std::min<unsigned long long>(parsed, std::numeric_limits<std::uint32_t>::max()));
}

/// A field of a /proc file ("MemAvailable:   123456 kB"), in KiB; 0 when absent.
std::uint64_t ProcField(const char* path, const char* field) {
    FILE* f = std::fopen(path, "r");
    if (!f) {
        return 0;
    }
    char line[256];
    std::uint64_t value = 0;
    const std::size_t len = std::strlen(field);
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, field, len) == 0) {
            value = std::strtoull(line + len, nullptr, 10);
            break;
        }
    }
    std::fclose(f);
    return value;
}

} // namespace

GplPrecompileConfig GplPrecompileConfig::FromEnv(GetEnv get_env) {
    if (!get_env) {
        get_env = DefaultGetEnv;
    }
    GplPrecompileConfig c{};
    c.enabled = EnvOn(get_env, "BB_SHADER_PRECOMPILE") || EnvOn(get_env, "BB_SHADER_PRECOMPILE_GPL");
    c.sync = EnvOn(get_env, "BB_SHADER_PRECOMPILE_SYNC");
    EnvU32(get_env, "BB_SHADER_PRECOMPILE_MAX", c.max_pipelines);
    EnvU32(get_env, "BB_SHADER_PRECOMPILE_LIBS", c.max_libraries);
    EnvU32(get_env, "BB_SHADER_PRECOMPILE_SECONDS", c.seconds);
    EnvU32(get_env, "BB_SHADER_PRECOMPILE_MIN_FREE_MB", c.min_free_mb);
    return c;
}

std::uint64_t SystemAvailableMiB() {
    return ProcField("/proc/meminfo", "MemAvailable:") / 1024;
}

std::uint64_t ProcessResidentMiB() {
    FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f) {
        return 0;
    }
    unsigned long long size = 0, resident = 0;
    const int n = std::fscanf(f, "%llu %llu", &size, &resident);
    std::fclose(f);
    if (n != 2) {
        return 0;
    }
#if defined(_WIN32)
    const unsigned long long page = 4096;
#else
    const long page_size = sysconf(_SC_PAGESIZE); // 4 or 16 KiB on arm64 phones
    const unsigned long long page = page_size > 0 ? (unsigned long long)page_size : 4096;
#endif
    return resident * page / (1024 * 1024);
}

const char* GplPrecompile::EndName(End end) {
    switch (end) {
    case End::None:
        return "running";
    case End::Done:
        return "done";
    case End::Libraries:
        return "library cap (BB_SHADER_PRECOMPILE_LIBS)";
    case End::Time:
        return "time budget (BB_SHADER_PRECOMPILE_SECONDS)";
    case End::Memory:
        return "low system memory (BB_SHADER_PRECOMPILE_MIN_FREE_MB)";
    case End::Stopped:
        return "stopped";
    }
    return "?";
}

void GplPrecompile::Add(std::uint64_t hash, Build build) {
    if (!Collecting()) {
        return;
    }
    items.push_back({hash, std::move(build), std::numeric_limits<std::size_t>::max()});
}

void GplPrecompile::Clear() {
    items.clear();
    items.shrink_to_fit();
}

std::size_t GplPrecompile::Plan(std::span<const std::uint64_t> recent) {
    const std::size_t collected = items.size();
    // The recent list is short (at most 4096): a map would cost more than it saves.
    std::vector<std::pair<std::uint64_t, std::size_t>> ranks;
    ranks.reserve(recent.size());
    for (std::size_t i = 0; i < recent.size(); ++i) {
        ranks.emplace_back(recent[i], i);
    }
    std::ranges::sort(ranks);
    std::size_t num_recent = 0;
    for (auto& item : items) {
        const auto it = std::ranges::lower_bound(ranks, std::pair{item.hash, std::size_t{0}});
        if (it != ranks.end() && it->first == item.hash) {
            item.rank = it->second;
            ++num_recent;
        }
    }
    std::ranges::stable_sort(items, {}, &Item::rank);
    if (config.max_pipelines != 0 && items.size() > config.max_pipelines) {
        items.erase(items.begin() + config.max_pipelines, items.end());
        items.shrink_to_fit(); // the closures of those not kept are freed now
    }
    std::scoped_lock lk{mutex};
    stats.collected = collected;
    stats.planned = items.size();
    stats.recent = std::min(num_recent, items.size());
    return items.size();
}

void GplPrecompile::Log(const std::string& line) {
    if (hooks.log) {
        hooks.log(line);
        return;
    }
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
}

void GplPrecompile::Begin() {
    // The budget counts from the first build: in the background, the stored pipelines not drawn
    // last session (StartWarmJobs) are queued before it.
    start = hooks.now();
    deadline = start + std::chrono::seconds(config.BudgetSeconds());
    std::scoped_lock lk{mutex};
    stats.libraries_before = hooks.library_count ? hooks.library_count() : 0;
    stats.resident_before_mib = hooks.resident_mib ? hooks.resident_mib() : 0;
}

GplPrecompile::End GplPrecompile::Check() {
    if (stop_requested.load(std::memory_order_acquire) || (hooks.valid && !hooks.valid())) {
        return End::Stopped;
    }
    if (config.max_libraries != 0 && hooks.library_count &&
        hooks.library_count() >= config.max_libraries) {
        return End::Libraries;
    }
    if (hooks.now() >= deadline) {
        return End::Time;
    }
    if (config.min_free_mb != 0 && hooks.available_mib) {
        const std::uint64_t available = hooks.available_mib();
        if (available != 0 && available < config.min_free_mb) { // 0: unknown (not Linux)
            return End::Memory;
        }
    }
    return End::None;
}

bool GplPrecompile::Step() {
    if (const End end = Check(); end != End::None) {
        std::uint8_t none = 0;
        end_reason.compare_exchange_strong(none, std::uint8_t(end), std::memory_order_acq_rel);
        return false;
    }
    const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
    if (i >= items.size()) {
        return false;
    }
    Build build = std::move(items[i].build);
    items[i].build = nullptr;
    if (build) {
        build();
    }
    built.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void GplPrecompile::Finish(End end) {
    if (const auto reason = End(end_reason.load(std::memory_order_acquire)); reason != End::None) {
        end = reason;
    }
    const auto now = hooks.now();
    Stats s;
    {
        std::scoped_lock lk{mutex};
        stats.built = built.load(std::memory_order_relaxed);
        stats.libraries_after = hooks.library_count ? hooks.library_count() : 0;
        stats.resident_after_mib = hooks.resident_mib ? hooks.resident_mib() : 0;
        stats.ms = std::chrono::duration<double, std::milli>(now - start).count();
        stats.end = end;
        s = stats;
    }
    items.clear();
    items.shrink_to_fit();
    finished.store(true, std::memory_order_release);
    char line[512];
    std::snprintf(line, sizeof(line),
                  "GPU: shader precompilation (BB_SHADER_PRECOMPILE, %s): libraries of %zu of %zu "
                  "pipelines (%zu planned, %zu recent) in %.0f ms: %zu libraries (%zu new), "
                  "resident %llu -> %llu MiB, available %llu MiB; ended: %s",
                  config.sync ? "before the game" : "background", s.built, s.collected, s.planned,
                  s.recent, s.ms, s.libraries_after,
                  s.libraries_after > s.libraries_before ? s.libraries_after - s.libraries_before
                                                         : std::size_t{0},
                  (unsigned long long)s.resident_before_mib,
                  (unsigned long long)s.resident_after_mib,
                  (unsigned long long)(hooks.available_mib ? hooks.available_mib() : 0),
                  EndName(s.end));
    Log(line);
}

void GplPrecompile::RunSync(std::uint32_t threads, Hooks hooks_) {
    hooks = std::move(hooks_);
    started = true;
    Begin();
    threads = std::clamp<std::uint32_t>(threads, 1u, std::uint32_t(std::max<std::size_t>(items.size(), 1)));
    const auto work = [this] {
        while (Step()) {
        }
    };
    std::vector<std::thread> helpers;
    for (std::uint32_t t = 1; t < threads; ++t) {
        helpers.emplace_back(work);
    }
    work();
    for (auto& helper : helpers) {
        helper.join();
    }
    Finish(End::Done);
}

void GplPrecompile::StartAsync(Hooks hooks_) {
    hooks = std::move(hooks_);
    started = true;
    char line[256];
    std::snprintf(line, sizeof(line),
                  "GPU: shader precompilation (BB_SHADER_PRECOMPILE): building the libraries of %zu "
                  "stored pipelines in the background (of %zu; max %u pipelines, %u libraries, %u s, "
                  "%u MiB free)",
                  items.size(), stats.collected, config.max_pipelines, config.max_libraries,
                  config.BudgetSeconds(), config.min_free_mb);
    Log(line);
    if (!hooks.submit) {
        Begin();
        Finish(End::Stopped);
        return;
    }
    hooks.submit([this] {
        Begin();
        AsyncStep();
    });
}

void GplPrecompile::AsyncStep() {
    // One pipeline per job, then back to the end of the background queue: the game's own compiles
    // (the urgent queue) and other background work go between them.
    if (!Step()) {
        Finish(End::Done);
        return;
    }
    if (stop_requested.load(std::memory_order_acquire)) {
        Finish(End::Stopped);
        return;
    }
    hooks.submit([this] { AsyncStep(); });
}

} // namespace Vulkan
