// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: GPU clock floor (bbport_gpu_floor.h).
#include "bbport_gpu_floor.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace BbGpuFloor {
namespace {
// VK_QCOM_queue_perf_hint's types, spelled out: the PC build's Vulkan headers may predate it.
struct PerfHintInfo {
    VkStructureType sType; // VK_STRUCTURE_TYPE_PERF_HINT_INFO_QCOM
    const void* pNext;
    std::uint32_t type;    // VkPerfHintTypeQCOM
    std::uint32_t scale;
};
constexpr auto PerfHintInfoType = VkStructureType(1000302000);
constexpr std::uint32_t HintDefault = 0, HintFrequencyMax = 2, HintFrequencyScaled = 3;
using SetPerfHint = VkResult(VKAPI_PTR*)(VkQueue, const PerfHintInfo*);

std::atomic<SetPerfHint> g_set{nullptr}; ///< read by the thermal thread too
std::atomic<int> g_configured{0}; ///< the floor asked for, percent (0: off); set before g_set
std::atomic<int> g_want{-1};    ///< the floor to apply now; -1: none decided yet
int g_applied = -1;             ///< the floor the queue has (under the submit lock)
std::atomic<bool> g_hot{false}; ///< lifted for the temperature

constexpr int ModerateStatus = 2;      // ATHERMAL_STATUS_MODERATE
constexpr float HotHeadroom = 0.95f;   // 1.0: the device starts to throttle
constexpr float CoolHeadroom = 0.85f;
} // namespace

void Configure(PFN_vkVoidFunction set_perf_hint) {
    const char* env = std::getenv("BB_GPU_FLOOR");
    const bool explicit_floor = env && *env;
    const int configured = std::clamp(explicit_floor ? std::atoi(env) : 100, 0, 100);
    g_configured.store(configured, std::memory_order_relaxed);
    if (!set_perf_hint) {
        std::printf("GPU clock floor: not on this driver (no VK_QCOM_queue_perf_hint)\n");
        return;
    }
    g_set.store(reinterpret_cast<SetPerfHint>(set_perf_hint), std::memory_order_release);
    if (configured == 0) {
        std::printf("GPU clock floor: off (BB_GPU_FLOOR=0)\n");
        return;
    }
    // Explicit: from the first submission. Default: from the first thermal reading.
    if (explicit_floor) {
        g_want.store(configured, std::memory_order_relaxed);
    }
    std::printf("GPU clock floor: %d%% of the highest clock (VK_QCOM_queue_perf_hint; BB_GPU_FLOOR=0: "
                "off), lifted while the device is hot\n",
                configured);
}

bool WantsThermal() {
    return g_set.load(std::memory_order_acquire) && g_configured.load(std::memory_order_relaxed) > 0;
}

void NoteThermal(int status, float headroom) {
    if (!WantsThermal()) {
        return;
    }
    const bool known = std::isfinite(headroom);
    if (status < 0 && !known) {
        return; // ATHERMAL_STATUS_ERROR without a headroom: nothing to go by, nothing changes
    }
    bool hot = g_hot.load(std::memory_order_relaxed);
    if (status >= ModerateStatus || (known && headroom >= HotHeadroom)) {
        hot = true;
    } else if (!known || headroom < CoolHeadroom) {
        hot = false;
    } // between the two: as it was
    if (hot != g_hot.exchange(hot, std::memory_order_relaxed) ||
        g_want.load(std::memory_order_relaxed) < 0) {
        std::printf("GPU clock floor: %s (thermal status %d, headroom %.2f)\n",
                    hot ? "lifted, the device is hot" : "on", status, known ? double(headroom) : -1.0);
        std::fflush(stdout);
    }
    g_want.store(hot ? 0 : g_configured.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

void ApplyBeforeSubmit(VkQueue queue) {
    const SetPerfHint set = g_set.load(std::memory_order_relaxed);
    if (!set) {
        return;
    }
    const int want = g_want.load(std::memory_order_relaxed);
    if (want < 0 || want == g_applied) {
        return;
    }
    // 100: the highest clock; 1-99: that share of it; 0: the driver's default governor.
    const PerfHintInfo hint{
        .sType = PerfHintInfoType,
        .pNext = nullptr,
        .type = want >= 100 ? HintFrequencyMax : want > 0 ? HintFrequencyScaled : HintDefault,
        .scale = want > 0 && want < 100 ? std::uint32_t(want) : 0u,
    };
    const VkResult result = set(queue, &hint);
    g_applied = want;
    if (result != VK_SUCCESS) {
        std::printf("GPU clock floor: vkQueueSetPerfHintQCOM(%d%%) failed (%d); floor off\n", want,
                    int(result));
        g_set.store(nullptr);
    }
}
} // namespace BbGpuFloor
