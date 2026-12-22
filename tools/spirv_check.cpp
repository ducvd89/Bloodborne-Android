// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport spirv-check: scan a game's programs, build the v2 CFG/IR/plan, generate SPIR-V for the
// first slice and validate every generated module with SPIRV-Tools' Vulkan 1.1 validator. No GPU
// and no game run; the corpus is the same BbShaderScan used by ir-check and plan-diff.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "render/shader_scan.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/exec.h"
#include "shader/v2/cfg/loops.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/decode/decode.h"
#include "shader/v2/ir/dump.h"
#include "shader/v2/ir/build.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/spirv/spirv.h"

#ifdef BB_HAVE_SPIRV_TOOLS
#include <spirv-tools/libspirv.h>
#endif

namespace {

using namespace GcnV2;

struct StageStat {
    u64 programs = 0;
    u64 generated = 0;
    u64 valid = 0;
    u64 invalid = 0;
    std::map<std::string, u64> refused; ///< refusal classes within this stage
};

struct Stats {
    u64 programs = 0;
    u64 vertex = 0;
    u64 fragment = 0;
    u64 compute = 0;
    u64 other_stage = 0;
    u64 ir_failures = 0;
    u64 generated = 0;
    u64 valid = 0;
    u64 invalid = 0;
    u64 words = 0;
    u64 resources = 0;
    u64 exports = 0;
    u64 interps = 0;
    /// Per OrbShdr program type (0 PS, 1 VS, 2 ES, 3 LS, 4 CS, 5 GS, 7 HS, 8 DS): the report's
    /// per-stage table. Indexed by the 4-bit type field, so 16 slots; unknown types get 0.
    std::array<StageStat, 16> stages{};
    std::map<std::string, u64> refused;
    std::map<std::string, u64> validator_errors;
};

Stats game;
Stats total;
Stats game_cs;
Stats total_cs;
std::mutex mutex;
std::atomic<u64> limit_seen{0};
u64 limit = 0;
std::vector<u64> trace_hashes;

bool Validate(const std::vector<u32>& words, std::string& message);

/// The buffer-format specializations of the corpus scan. A corpus program has no draw, so the
/// V# of BUFFER_*_FORMAT_* is unknown: the scan compiles every such program with one chosen
/// format and (BB_SPIRV_FORMAT_SWEEP=1) validates the module for every format the v2 path
/// lowers. The real runtime passes the draw's V# instead.
struct FormatVariant {
    const char* name;
    u16 dfmt;
    u16 nfmt;
    Gcn::CompSwizzle r = Gcn::CompSwizzle::Red;
    Gcn::CompSwizzle g = Gcn::CompSwizzle::Green;
    Gcn::CompSwizzle b = Gcn::CompSwizzle::Blue;
    Gcn::CompSwizzle a = Gcn::CompSwizzle::Alpha;
};

const std::vector<FormatVariant>& FormatVariants() {
    using Gcn::CompSwizzle;
    static const std::vector<FormatVariant> variants{
        {"8_8_8_8+unorm", 10, 0},
        {"8+unorm", 1, 0},
        {"8+snorm", 1, 1},
        {"8+uint", 1, 4},
        {"8+sint", 1, 5},
        {"8_8+unorm", 3, 0},
        {"8_8_8_8+snorm", 10, 1},
        {"8_8_8_8+uint", 10, 4},
        {"8_8_8_8+sint", 10, 5},
        {"16+float", 2, 7},
        {"16_16+unorm", 5, 0},
        {"16_16_16_16+float", 12, 7},
        {"16_16_16_16+unorm", 12, 0},
        {"10_11_11+float", 6, 7},
        {"2_10_10_10+unorm", 9, 0},
        {"2_10_10_10+snorm", 9, 1},
        {"2_10_10_10+uint", 9, 4},
        {"2_10_10_10+sint", 9, 5},
        {"32_32_32_32+float", 14, 7},
        {"8_8_8_8+unorm+swap", 10, 0, CompSwizzle::Alpha, CompSwizzle::Blue,
         CompSwizzle::Green, CompSwizzle::Red},
    };
    return variants;
}

const FormatVariant& SelectedFormat() {
    static const FormatVariant& selected = []() -> const FormatVariant& {
        const auto& variants = FormatVariants();
        const char* name = std::getenv("BB_SPIRV_BUFFER_FORMAT");
        if (name != nullptr) {
            for (const FormatVariant& variant : variants) {
                if (std::strcmp(variant.name, name) == 0) {
                    return variant;
                }
            }
            std::fprintf(stderr, "spirv-check: unknown BB_SPIRV_BUFFER_FORMAT %s\n", name);
        }
        return variants[0];
    }();
    return selected;
}

Plan::BufferFormat VariantFormat(const FormatVariant& variant) {
    Plan::BufferFormat format = Plan::FormatOfInstruction(variant.dfmt, variant.nfmt);
    format.swizzle = {.r = variant.r, .g = variant.g, .b = variant.b, .a = variant.a};
    return format;
}

u32 ApplyFormat(Plan::Plan& plan, const Plan::BufferFormat& format) {
    u32 resources = 0;
    for (Plan::Resource& resource : plan.resources) {
        if ((resource.usage & Plan::UsageFormatted) == 0) {
            continue;
        }
        resource.format = format;
        ++resources;
    }
    return resources;
}

bool SweepEnabled() {
    const char* value = std::getenv("BB_SPIRV_FORMAT_SWEEP");
    return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
}

std::atomic<u64> sweep_modules{0};
std::atomic<u64> sweep_invalid{0};
std::atomic<u64> sweep_refused{0};
std::mutex sweep_mutex;
std::map<std::string, u64> sweep_reasons;

void SweepFormats(Plan::Plan& plan, const Ir::Program& ir, const Cfg::Program& cfg,
                  const Cfg::Dominators& dominators, const Cfg::Tree& tree, Spirv::Stage stage,
                  const Spirv::VertexExportMap& export_map, const Spirv::ComputeInfo* compute,
                  const Spirv::GeometryInfo* geometry, u32 subgroup) {
    const auto& variants = FormatVariants();
    const FormatVariant& selected = SelectedFormat();
    for (const FormatVariant& variant : variants) {
        if (&variant == &selected) {
            continue;
        }
        ApplyFormat(plan, VariantFormat(variant));
        std::vector<u32> words;
        Spirv::Error error;
        if (!Spirv::Generate(ir, cfg, dominators, tree, plan, stage, words, &error, &export_map,
                             subgroup, compute, geometry)) {
            sweep_refused.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard lock{sweep_mutex};
            ++sweep_reasons[variant.name + std::string(": ") + error.reason];
            continue;
        }
        sweep_modules.fetch_add(1, std::memory_order_relaxed);
        std::string validation;
        if (!Validate(words, validation)) {
            sweep_invalid.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard lock{sweep_mutex};
            ++sweep_reasons[variant.name + std::string(": invalid ") +
                            validation.substr(0, 100)];
        }
    }
    ApplyFormat(plan, VariantFormat(selected));
}

bool WantTrace(u64 hash) {
    return std::find(trace_hashes.begin(), trace_hashes.end(), hash) != trace_hashes.end();
}

void Add(Stats& to, const Stats& from) {
    to.programs += from.programs;
    to.vertex += from.vertex;
    to.fragment += from.fragment;
    to.compute += from.compute;
    to.other_stage += from.other_stage;
    to.ir_failures += from.ir_failures;
    to.generated += from.generated;
    to.valid += from.valid;
    to.invalid += from.invalid;
    to.words += from.words;
    to.resources += from.resources;
    to.exports += from.exports;
    to.interps += from.interps;
    for (u32 type = 0; type < from.stages.size(); ++type) {
        to.stages[type].programs += from.stages[type].programs;
        to.stages[type].generated += from.stages[type].generated;
        to.stages[type].valid += from.stages[type].valid;
        to.stages[type].invalid += from.stages[type].invalid;
        for (const auto& [name, count] : from.stages[type].refused) {
            to.stages[type].refused[name] += count;
        }
    }
    for (const auto& [name, count] : from.refused) {
        to.refused[name] += count;
    }
    for (const auto& [name, count] : from.validator_errors) {
        to.validator_errors[name] += count;
    }
}

/// Records one program's counters when Visit returns, on every early return, and keeps the
/// compute-only totals (the CS table the corpus report needs) beside the per-game ones.
struct Commit {
    Stats& all;
    Stats& cs;
    Stats& local;
    bool is_compute;

    ~Commit() {
        std::lock_guard lock{mutex};
        Add(all, local);
        if (is_compute) {
            Add(cs, local);
        }
    }
};

std::string ReasonKey(const Spirv::Error& error) {
    if (error.reason.empty()) {
        return "unknown";
    }
    if (error.reason == "alu_op" || error.reason == "opaque_alu" ||
        error.reason == "memory_kind" || error.reason == "shared_or_atomic" ||
        error.reason == "image_modifier" || error.reason == "buffer_form" ||
        error.reason == "dynamic_resource" || error.reason == "export_target" ||
        error.reason == "export_stage" || error.reason == "image_stage" ||
        error.reason == "merge_shared" || error.reason == "merge_invalid" ||
        error.reason == "buffer_element" ||
        (error.reason == "exit_target" && !error.detail.empty())) {
        return error.reason + ":" + error.detail;
    }
    if (error.reason == "forward_reference") {
        // One key per program is noise; the interesting count is the refusal class itself.
        return error.reason;
    }
    return error.reason;
}

#ifdef BB_HAVE_SPIRV_TOOLS
bool Validate(const std::vector<u32>& words, std::string& message) {
    spv_context context = spvContextCreate(SPV_ENV_VULKAN_1_1);
    if (context == nullptr) {
        message = "spvContextCreate failed";
        return false;
    }
    spv_diagnostic diagnostic = nullptr;
    spv_const_binary_t binary{words.data(), words.size()};
    const spv_result_t result = spvValidate(context, &binary, &diagnostic);
    if (result != SPV_SUCCESS) {
        message = diagnostic != nullptr && diagnostic->error != nullptr ? diagnostic->error
                                                                        : "validation failed";
    }
    if (diagnostic != nullptr) {
        spvDiagnosticDestroy(diagnostic);
    }
    spvContextDestroy(context);
    return result == SPV_SUCCESS;
}
#else
bool Validate(const std::vector<u32>&, std::string& message) {
    message = "SPIRV-Tools is not linked";
    return false;
}
#endif

void Dump(const BbShaderScan::Program& program, std::span<const u32> words) {
    const char* directory = std::getenv("BB_SPIRV_DUMP");
    if (directory == nullptr || directory[0] == '\0') {
        return;
    }
    const std::string path = std::string(directory) + "/" +
                             std::to_string(program.hash) + ".spv";
    std::ofstream out{path, std::ios::binary};
    out.write(reinterpret_cast<const char*>(words.data()),
              std::streamsize(words.size() * sizeof(u32)));
}

std::optional<Spirv::Stage> StageOf(u32 type) {
    switch (type) {
    case 0:
        return Spirv::Stage::Fragment;
    case 1:
        return Spirv::Stage::Vertex;
    case 2:
        return Spirv::Stage::Export;
    case 3:
        return Spirv::Stage::Local;
    case 4:
        return Spirv::Stage::Compute;
    case 5:
        return Spirv::Stage::Geometry;
    case 7:
        return Spirv::Stage::Hull;
    case 8:
        return Spirv::Stage::Domain;
    default:
        return std::nullopt;
    }
}

/// The geometry scan's synthetic copy shader map. A corpus program carries no draw state, so the
/// input/output topology, the output count and the ring map (VGT_GS_*, the copy shader) are
/// unknown. The scan assumes the shape Bloodborne's geometry pipelines use (triangles in, a
/// three-vertex triangle strip out, 16 dwords per ring vertex) and derives the map from the
/// program's own ring stores: their distinct ring offsets, sorted, are gl_Position's components
/// first and then the parameters — the order a copy shader that exports the position first reads.
/// The runtime must pass the real map through GeometryInfo; this only makes the module valid.
std::vector<Spirv::GeometryOutput> ScanGeometryOutputs(const Ir::Program& ir,
                                                       const Spirv::GeometryInfo& info) {
    std::set<u32> offsets;
    const u32 component_stride = info.ring_vertices * 4;
    const u32 output_size = info.output_vertices * info.dwords_per_vertex * 4;
    for (const Ir::Block& block : ir.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            if (!Ir::IsMemoryOp(inst.op) || inst.imm >= ir.mem.size()) {
                continue;
            }
            const Ir::MemInfo& mem = ir.mem[inst.imm];
            if (mem.kind != Ir::MemKind::BufferStore || mem.word != 0 ||
                (mem.flags & (Ir::MemGlc | Ir::MemSlc)) != (Ir::MemGlc | Ir::MemSlc)) {
                continue;
            }
            for (u32 word = 0; word < mem.data_words; ++word) {
                const u32 offset = mem.offset + word * 4;
                offsets.insert((((offset / component_stride) * component_stride) % output_size) *
                               16);
            }
        }
    }
    std::vector<Spirv::GeometryOutput> outputs;
    u32 index = 0;
    for (const u32 offset : offsets) {
        Spirv::GeometryOutput output;
        output.ring_offset = offset;
        if (index < 4) {
            output.position = true;
            output.component = u8(index);
        } else {
            output.location = u16(index - 4);
            output.component = 0;
        }
        outputs.push_back(output);
        ++index;
    }
    return outputs;
}

/// BB_SPIRV_GS_INFO: the geometry scan's own diagnostic. It prints what the synthetic map covers
/// — the ring reads the module turns into inputs and the distinct ring stores — so a corpus pass
/// shows whether the GS slice exercises the ring rather than emitting an empty module.
void PrintGeometryInfo(u64 hash, const Ir::Program& ir,
                       std::span<const Spirv::GeometryOutput> outputs) {
    u32 loads = 0;
    u32 stores = 0;
    for (const Ir::Block& block : ir.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            if (!Ir::IsMemoryOp(inst.op) || inst.imm >= ir.mem.size()) {
                continue;
            }
            const Ir::MemInfo& mem = ir.mem[inst.imm];
            if (mem.word != 0 ||
                (mem.flags & (Ir::MemGlc | Ir::MemSlc)) != (Ir::MemGlc | Ir::MemSlc)) {
                continue;
            }
            if (mem.kind == Ir::MemKind::BufferLoad) {
                ++loads;
            } else if (mem.kind == Ir::MemKind::BufferStore) {
                ++stores;
            }
        }
    }
    u32 positions = 0;
    for (const Spirv::GeometryOutput& output : outputs) {
        positions += output.position ? 1u : 0u;
    }
    std::fprintf(stderr, "gs %llx ring loads %u stores %u outputs %zu position %u param %zu\n",
                 (unsigned long long)hash, loads, stores, outputs.size(), positions,
                 outputs.size() - positions);
}

void Visit(void*, const BbShaderScan::Program& program, std::span<const u8> code) {
    if (limit != 0 && limit_seen.fetch_add(1) >= limit) {
        return;
    }
    Stats local;
    ++local.programs;
    if (program.type == 1) {
        ++local.vertex;
    } else if (program.type == 0) {
        ++local.fragment;
    } else if (program.type == 4) {
        ++local.compute;
    } else {
        ++local.other_stage;
    }
    if (program.type < local.stages.size()) {
        ++local.stages[program.type].programs;
    }
    const bool is_compute = program.type == 4;
    const Commit commit{game, game_cs, local, is_compute};
    const std::optional<Spirv::Stage> stage = StageOf(program.type);
    if (!stage) {
        ++local.refused["stage:unknown type " + std::to_string(program.type)];
        return;
    }
    std::vector<Inst> insts;
    DecodeError decode_error;
    if (!DecodeProgram(code, insts, &decode_error)) {
        ++local.ir_failures;
        return;
    }
    Cfg::Program cfg;
    Cfg::BuildError cfg_error;
    if (!Cfg::Build(insts, cfg, &cfg_error)) {
        ++local.ir_failures;
        return;
    }
    Cfg::AnalyzeExec(insts, cfg);
    Cfg::Dominators dominators;
    Cfg::DomError dom_error;
    if (!Cfg::ComputeDominators(cfg, dominators, &dom_error)) {
        ++local.ir_failures;
        return;
    }
    Cfg::LoopInfo loops;
    Cfg::LoopError loop_error;
    if (!Cfg::FindLoops(cfg, dominators, loops, &loop_error)) {
        ++local.ir_failures;
        return;
    }
    Cfg::Tree tree;
    Cfg::StructureError structure_error;
    if (!Cfg::Structure(cfg, dominators, loops, tree, &structure_error)) {
        ++local.ir_failures;
        return;
    }
    Ir::Program ir;
    Ir::BuildError ir_error;
    if (!Ir::BuildIr(insts, cfg, dominators, tree, ir, &ir_error)) {
        ++local.ir_failures;
        return;
    }
    if (WantTrace(program.hash)) {
        std::fprintf(stderr, "IR dump for %llx:\n%s\n", (unsigned long long)program.hash,
                     Ir::Dump(ir).c_str());
    }
    Plan::Plan plan = Plan::BuildPlan(ir);
    const u32 formatted_resources = ApplyFormat(plan, VariantFormat(SelectedFormat()));
    // A corpus program carries no dispatch registers, so the compute scan uses the most common
    // dispatch shape (64x1x1, all TGIDs enabled, 8 user-data dwords, 64 KiB of LDS). The
    // runtime must pass the real COMPUTE_* values through ComputeInfo; these environment
    // overrides exist only so a scan can probe another shape.
    static const Spirv::ComputeInfo kCompute = [] {
        Spirv::ComputeInfo info;
        info.num_thread = {64, 1, 1};
        info.tgid_enable = {true, true, true};
        info.user_data_dwords = 8;
        info.lds_size = 65536;
        if (const char* size = std::getenv("BB_SPIRV_COMPUTE_SIZE")) {
            unsigned x = 0, y = 0, z = 0;
            if (std::sscanf(size, "%u,%u,%u", &x, &y, &z) == 3) {
                info.num_thread = {x, y, z};
            }
        }
        if (const char* user = std::getenv("BB_SPIRV_COMPUTE_USERDATA")) {
            info.user_data_dwords = u32(std::strtoul(user, nullptr, 10));
        }
        if (const char* lds = std::getenv("BB_SPIRV_COMPUTE_LDS")) {
            info.lds_size = u32(std::strtoul(lds, nullptr, 10));
        }
        return info;
    }();
    const Spirv::Stage spirv_stage = *stage;
    const Spirv::ComputeInfo* compute = is_compute ? &kCompute : nullptr;
    // The draw's PA_CL_VS_OUT_CNTL is not available to a corpus scan. Use the map of a typical
    // draw (POS1.x = point size; no clip/cull distances), the one the Bloodborne corpus needs.
    static const Spirv::VertexExportMap export_map = Spirv::DefaultVertexExportMap();
    Spirv::GeometryInfo geometry_info;
    std::vector<Spirv::GeometryOutput> geometry_outputs;
    if (spirv_stage == Spirv::Stage::Geometry) {
        geometry_info.in_primitive = Spirv::GeometryInputPrimitive::Triangles;
        geometry_info.input_vertices = 3;
        geometry_info.out_primitive = Spirv::GeometryOutputPrimitive::TriangleStrip;
        geometry_info.output_vertices = 3;
        geometry_info.ring_vertices = 3;
        geometry_info.dwords_per_vertex = 16;
        geometry_info.invocations = 1;
        geometry_outputs = ScanGeometryOutputs(ir, geometry_info);
        geometry_info.outputs = geometry_outputs;
        if (std::getenv("BB_SPIRV_GS_INFO") != nullptr) {
            PrintGeometryInfo(program.hash, ir, geometry_outputs);
        }
    }
    const Spirv::GeometryInfo* geometry =
        spirv_stage == Spirv::Stage::Geometry ? &geometry_info : nullptr;
    // A pixel program's SPI state is not in the game files either: perspective-center
    // barycentrics and 32 inputs at their own locations. Without any state every program with
    // VINTRP is refused (fragment_state), which says nothing about the program.
    static const Spirv::FragmentStageInfo kFragment = [] {
        Spirv::FragmentStageInfo info;
        info.persp_center = true;
        // BB_SPIRV_BARY=amd (default) | khr | none: the host's barycentrics. "none" is a host
        // with neither VK_AMD_shader_explicit_vertex_parameter nor the KHR extension (the AYN
        // Thor's Turnip): inputs are interpolated by the host.
        const char* bary = std::getenv("BB_SPIRV_BARY");
        const std::string_view mode = bary != nullptr ? bary : "amd";
        info.barycentrics = mode == "none"  ? Spirv::BarycentricMode::None
                            : mode == "khr" ? Spirv::BarycentricMode::Khr
                                            : Spirv::BarycentricMode::Amd;
        info.manual_interpolation = mode == "khr";
        info.num_inputs = u32(info.inputs.size());
        for (u32 i = 0; i < info.num_inputs; ++i) {
            info.inputs[i].location = i;
        }
        return info;
    }();
    const Spirv::FragmentStageInfo* fragment =
        spirv_stage == Spirv::Stage::Fragment ? &kFragment : nullptr;
    Spirv::Error error;
    std::vector<u32> words;
    local.resources += plan.resources.size();
    u32 exports = 0;
    u32 interps = 0;
    std::set<u32> export_targets;
    std::set<u32> interp_attrs;
    for (const Ir::Block& block : ir.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            if (!Ir::IsMemoryOp(inst.op) || inst.imm >= ir.mem.size()) {
                continue;
            }
            const Ir::MemInfo& mem = ir.mem[inst.imm];
            if (mem.word != 0) {
                continue;
            }
            if (mem.kind == Ir::MemKind::Export) {
                ++exports;
                export_targets.insert(mem.exp_target);
            } else if (mem.kind == Ir::MemKind::Interp) {
                ++interps;
                interp_attrs.insert(mem.attr);
            }
        }
    }
    local.exports += exports;
    local.interps += interps;
    // The corpus is GCN wave64; the runtime passes the device subgroup size instead.
    if (!Spirv::Generate(ir, cfg, dominators, tree, plan, spirv_stage, words, &error,
                         &export_map, 64, compute, geometry, nullptr, 65535, nullptr,
                         fragment)) {
        if (error.reason == "forward_reference") {
            std::fprintf(stderr, "forward %llx: %s\n", (unsigned long long)program.hash,
                         error.detail.c_str());
        }
        if (const char* want = std::getenv("BB_SPIRV_REFUSED")) {
            const u64 at_most = std::strtoull(want, nullptr, 10);
            static std::atomic<u64> printed{0};
            if (at_most != 0 && printed.fetch_add(1) < at_most) {
                std::fprintf(stderr, "refused %llx: %s %s\n",
                             (unsigned long long)program.hash, error.reason.c_str(),
                             error.detail.c_str());
            }
        }
        if (std::getenv("BB_SPIRV_LIST_REFUSED") != nullptr) {
            std::fprintf(stderr, "refused %llx %s %s %s\n",
                         (unsigned long long)program.hash, BbShaderScan::StageName(program.type),
                         error.reason.c_str(), error.detail.c_str());
        }
        ++local.refused[ReasonKey(error)];
        if (program.type < local.stages.size()) {
            ++local.stages[program.type].refused[ReasonKey(error)];
        }
        return;
    }
    ++local.generated;
    if (program.type < local.stages.size()) {
        ++local.stages[program.type].generated;
    }
    local.words += words.size();
    Dump(program, words);
    std::string validation;
    if (Validate(words, validation)) {
        ++local.valid;
        if (program.type < local.stages.size()) {
            ++local.stages[program.type].valid;
        }
    } else {
        ++local.invalid;
        if (program.type < local.stages.size()) {
            ++local.stages[program.type].invalid;
        }
        std::string key = validation.substr(0, 120);
        ++local.validator_errors[key];
        std::fprintf(stderr, "invalid %llx: %.200s\n", (unsigned long long)program.hash,
                     validation.c_str());
    }
    if (SweepEnabled() && formatted_resources != 0) {
        SweepFormats(plan, ir, cfg, dominators, tree, spirv_stage, export_map, compute, geometry, 64);
    }
}

void Print(const char* label, const Stats& s) {
    const auto percent = [](u64 part, u64 total) {
        return total == 0 ? 100.0 : 100.0 * double(part) / double(total);
    };
    std::printf(
        "spirv-check %s: programs %llu (vs %llu, ps %llu, cs %llu, other %llu), IR failures %llu, "
        "generated %llu (%.2f%%), valid %llu (%.2f%% of generated), invalid %llu, words %llu\n",
        label, (unsigned long long)s.programs, (unsigned long long)s.vertex,
        (unsigned long long)s.fragment, (unsigned long long)s.compute,
        (unsigned long long)s.other_stage,
        (unsigned long long)s.ir_failures, (unsigned long long)s.generated,
        percent(s.generated, s.programs), (unsigned long long)s.valid,
        percent(s.valid, s.generated), (unsigned long long)s.invalid,
        (unsigned long long)s.words);
    std::printf("  plan resources %llu, EXP nodes %llu, VINTRP nodes %llu\n",
                (unsigned long long)s.resources, (unsigned long long)s.exports,
                (unsigned long long)s.interps);
    std::vector<std::pair<u64, std::string>> refused;
    for (const auto& [name, count] : s.refused) {
        refused.emplace_back(count, name);
    }
    std::sort(refused.begin(), refused.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    if (!refused.empty()) {
        std::printf("  refusals (%zu):\n", refused.size());
        for (const auto& [count, name] : refused) {
            std::printf("    %8llu %s\n", (unsigned long long)count, name.c_str());
        }
    }
    if (!s.validator_errors.empty()) {
        std::printf("  invalid modules (%zu kinds):\n", s.validator_errors.size());
        for (const auto& [message, count] : s.validator_errors) {
            std::printf("    %8llu %s\n", (unsigned long long)count, message.c_str());
        }
    }
}

/// The compute-shader line of the corpus report: only CS programs, so the refusal classes are
/// not mixed with vertex/fragment ones.
void PrintCs(const char* label, const Stats& s) {
    if (s.programs == 0) {
        return;
    }
    std::printf("spirv-check %s CS: programs %llu, IR failures %llu, generated %llu, valid %llu, "
                "invalid %llu\n",
                label, (unsigned long long)s.programs, (unsigned long long)s.ir_failures,
                (unsigned long long)s.generated, (unsigned long long)s.valid,
                (unsigned long long)s.invalid);
    std::vector<std::pair<u64, std::string>> refused;
    for (const auto& [name, count] : s.refused) {
        refused.emplace_back(count, name);
    }
    std::sort(refused.begin(), refused.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    if (!refused.empty()) {
        std::printf("  CS refusals (%zu):\n", refused.size());
        for (const auto& [count, name] : refused) {
            std::printf("    %8llu %s\n", (unsigned long long)count, name.c_str());
        }
    }
    if (!s.validator_errors.empty()) {
        std::printf("  CS invalid modules (%zu kinds):\n", s.validator_errors.size());
        for (const auto& [message, count] : s.validator_errors) {
            std::printf("    %8llu %s\n", (unsigned long long)count, message.c_str());
        }
    }
}

/// The per-stage line of the corpus report: how many programs of each OrbShdr type the scan
/// saw, how many the generator accepted and how many modules validated.
void PrintStages(const char* label, const Stats& s) {
    std::printf("spirv-check %s by stage:\n", label);
    for (u32 type = 0; type < s.stages.size(); ++type) {
        const StageStat& stage = s.stages[type];
        if (stage.programs == 0) {
            continue;
        }
        std::printf("    %-3s programs %llu, generated %llu, valid %llu, invalid %llu\n",
                    BbShaderScan::StageName(type),
                    (unsigned long long)stage.programs,
                    (unsigned long long)stage.generated,
                    (unsigned long long)stage.valid,
                    (unsigned long long)stage.invalid);
        std::vector<std::pair<u64, std::string>> refused;
        for (const auto& [name, count] : stage.refused) {
            refused.emplace_back(count, name);
        }
        std::sort(refused.begin(), refused.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < refused.size() && i < 4; ++i) {
            std::printf("        refused %llu %s\n", (unsigned long long)refused[i].first,
                        refused[i].second.c_str());
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s GAME_DIR...\n", argv[0]);
        return 2;
    }
    if (const char* value = std::getenv("BB_SPIRV_LIMIT")) {
        limit = std::strtoull(value, nullptr, 10);
    }
    // BB_SPIRV_TRACE_HASH takes a comma/space separated list, so one corpus pass can dump
    // several representatives of a refusal class.
    const char* trace = std::getenv("BB_SPIRV_TRACE_HASH");
    while (trace != nullptr && *trace != '\0') {
        while (*trace == ',' || *trace == ' ' || *trace == '\t') {
            ++trace;
        }
        if (*trace == '\0') {
            break;
        }
        char* end = nullptr;
        const u64 hash = std::strtoull(trace, &end, 16);
        if (end == trace) {
            break;
        }
        trace_hashes.push_back(hash);
        trace = end;
    }
    for (int i = 1; i < argc; ++i) {
        game = Stats{};
        game_cs = Stats{};
        if (BbShaderScan::ScanGame(argv[i], nullptr, Visit, nullptr) != 0) {
            std::fprintf(stderr, "spirv-check: scan of %s failed\n", argv[i]);
            return 1;
        }
        Print(argv[i], game);
        PrintCs(argv[i], game_cs);
        PrintStages(argv[i], game);
        if (SweepEnabled()) {
            std::printf("spirv-check %s format variants: modules %llu, invalid %llu, refused "
                        "%llu\n",
                        argv[i], (unsigned long long)sweep_modules.load(),
                        (unsigned long long)sweep_invalid.load(),
                        (unsigned long long)sweep_refused.load());
            std::lock_guard lock{sweep_mutex};
            for (const auto& [reason, count] : sweep_reasons) {
                std::printf("    %8llu %s\n", (unsigned long long)count, reason.c_str());
            }
        }
        Add(total, game);
        Add(total_cs, game_cs);
    }
    Print("total", total);
    PrintCs("total", total_cs);
    PrintStages("total", total);
    if (SweepEnabled()) {
        std::printf("spirv-check total format variants: modules %llu, invalid %llu, refused "
                    "%llu\n",
                    (unsigned long long)sweep_modules.load(),
                    (unsigned long long)sweep_invalid.load(),
                    (unsigned long long)sweep_refused.load());
    }
    return total.invalid == 0 && sweep_invalid == 0 && sweep_refused == 0 ? 0 : 1;
}
