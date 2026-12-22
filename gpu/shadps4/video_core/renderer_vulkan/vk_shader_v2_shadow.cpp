// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 8: BB_SHADER_V2=shadow. The game compiles a program with the old
// translator; this runs the same guest code through v2/decode, cfg, ir, plan and spirv with the
// draw's export map, validates the module and throws it away. Counters answer one question:
// what keeps v2 from being connected to the runtime on real game data.
#include "video_core/renderer_vulkan/vk_shader_v2_shadow.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "shim/bb_env.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/exec.h"
#include "shader/v2/cfg/loops.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/decode/decode.h"
#include "shader/v2/pipeline.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/validate.h"

namespace Vulkan::ShaderV2Shadow {

namespace {

constexpr u32 PrintEvery = 32;

// The plan bindings a module would have (Shader::AbiV2): the module depends on the number only.
constexpr u32 UserDataBindingVertex = 65534;
constexpr u32 UserDataBindingFragment = 65535;

/// What a v2 module would be keyed by: the program, the stage and the draw's POS1..3 map.
/// Two compilations that differ only in the old specialization run v2 once.
struct RunKey {
    u64 hash;
    u8 stage;
    std::array<u16, 12> exports; ///< (ExportOutput << 3) | index per POS1..3 component
    u64 state = 0;              ///< the stage's draw state hash

    bool operator<(const RunKey& other) const noexcept {
        return std::tie(hash, stage, exports, this->state) <
               std::tie(other.hash, other.stage, other.exports, other.state);
    }
};

struct Stats {
    u64 programs = 0; ///< unique (program hash, hardware stage)
    u64 runs = 0;     ///< unique (program, stage, export map) shadow translations
    u64 vertex = 0;
    u64 fragment = 0;
    u64 other_stage = 0;
    u64 generated = 0;
    u64 valid = 0;
    u64 invalid = 0;
    u64 unchecked = 0; ///< generated, no SPIRV-Tools in this build
    std::set<u32> capabilities; ///< OpCapability of every generated module
    u64 words = 0;
    u64 shadow_ns = 0;
    std::map<std::string, u64> refused;
    std::set<RunKey> seen;
    std::set<std::pair<u64, u8>> programs_seen;
    std::set<std::string> printed_reasons;
};

Stats& State() {
    static Stats stats;
    return stats;
}

std::mutex& StateMutex() {
    static std::mutex mutex;
    return mutex;
}

/// A short key for the refusal classes of tools/spirv_check.cpp: the reason alone for most,
/// reason and detail where the detail names the opcode or target and so is the useful part.
std::string ReasonKey(const GcnV2::Spirv::Error& error) {
    if (error.reason.empty()) {
        return "unknown";
    }
    static constexpr std::array<std::string_view, 9> Detailed{
        "alu_op",       "merge_shared", "image_modifier", "buffer_form", "dynamic_resource",
        "export_target", "buffer_element", "shared_or_atomic", "exit_target"};
    for (const std::string_view reason : Detailed) {
        if (reason == error.reason) {
            return error.detail.empty() ? error.reason : error.reason + ":" + error.detail;
        }
    }
    return error.reason;
}

std::string Trim(std::string message, size_t limit = 120) {
    if (message.size() > limit) {
        message.resize(limit);
    }
    return message;
}

void PrintSummaryLocked(const char* when) {
    const Stats& s = State();
    const auto percent = [](u64 part, u64 total) {
        return total == 0 ? 0.0 : 100.0 * double(part) / double(total);
    };
    std::printf("V2 shadow (%s): %llu programs, %llu runs (vs %llu, ps %llu, other stage %llu), "
                "generated %llu (%.2f%%), valid %llu, invalid %llu, unchecked %llu, words %llu, "
                "%.2f ms/run\n",
                when, (unsigned long long)s.programs, (unsigned long long)s.runs,
                (unsigned long long)s.vertex, (unsigned long long)s.fragment,
                (unsigned long long)s.other_stage, (unsigned long long)s.generated,
                percent(s.generated, s.runs), (unsigned long long)s.valid,
                (unsigned long long)s.invalid, (unsigned long long)s.unchecked,
                (unsigned long long)s.words,
                s.runs == 0 ? 0.0 : double(s.shadow_ns) / 1e6 / double(s.runs));
    if (!s.capabilities.empty()) {
        std::printf("V2 shadow module capabilities (spv::Capability):");
        for (const u32 capability : s.capabilities) {
            std::printf(" %u", capability);
        }
        std::printf("\n");
    }
    if (s.refused.empty()) {
        return;
    }
    std::vector<std::pair<u64, std::string>> reasons;
    reasons.reserve(s.refused.size());
    for (const auto& [name, count] : s.refused) {
        reasons.emplace_back(count, name);
    }
    std::sort(reasons.begin(), reasons.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    std::printf("V2 shadow refusals (%zu):\n", reasons.size());
    for (const auto& [count, name] : reasons) {
        std::printf("  %8llu %s\n", (unsigned long long)count, name.c_str());
    }
}

void PrintSummaryAtExit() {
    std::scoped_lock lock{StateMutex()};
    PrintSummaryLocked("exit");
}

void Bootstrap(const DeviceInfo& device) {
    static const bool registered = [&device] {
        std::atexit(PrintSummaryAtExit);
        std::printf("V2 shadow: BB_SHADER_V2=shadow, every compiled program is also translated by "
                    "v2 and validated; the result is not used\n");
        std::printf("V2 shadow device: subgroup sizes %u..%u; vertex: size 64 %s, subgroup ops "
                    "%s; fragment: size 64 %s, subgroup ops %s\n",
                    device.min_subgroup_size, device.max_subgroup_size,
                    device.vertex_size64 ? "yes" : "no", device.vertex_subgroup_ops ? "yes" : "no",
                    device.fragment_size64 ? "yes" : "no",
                    device.fragment_subgroup_ops ? "yes" : "no");
        return true;
    }();
    (void)registered;
}

void NoteRefusal(const std::string& key, u64 hash, const char* detail) {
    Stats& s = State();
    ++s.refused[key];
    if (s.printed_reasons.size() < 24 && s.printed_reasons.insert(key).second) {
        std::printf("V2 shadow: %#llx refused: %s%s%s\n", (unsigned long long)hash, key.c_str(),
                    detail != nullptr && detail[0] != '\0' ? " " : "",
                    detail != nullptr ? detail : "");
    }
}

} // namespace

bool Enabled() {
    static const bool enabled = [] {
        const char* value = bb_env("BB_SHADER_V2");
        if (value == nullptr || value[0] == '\0' || std::strcmp(value, "0") == 0 ||
            std::strcmp(value, "off") == 0) {
            return false;
        }
        if (std::strcmp(value, "on") == 0) {
            return false; // vk_shader_v2.h
        }
        if (std::strcmp(value, "shadow") == 0) {
            return true;
        }
        std::printf("GPU: BB_SHADER_V2=%s is not implemented here (on, shadow): off\n", value);
        return false;
    }();
    return enabled;
}

GcnV2::Spirv::VertexExportMap ExportMapFromRuntimeInfo(const Shader::RuntimeInfo& runtime_info) {
    using Shader::Output;
    using GcnV2::Spirv::ExportOutput;
    GcnV2::Spirv::VertexExportMap map;
    const auto& outputs = runtime_info.hw.vs.outputs;
    const u32 vectors = std::min<u32>(runtime_info.hw.vs.num_outputs, outputs.size());
    for (u32 vector = 0; vector < vectors; ++vector) {
        for (u32 component = 0; component < outputs[vector].size(); ++component) {
            const Output output = outputs[vector][component];
            GcnV2::Spirv::ExportSlot slot;
            switch (output) {
            case Output::None:
            case Output::EdgeFlag:
            case Output::KillFlag:
            case Output::GsCutFlag:
                // GCN-only flags: no Vulkan output carries them.
                break;
            case Output::PointSize:
                slot = {ExportOutput::PointSize, 0};
                break;
            case Output::RenderTargetIndex:
                slot = {ExportOutput::Layer, 0};
                break;
            case Output::ViewportIndex:
                slot = {ExportOutput::ViewportIndex, 0};
                break;
            case Output::CullDist0:
            case Output::CullDist1:
            case Output::CullDist2:
            case Output::CullDist3:
            case Output::CullDist4:
            case Output::CullDist5:
            case Output::CullDist6:
            case Output::CullDist7:
                slot = {ExportOutput::CullDistance,
                        u8(u32(output) - u32(Output::CullDist0))};
                break;
            case Output::ClipDist0:
            case Output::ClipDist1:
            case Output::ClipDist2:
            case Output::ClipDist3:
            case Output::ClipDist4:
            case Output::ClipDist5:
            case Output::ClipDist6:
            case Output::ClipDist7:
                slot = {ExportOutput::ClipDistance,
                        u8(u32(output) - u32(Output::ClipDist0))};
                break;
            default:
                break;
            }
            map.position[vector][component] = slot;
        }
    }
    return map;
}

void Try(u64 pgm_hash, const Shader::RuntimeInfo& runtime_info, std::span<const u32> code,
         const StageState& state, const DeviceInfo& device) {
    if (!Enabled() || code.empty()) {
        return;
    }
    Bootstrap(device);

    const u8 stage_key = u8(runtime_info.hw_stage);
    const bool vertex = runtime_info.hw_stage == Shader::HwStage::Vertex;
    const bool fragment = runtime_info.hw_stage == Shader::HwStage::Fragment;
    if (!vertex && !fragment) {
        const RunKey key{pgm_hash, stage_key, {}};
        std::scoped_lock lock{StateMutex()};
        Stats& s = State();
        if (!s.seen.insert(key).second) {
            return;
        }
        ++s.runs;
        if (s.programs_seen.insert(std::make_pair(pgm_hash, stage_key)).second) {
            ++s.programs;
            ++s.other_stage;
        }
        NoteRefusal("stage", pgm_hash, nullptr);
        return;
    }

    const GcnV2::Spirv::Stage stage =
        vertex ? GcnV2::Spirv::Stage::Vertex : GcnV2::Spirv::Stage::Fragment;
    const GcnV2::Spirv::VertexExportMap export_map =
        vertex ? ExportMapFromRuntimeInfo(runtime_info) : GcnV2::Spirv::VertexExportMap{};
    RunKey key{pgm_hash, stage_key, {}, state.hash};
    for (u32 vector = 0; vector < key.exports.size() / 4; ++vector) {
        for (u32 component = 0; component < 4; ++component) {
            const GcnV2::Spirv::ExportSlot& slot = export_map.position[vector][component];
            key.exports[vector * 4 + component] =
                u16((u32(slot.output) << 3) | u32(slot.index));
        }
    }
    {
        std::scoped_lock lock{StateMutex()};
        Stats& s = State();
        if (!s.seen.insert(key).second) {
            return; // another permutation with the same program, stage and export map
        }
        ++s.runs;
        if (s.programs_seen.insert(std::make_pair(pgm_hash, stage_key)).second) {
            ++s.programs;
            (vertex ? s.vertex : s.fragment) += 1;
        }
    }

    const auto start = std::chrono::steady_clock::now();
    std::string refusal;
    std::string detail;
    bool generated = false;
    bool valid = false;
    bool checked = true;
    u64 words = 0;

    // The same user-data binding the runtime adapter would use for this stage, so the shadow
    // module is the one that would be bound.
    const u32 ud_binding = vertex ? UserDataBindingVertex : UserDataBindingFragment;
    GcnV2::Translation translation;
    if (state.refusal.empty()) {
        translation = GcnV2::Translate(code, stage, vertex ? &export_map : nullptr, 0, nullptr,
                                       ud_binding, nullptr, nullptr, state.vertex,
                                       state.fragment);
    }
    if (!state.refusal.empty()) {
        refusal = state.refusal;
    } else if (!translation.ok) {
        GcnV2::Spirv::Error error;
        error.reason = translation.reason;
        error.detail = translation.detail;
        refusal = ReasonKey(error);
        detail = translation.detail;
    } else {
        generated = true;
        words = translation.spirv.size();
#ifdef BB_HAVE_SPIRV_TOOLS
        std::string validation;
        valid = GcnV2::ValidateModule(translation.spirv, validation);
        if (!valid) {
            refusal = "invalid";
            detail = Trim(validation);
        }
#else
        checked = false;
#endif
    }

    const u64 elapsed = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
    std::scoped_lock lock{StateMutex()};
    Stats& s = State();
    s.shadow_ns += elapsed;
    s.generated += generated ? 1 : 0;
    s.valid += valid ? 1 : 0;
    s.words += words;
    if (generated && !checked) {
        ++s.unchecked;
    } else if (generated && !valid) {
        ++s.invalid;
    }
    if (generated) {
        // The header is five words; OpCapability (17) instructions come first.
        for (size_t at = 5; at + 1 < translation.spirv.size() &&
                            (translation.spirv[at] & 0xFFFFu) == 17u && (translation.spirv[at] >> 16) == 2;
             at += 2) {
            s.capabilities.insert(translation.spirv[at + 1]);
        }
    }
    if (!refusal.empty()) {
        NoteRefusal(refusal, pgm_hash, detail.c_str());
    }
    if (s.runs % PrintEvery == 0) {
        PrintSummaryLocked("progress");
    }
}

} // namespace Vulkan::ShaderV2Shadow
