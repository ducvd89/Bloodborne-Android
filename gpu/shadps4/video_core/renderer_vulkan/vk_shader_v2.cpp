// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_shader_v2.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <vector>

#include "shim/bb_env.h"
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan::ShaderV2 {

namespace {

constexpr u32 NumStages = u32(Stage::Count);
constexpr std::array<const char*, NumStages> StageNames{"compute"};

struct Counts {
    std::array<u64, NumStages> accepted{}, refused{}, bound{}, fallback{};
    std::map<std::string, u64> reasons; ///< "stage:reason" -> programs and fallbacks
    std::chrono::steady_clock::time_point printed = std::chrono::steady_clock::now();
};

std::mutex counts_mutex;

Counts& State() {
    static Counts counts;
    return counts;
}

/// The summary line, at most every 30 s (and only when something runs).
void MaybePrintLocked() {
    Counts& s = State();
    const auto now = std::chrono::steady_clock::now();
    if (now - s.printed < std::chrono::seconds(30)) {
        return;
    }
    s.printed = now;
    std::printf("GPU: shader v2:");
    for (u32 i = 0; i < NumStages; ++i) {
        std::printf(" %s programs %llu accepted %llu refused, %llu on v2 %llu on the old path;",
                    StageNames[i], (unsigned long long)s.accepted[i],
                    (unsigned long long)s.refused[i], (unsigned long long)s.bound[i],
                    (unsigned long long)s.fallback[i]);
    }
    std::vector<std::pair<u64, std::string>> top;
    for (const auto& [reason, count] : s.reasons) {
        top.emplace_back(count, reason);
    }
    std::ranges::sort(top, std::greater{});
    for (size_t i = 0; i < std::min<size_t>(top.size(), 5); ++i) {
        std::printf("%s %s %llu", i == 0 ? " reasons:" : ",", top[i].second.c_str(),
                    (unsigned long long)top[i].first);
    }
    std::printf("\n");
}

std::set<u64> HashList(const char* name) {
    std::set<u64> out;
    const char* at = bb_env(name);
    while (at != nullptr && *at != '\0') {
        char* end = nullptr;
        const u64 value = std::strtoull(at, &end, 16);
        if (end == at) {
            ++at;
            continue;
        }
        out.insert(value);
        at = end;
    }
    return out;
}

} // namespace

bool ComputeOn(const Instance& instance) {
    static const bool on = [&] {
        if (std::strcmp(bb_shader_v2_mode(), "on") != 0) {
            return false;
        }
        // The module's lane masks, MBCNT and LDS layout are those of GCN's 64-lane wave.
        if (!instance.IsSubgroupSize64Supported(vk::ShaderStageFlagBits::eCompute)) {
            std::printf("GPU: BB_SHADER_V2=on: this device cannot run compute shaders with 64 "
                        "lanes: off\n");
            return false;
        }
        const bool compute = !bb_env_off("BB_SHADER_V2_COMPUTE");
        std::printf("GPU: BB_SHADER_V2=on: compute %s\n", compute ? "on" : "off");
        return compute;
    }();
    return on;
}

bool Allowed(u64 pgm_hash) {
    static const std::set<u64> allow = HashList("BB_SHADER_V2_ALLOW");
    static const std::set<u64> deny = HashList("BB_SHADER_V2_DENY");
    return (allow.empty() || allow.contains(pgm_hash)) && !deny.contains(pgm_hash);
}

bool CapabilitiesSupported(const Instance& instance, vk::ShaderStageFlagBits stage,
                           std::span<const u32> spirv, std::string& reason) {
    const auto physical = instance.GetPhysicalDevice();
    // The features vk_instance enables are copies of the supported ones.
    static const auto features =
        physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
                              vk::PhysicalDeviceVulkan12Features,
                              vk::PhysicalDeviceVulkan13Features>();
    static const auto properties =
        physical.getProperties2<vk::PhysicalDeviceProperties2,
                                vk::PhysicalDeviceVulkan11Properties>();
    const auto& f = features.get<vk::PhysicalDeviceFeatures2>().features;
    const auto& f11 = features.get<vk::PhysicalDeviceVulkan11Features>();
    const auto& f12 = features.get<vk::PhysicalDeviceVulkan12Features>();
    const auto& f13 = features.get<vk::PhysicalDeviceVulkan13Features>();
    const auto& p11 = properties.get<vk::PhysicalDeviceVulkan11Properties>();
    const auto subgroup = [&](vk::SubgroupFeatureFlagBits op) {
        return bool(p11.subgroupSupportedOperations & op) &&
               bool(p11.subgroupSupportedStages & stage);
    };
    constexpr u32 OpCapability = 17;
    for (size_t at = 5; at < spirv.size();) {
        const u32 words = spirv[at] >> 16;
        const u32 op = spirv[at] & 0xffff;
        if (words == 0 || at + words > spirv.size()) {
            reason = "invalid";
            return false;
        }
        if (op == OpCapability && words >= 2) {
            const u32 capability = spirv[at + 1];
            bool ok = false;
            switch (capability) {
            case 1:    // Shader
            case 43:   // Sampled1D
            case 44:   // Image1D
            case 50:   // ImageQuery
                ok = true;
                break;
            case 9: // Float16
                ok = f12.shaderFloat16;
                break;
            case 10: // Float64
                ok = f.shaderFloat64;
                break;
            case 11: // Int64
                ok = f.shaderInt64;
                break;
            case 22: // Int16
                ok = f.shaderInt16;
                break;
            case 25: // ImageGatherExtended
                ok = f.shaderImageGatherExtended;
                break;
            case 39: // Int8
                ok = f12.shaderInt8;
                break;
            case 56: // StorageImageWriteWithoutFormat
                ok = f.shaderStorageImageWriteWithoutFormat;
                break;
            case 61: // GroupNonUniform
                ok = subgroup(vk::SubgroupFeatureFlagBits::eBasic);
                break;
            case 64: // GroupNonUniformBallot
                ok = subgroup(vk::SubgroupFeatureFlagBits::eBallot);
                break;
            case 65: // GroupNonUniformShuffle
                ok = subgroup(vk::SubgroupFeatureFlagBits::eShuffle);
                break;
            case 4433: // StorageBuffer16BitAccess
                ok = f11.storageBuffer16BitAccess;
                break;
            case 4448: // StorageBuffer8BitAccess
                ok = f12.storageBuffer8BitAccess;
                break;
            case 4464: // DenormPreserve
            case 4465: // DenormFlushToZero
            case 4467: // RoundingModeRTE
            case 4468: // RoundingModeRTZ
                ok = true; // declared only for the modes the profile reports
                break;
            case 5379: // DemoteToHelperInvocation
                ok = f13.shaderDemoteToHelperInvocation;
                break;
            default:
                break;
            }
            if (!ok) {
                reason = "capability_" + std::to_string(capability);
                return false;
            }
        }
        at += words;
    }
    return true;
}

void NoteProgram(Stage stage, u64 pgm_hash, const std::string& reason) {
    std::scoped_lock lock{counts_mutex};
    Counts& s = State();
    if (reason.empty()) {
        ++s.accepted[u32(stage)];
    } else {
        ++s.refused[u32(stage)];
        ++s.reasons[std::string{StageNames[u32(stage)]} + ":" + reason];
        std::printf("GPU: shader v2 %s off: program %016llx: %s\n", StageNames[u32(stage)],
                    (unsigned long long)pgm_hash, reason.c_str());
    }
    MaybePrintLocked();
}

void NoteFallback(Stage stage, const std::string& reason) {
    std::scoped_lock lock{counts_mutex};
    Counts& s = State();
    ++s.fallback[u32(stage)];
    ++s.reasons[std::string{StageNames[u32(stage)]} + ":" + reason];
    MaybePrintLocked();
}

void NoteBound(Stage stage) {
    std::scoped_lock lock{counts_mutex};
    ++State().bound[u32(stage)];
    MaybePrintLocked();
}

} // namespace Vulkan::ShaderV2
