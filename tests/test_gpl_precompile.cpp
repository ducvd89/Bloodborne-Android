// SPDX-License-Identifier: GPL-3.0-or-later
// Host test of the pipeline-library precompilation policy (vk_gpl_precompile.h): switches, order,
// caps, budget, memory floor, stop. Ported in spirit from upstream bloodborne_pc 0.8's
// tests/test_shader_scanner.cpp and tests/test_pipeline_gpl.cpp (upstream 0.8, from bine); those
// need upstream's v2 translator and a Vulkan device, this one needs neither.
//
// ninja -C out/gpu gpl-precompile-test && out/gpu/gpl-precompile-test

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "video_core/renderer_vulkan/vk_gpl_precompile.h"

using Vulkan::GplPrecompile;
using Vulkan::GplPrecompileConfig;

namespace {

int failures = 0;

void Expect(bool cond, std::string_view what) {
    if (!cond) {
        ++failures;
        std::fprintf(stderr, "FAIL: %.*s\n", int(what.size()), what.data());
    }
}

void ExpectEq(unsigned long long got, unsigned long long want, std::string_view what) {
    if (got != want) {
        ++failures;
        std::fprintf(stderr, "FAIL: %.*s: got %llu, want %llu\n", int(what.size()), what.data(), got,
                     want);
    }
}

std::map<std::string, std::string> g_env;
const char* FakeEnv(const char* name) {
    const auto it = g_env.find(name);
    return it == g_env.end() ? nullptr : it->second.c_str();
}

/// A fake clock, a fake library set and memory, and a record of the builds.
struct World {
    std::chrono::steady_clock::time_point t{};
    std::atomic<std::size_t> libraries{0};
    std::uint64_t available = 8192;
    std::vector<std::uint64_t> order;
    std::deque<std::function<void()>> queue;
    std::vector<std::string> logs;
    bool valid = true;
    std::chrono::milliseconds per_build{10};
    std::size_t libraries_per_build = 2;

    GplPrecompile::Hooks Hooks(bool async) {
        GplPrecompile::Hooks h{};
        h.library_count = [this] { return libraries.load(); };
        h.valid = [this] { return valid; };
        h.available_mib = [this] { return available; };
        h.resident_mib = [] { return std::uint64_t{100}; };
        h.now = [this] { return t; };
        h.log = [this](const std::string& line) { logs.push_back(line); };
        if (async) {
            h.submit = [this](std::function<void()> job) { queue.push_back(std::move(job)); };
        }
        return h;
    }
    GplPrecompile::Build BuildFor(std::uint64_t hash) {
        return [this, hash] {
            order.push_back(hash);
            libraries += libraries_per_build;
            t += per_build;
        };
    }
    /// Runs the queued jobs like the compile thread; false if more than `limit` ran.
    bool Drain(std::size_t limit = 100000) {
        std::size_t n = 0;
        while (!queue.empty()) {
            if (++n > limit) {
                return false;
            }
            auto job = std::move(queue.front());
            queue.pop_front();
            job();
        }
        return true;
    }
};

void Fill(GplPrecompile& p, World& w, std::uint64_t count) {
    for (std::uint64_t h = 1; h <= count; ++h) {
        p.Add(h, w.BuildFor(h));
    }
}

void TestConfig() {
    g_env.clear();
    GplPrecompileConfig c = GplPrecompileConfig::FromEnv(FakeEnv);
    Expect(!c.enabled, "off by default");
    Expect(!c.sync, "background by default");
    ExpectEq(c.max_pipelines, 1024, "default pipeline cap");
    ExpectEq(c.max_libraries, 3072, "default library cap");
    ExpectEq(c.BudgetSeconds(), 180, "default background budget");
    ExpectEq(c.min_free_mb, 1536, "default memory floor");

    g_env = {{"BB_SHADER_PRECOMPILE", "1"}, {"BB_SHADER_PRECOMPILE_SYNC", "1"},
             {"BB_SHADER_PRECOMPILE_MAX", "0"}, {"BB_SHADER_PRECOMPILE_LIBS", "500"},
             {"BB_SHADER_PRECOMPILE_MIN_FREE_MB", "x12"}};
    c = GplPrecompileConfig::FromEnv(FakeEnv);
    Expect(c.enabled && c.sync, "switches on");
    ExpectEq(c.max_pipelines, 0, "MAX=0: no cap (upstream's meaning)");
    ExpectEq(c.max_libraries, 500, "LIBS");
    ExpectEq(c.BudgetSeconds(), 30, "default budget before the game");
    ExpectEq(c.min_free_mb, 1536, "not a number: the default stays");

    g_env = {{"BB_SHADER_PRECOMPILE_GPL", "1"}, {"BB_SHADER_PRECOMPILE_SECONDS", "7"}};
    c = GplPrecompileConfig::FromEnv(FakeEnv);
    Expect(c.enabled, "upstream's name turns it on too");
    ExpectEq(c.BudgetSeconds(), 7, "SECONDS");

    g_env = {{"BB_SHADER_PRECOMPILE", "true"}};
    Expect(!GplPrecompileConfig::FromEnv(FakeEnv).enabled, "only =1 turns it on");
    g_env.clear();
}

GplPrecompileConfig On() {
    GplPrecompileConfig c{};
    c.enabled = true;
    return c;
}

void TestDisabledCollectsNothing() {
    World w;
    GplPrecompile p{GplPrecompileConfig{}};
    Expect(!p.Collecting(), "off: not collecting");
    Fill(p, w, 5);
    ExpectEq(p.Collected(), 0, "off: nothing collected");
}

void TestPlanOrderAndCap() {
    World w;
    GplPrecompileConfig c = On();
    c.max_pipelines = 4;
    GplPrecompile p{c};
    Fill(p, w, 8);
    const std::uint64_t recent[] = {7, 99, 3};
    ExpectEq(p.Plan(recent), 4, "capped to MAX");
    p.RunSync(1, w.Hooks(false));
    const std::vector<std::uint64_t> want{7, 3, 1, 2};
    Expect(w.order == want, "recent first in their order, then the store's");
    const auto s = p.GetStats();
    ExpectEq(s.collected, 8, "collected");
    ExpectEq(s.planned, 4, "planned");
    ExpectEq(s.recent, 2, "recent");
    ExpectEq(s.built, 4, "built");
    ExpectEq(s.libraries_after - s.libraries_before, 8, "new libraries");
    Expect(s.end == GplPrecompile::End::Done, "done");
    Expect(p.Finished(), "finished");
    Expect(!p.Collecting(), "not collecting once started");
    Expect(w.logs.size() == 1 && w.logs[0].find("libraries of 4 of 8 pipelines") != std::string::npos,
           "one summary line with the counts");
}

void TestLibraryCap() {
    World w;
    GplPrecompileConfig c = On();
    c.max_libraries = 5;
    GplPrecompile p{c};
    Fill(p, w, 10);
    p.Plan({});
    p.RunSync(1, w.Hooks(false));
    ExpectEq(w.order.size(), 3, "stops once 5 libraries exist (2 per pipeline)");
    Expect(p.GetStats().end == GplPrecompile::End::Libraries, "ended by the library cap");
}

void TestTimeBudget() {
    World w;
    GplPrecompileConfig c = On();
    c.seconds = 1;
    w.per_build = std::chrono::milliseconds(300);
    GplPrecompile p{c};
    Fill(p, w, 10);
    p.Plan({});
    p.RunSync(1, w.Hooks(false));
    ExpectEq(w.order.size(), 4, "builds started before the second ran out");
    Expect(p.GetStats().end == GplPrecompile::End::Time, "ended by the budget");
}

void TestMemoryFloor() {
    World w;
    GplPrecompileConfig c = On();
    c.min_free_mb = 1000;
    GplPrecompile p{c};
    Fill(p, w, 10);
    p.Plan({});
    auto hooks = w.Hooks(false);
    std::size_t calls = 0;
    hooks.available_mib = [&] { return ++calls > 3 ? std::uint64_t{900} : std::uint64_t{4000}; };
    p.RunSync(1, std::move(hooks));
    ExpectEq(w.order.size(), 3, "stops when available memory falls under the floor");
    Expect(p.GetStats().end == GplPrecompile::End::Memory, "ended by memory");

    World w2;
    GplPrecompile p2{c};
    Fill(p2, w2, 3);
    p2.Plan({});
    auto h2 = w2.Hooks(false);
    h2.available_mib = [] { return std::uint64_t{0}; };
    p2.RunSync(1, std::move(h2));
    ExpectEq(w2.order.size(), 3, "unknown memory (0) does not stop it");
}

void TestAsync() {
    World w;
    GplPrecompile p{On()};
    Fill(p, w, 5);
    p.Plan({});
    p.StartAsync(w.Hooks(true));
    ExpectEq(w.order.size(), 0, "nothing built before the queue runs");
    ExpectEq(w.queue.size(), 1, "one job queued at a time");
    // Another job queued meanwhile runs between the precompile's.
    w.queue.push_back([&] { w.order.push_back(1000); });
    Expect(w.Drain(), "the chain ends");
    ExpectEq(w.order.size(), 6, "all built, plus the other job");
    Expect(w.order[1] == 1000, "the other job ran after the first pipeline");
    Expect(p.Finished() && p.GetStats().end == GplPrecompile::End::Done, "async done");
    ExpectEq(w.logs.size(), 2, "a start line and a summary");
}

void TestAsyncBudgetStartsAtFirstBuild() {
    World w;
    GplPrecompileConfig c = On();
    c.seconds = 1;
    GplPrecompile p{c};
    Fill(p, w, 3);
    p.Plan({});
    p.StartAsync(w.Hooks(true));
    w.t += std::chrono::seconds(100); // the warm-up's background jobs ran first
    Expect(w.Drain(), "drains");
    ExpectEq(w.order.size(), 3, "the budget counts from the first build");
}

void TestStopAndInvalidate() {
    World w;
    GplPrecompile p{On()};
    Fill(p, w, 5);
    p.Plan({});
    p.StartAsync(w.Hooks(true));
    for (int i = 0; i < 2 && !w.queue.empty(); ++i) { // two jobs run
        auto job = std::move(w.queue.front());
        w.queue.pop_front();
        job();
    }
    p.Stop();
    Expect(w.Drain(), "drains after the stop");
    ExpectEq(w.order.size(), 2, "nothing built after Stop");
    Expect(p.GetStats().end == GplPrecompile::End::Stopped, "ended: stopped");

    World w2;
    GplPrecompile p2{On()};
    Fill(p2, w2, 5);
    p2.Plan({});
    auto h = w2.Hooks(false);
    h.valid = [&] { return w2.order.size() < 2; }; // libraries cleared after the second
    p2.RunSync(1, std::move(h));
    ExpectEq(w2.order.size(), 2, "libraries cleared or off: stops");
}

void TestSyncThreads() {
    World w;
    GplPrecompile p{On()};
    std::atomic<int> builds{0};
    for (std::uint64_t h = 1; h <= 200; ++h) {
        p.Add(h, [&] { builds.fetch_add(1); });
    }
    p.Plan({});
    auto hooks = w.Hooks(false);
    hooks.now = [] { return std::chrono::steady_clock::now(); };
    p.RunSync(4, std::move(hooks));
    ExpectEq(builds.load(), 200, "each pipeline built once on 4 threads");
    ExpectEq(p.GetStats().built, 200, "counted");
}

void TestClear() {
    World w;
    GplPrecompile p{On()};
    Fill(p, w, 4);
    p.Clear();
    ExpectEq(p.Plan({}), 0, "a discarded store plans nothing");
}

} // namespace

int main() {
    TestConfig();
    TestDisabledCollectsNothing();
    TestPlanOrderAndCap();
    TestLibraryCap();
    TestTimeBudget();
    TestMemoryFloor();
    TestAsync();
    TestAsyncBudgetStartsAtFirstBuild();
    TestStopAndInvalidate();
    TestSyncThreads();
    TestClear();
    if (failures != 0) {
        std::fprintf(stderr, "FAILED: %d check(s)\n", failures);
        return 1;
    }
    std::printf("PASS: test_gpl_precompile\n");
    return 0;
}
