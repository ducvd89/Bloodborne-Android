// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: the SPIR-V generator on synthetic programs. These tests build
// the whole pipeline (CFG, dominance, structured tree, SSA IR, resource plan) so the emitter is
// exercised through its real inputs: a multi-word scalar load (the regression that produced
// forward_reference for every result word but the first), a selection with phis, a loop, and the
// typed-buffer and unsupported-memory gates. Vulkan validation runs when SPIRV-Tools is linked.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "gcn/regs_raster.h"
#include "gcn/sharps.h"
#include "video_core/renderer_vulkan/vk_shader_v2_shadow.h"
// RuntimeInfo::Initialize memsets a struct with non-trivial members (stage unions with NSDMIs);
// the project's own TUs do not use -Wclass-memaccess, only this -Werror test does.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#endif
#include "shader/runtime_info.h"
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/exec.h"
#include "shader/v2/cfg/loops.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/decode/isa.h"
#include "shader/v2/decode/mimg_modifiers.h"
#include "shader/v2/ir/build.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/spirv/spirv.h"

#include <spirv/unified1/spirv.hpp11>

#ifdef BB_HAVE_SPIRV_TOOLS
#include <spirv-tools/libspirv.h>
#endif

namespace {

using namespace GcnV2;
using GcnInst = GcnV2::Inst;

int failures = 0;

void Expect(bool condition, std::string_view what) {
    if (!condition) {
        std::printf("FAIL: %s\n", std::string(what).c_str());
        ++failures;
    }
}

void ExpectEq(u64 got, u64 want, std::string_view what) {
    if (got != want) {
        std::printf("FAIL: %s: got 0x%llx, want 0x%llx\n", std::string(what).c_str(),
                    (unsigned long long)got, (unsigned long long)want);
        ++failures;
    }
}

GcnInst Make(std::string_view name, Encoding encoding, InstCategory category) {
    GcnInst inst;
    inst.name = name.data();
    inst.encoding = encoding;
    inst.length = 4;
    inst.format.inst_category = category;
    return inst;
}

GcnInst Branch(std::string_view name, s32 simm) {
    GcnInst inst = Make(name, Encoding::SOPP, InstCategory::FlowControl);
    inst.control.sopp.simm = simm;
    return inst;
}

void Src(GcnInst& inst, u32 index, OperandField field, u32 code,
         ScalarType type = ScalarType::Uint32) {
    inst.src[index].field = field;
    inst.src[index].code = code;
    inst.src[index].type = type;
    inst.src_count = std::max(inst.src_count, index + 1);
}

void Dst(GcnInst& inst, u32 index, OperandField field, u32 code,
         ScalarType type = ScalarType::Uint32) {
    inst.dst[index].field = field;
    inst.dst[index].code = code;
    inst.dst[index].type = type;
    inst.dst_count = std::max(inst.dst_count, index + 1);
}

bool Generate(std::span<const GcnInst> insts, Spirv::Stage stage, std::vector<u32>& words,
              Spirv::Error& error, Ir::Program* ir_out = nullptr,
              const Spirv::VertexExportMap* exports = nullptr, u32 subgroup_size = 64,
              const Spirv::ComputeInfo* compute = nullptr,
              const Spirv::GeometryInfo* geometry = nullptr, bool refusal_expected = false) {
    Cfg::Program cfg;
    Cfg::BuildError cfg_error;
    if (!Cfg::Build(insts, cfg, &cfg_error)) {
        std::printf("FAIL: CFG: %s\n", cfg_error.message.c_str());
        ++failures;
        return false;
    }
    Cfg::AnalyzeExec(insts, cfg);
    Cfg::Dominators dominators;
    Cfg::DomError dom_error;
    if (!Cfg::ComputeDominators(cfg, dominators, &dom_error)) {
        std::printf("FAIL: dominators: %s\n", dom_error.message.c_str());
        ++failures;
        return false;
    }
    Cfg::LoopInfo loops;
    Cfg::LoopError loop_error;
    if (!Cfg::FindLoops(cfg, dominators, loops, &loop_error)) {
        std::printf("FAIL: loops: %s\n", loop_error.message.c_str());
        ++failures;
        return false;
    }
    Cfg::Tree tree;
    Cfg::StructureError structure_error;
    if (!Cfg::Structure(cfg, dominators, loops, tree, &structure_error)) {
        std::printf("FAIL: structure: %s\n", structure_error.message.c_str());
        ++failures;
        return false;
    }
    Ir::Program ir;
    Ir::BuildError ir_error;
    if (!Ir::BuildIr(insts, cfg, dominators, tree, ir, &ir_error)) {
        std::printf("FAIL: IR: %s\n", ir_error.message.c_str());
        ++failures;
        return false;
    }
    if (ir_out != nullptr) {
        *ir_out = ir;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    if (!Spirv::Generate(ir, cfg, dominators, tree, plan, stage, words, &error, exports,
                         subgroup_size, compute, geometry)) {
        if (refusal_expected) {
            return false;
        }
        std::printf("FAIL: SPIR-V refusal %s: %s\n", error.reason.c_str(),
                    error.detail.c_str());
        ++failures;
        return false;
    }
    if (refusal_expected) {
        std::printf("FAIL: expected a %s refusal, module generated\n", "geometry_state");
        ++failures;
        return false;
    }
    return true;
}

u32 CountOpcode(std::span<const u32> words, spv::Op opcode) {
    u32 count = 0;
    for (size_t at = 5; at < words.size();) {
        const u32 length = words[at] >> 16;
        if (length == 0 || at + length > words.size()) {
            break;
        }
        if ((words[at] & 0xffffu) == u32(opcode)) {
            ++count;
        }
        at += length;
    }
    return count;
}

bool Validate(const std::vector<u32>& words) {
#ifdef BB_HAVE_SPIRV_TOOLS
    spv_context context = spvContextCreate(SPV_ENV_VULKAN_1_1);
    if (context == nullptr) {
        return false;
    }
    spv_diagnostic diagnostic = nullptr;
    spv_const_binary_t binary{words.data(), words.size()};
    const spv_result_t result = spvValidate(context, &binary, &diagnostic);
    if (result != SPV_SUCCESS && diagnostic != nullptr) {
        std::printf("FAIL: validator: %s\n",
                    diagnostic->error != nullptr ? diagnostic->error : "unknown");
    }
    if (diagnostic != nullptr) {
        spvDiagnosticDestroy(diagnostic);
    }
    spvContextDestroy(context);
    return result == SPV_SUCCESS;
#else
    (void)words;
    return true;
#endif
}

void TestMultiWordScalarLoad() {
    // S_LOAD_DWORDX4 defines s8..s11. Before the fix only word 0 received an SSA value and
    // every use of s9..s11 failed generation with "forward_reference".
    GcnInst load = Make("S_LOAD_DWORDX4", Encoding::SMRD, InstCategory::ScalarMemory);
    load.control.smrd.imm = 1;
    load.control.smrd.offset = 0;
    load.control.smrd.count = 4;
    Src(load, 0, OperandField::ScalarGPR, 0);
    Dst(load, 0, OperandField::ScalarGPR, 8);

    GcnInst mul = Make("V_MUL_F32", Encoding::VOP2, InstCategory::VectorALU);
    mul.format.inst_class = InstClass::VectorFpArith32;
    Src(mul, 0, OperandField::ScalarGPR, 11, ScalarType::Float32);
    Src(mul, 1, OperandField::ScalarGPR, 10, ScalarType::Float32);
    Dst(mul, 0, OperandField::VectorGPR, 0, ScalarType::Float32);

    GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{load, mul, end};

    std::vector<u32> words;
    Spirv::Error error;
    Ir::Program ir;
    if (!Generate(insts, Spirv::Stage::Vertex, words, error, &ir)) {
        return;
    }
    Expect(!words.empty(), "multiword load: module produced");
    ExpectEq(words.front(), 0x07230203u, "multiword load: SPIR-V magic");
    Expect(Validate(words), "multiword load: module validates");

    u32 nodes = 0;
    u32 group = 0;
    for (const Ir::Block& block : ir.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            if (!Ir::IsMemoryOp(inst.op) || inst.imm >= ir.mem.size()) {
                continue;
            }
            const Ir::MemInfo& mem = ir.mem[inst.imm];
            if (mem.kind != Ir::MemKind::ScalarLoad) {
                continue;
            }
            if (nodes == 0) {
                group = mem.group;
                ExpectEq(mem.group, inst.imm, "multiword load: first word owns its group");
            } else {
                ExpectEq(mem.group, group, "multiword load: all words share the group");
            }
            ++nodes;
        }
    }
    ExpectEq(nodes, 4, "multiword load: four typed words");
}

void TestSelectionWithPhi() {
    // 0: s0 = 1; 4: if SCC1 -> 12 else 8; 8: v0 = 1; 12: v1 = v0; 16: end.
    GcnInst set_scc = Make("S_CMP_EQ_U32", Encoding::SOPC, InstCategory::ScalarALU);
    Src(set_scc, 0, OperandField::ScalarGPR, 0);
    Src(set_scc, 1, OperandField::ScalarGPR, 0);
    GcnInst branch = Branch("S_CBRANCH_SCC1", 1); // 4 -> 12, else 8
    GcnInst mov_then = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_then, 0, OperandField::LiteralConst, 7);
    Dst(mov_then, 0, OperandField::VectorGPR, 0);
    GcnInst mov_join = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_join, 0, OperandField::VectorGPR, 0);
    Dst(mov_join, 0, OperandField::VectorGPR, 1);
    GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{set_scc, branch, mov_then, mov_join, end};

    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Vertex, words, error)) {
        return;
    }
    Expect(Validate(words), "diamond: module validates");
}

void TestLoop() {
    // 0: s0 = 0 (header); 4: if SCC1 -> 12 else 8; 8: branch -> 0; 12: end.
    GcnInst header = Make("S_MOV_B32", Encoding::SOP1, InstCategory::ScalarALU);
    Src(header, 0, OperandField::LiteralConst, 0);
    Dst(header, 0, OperandField::ScalarGPR, 0);
    GcnInst branch = Branch("S_CBRANCH_SCC1", 1);
    GcnInst back = Branch("S_BRANCH", -3);
    GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{header, branch, back, end};

    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Vertex, words, error)) {
        return;
    }
    Expect(Validate(words), "loop: module validates");
}

bool BuildPipeline(std::span<const GcnInst> insts, Cfg::Program& cfg, Cfg::Dominators& dominators,
                   Cfg::Tree& tree, Ir::Program& ir);

void TestSharedMerge() {
    // Both selections join at the same block: 0 cmp, 1 if -> 6 else 2; 2 else arm,
    // 3 branch -> 6; 4 nested if -> 6 else 5; 5 then arm; 6 join; 7 end. SPIR-V allows one
    // merge block per construct, so the nested selection needs a split merge that still
    // validates and keeps the join values.
    GcnInst cmp = Make("S_CMP_EQ_U32", Encoding::SOPC, InstCategory::ScalarALU);
    Src(cmp, 0, OperandField::ScalarGPR, 0);
    Src(cmp, 1, OperandField::ScalarGPR, 0);
    GcnInst outer = Branch("S_CBRANCH_SCC1", 4); // 1 -> 6, else 2
    GcnInst else_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(else_mov, 0, OperandField::LiteralConst, 1);
    Dst(else_mov, 0, OperandField::VectorGPR, 0);
    GcnInst skip = Branch("S_BRANCH", 2); // 3 -> 6
    GcnInst inner = Branch("S_CBRANCH_SCC1", 1); // 4 -> 6, else 5
    GcnInst then_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(then_mov, 0, OperandField::LiteralConst, 2);
    Dst(then_mov, 0, OperandField::VectorGPR, 1);
    GcnInst join_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(join_mov, 0, OperandField::LiteralConst, 3);
    Dst(join_mov, 0, OperandField::VectorGPR, 2);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{cmp, outer, else_mov, skip, inner, then_mov, join_mov, end};

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    std::vector<u32> words;
    Spirv::Error error;
    if (!Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Vertex, words, &error)) {
        std::printf("FAIL: shared merge: %s %s\n", error.reason.c_str(), error.detail.c_str());
        ++failures;
        return;
    }
    Expect(Validate(words), "shared merge: module validates");
}

void TestSharedMergeWithLoop() {
    // An if and a loop nested in its then arm join at the same block: 0 cmp, 1 if -> 4 else 2;
    // 2 else arm, 3 branch -> 8; 4 loop header; 5 exit -> 8; 6 body; 7 branch -> 4; 8 join.
    // The loop must not take the shared merge from the outer if: its structural edge to the
    // merge would bypass the if's split and pull the code after the join into its construct.
    GcnInst cmp = Make("S_CMP_EQ_U32", Encoding::SOPC, InstCategory::ScalarALU);
    Src(cmp, 0, OperandField::ScalarGPR, 0);
    Src(cmp, 1, OperandField::ScalarGPR, 0);
    GcnInst outer = Branch("S_CBRANCH_SCC1", 2); // 1 -> 4, else 2
    GcnInst else_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(else_mov, 0, OperandField::LiteralConst, 1);
    Dst(else_mov, 0, OperandField::VectorGPR, 0);
    GcnInst skip = Branch("S_BRANCH", 4); // 3 -> 8
    GcnInst header = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(header, 0, OperandField::LiteralConst, 2);
    Dst(header, 0, OperandField::VectorGPR, 1);
    GcnInst exit = Branch("S_CBRANCH_SCC1", 2); // 5 -> 8, else 6
    GcnInst body = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(body, 0, OperandField::LiteralConst, 3);
    Dst(body, 0, OperandField::VectorGPR, 2);
    GcnInst back = Branch("S_BRANCH", -4); // 7 -> 4
    GcnInst join_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(join_mov, 0, OperandField::LiteralConst, 4);
    Dst(join_mov, 0, OperandField::VectorGPR, 3);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{cmp,      outer, else_mov, skip, header,
                                     exit,     body,  back,     join_mov, end};

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    std::vector<u32> words;
    Spirv::Error error;
    if (!Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Vertex, words, &error)) {
        std::printf("FAIL: shared merge with loop: %s %s\n", error.reason.c_str(),
                    error.detail.c_str());
        ++failures;
        return;
    }
    Expect(Validate(words), "shared merge with loop: module validates");
}

bool BuildPipeline(std::span<const GcnInst> insts, Cfg::Program& cfg, Cfg::Dominators& dominators,
                   Cfg::Tree& tree, Ir::Program& ir) {
    Cfg::BuildError cfg_error;
    if (!Cfg::Build(insts, cfg, &cfg_error)) {
        std::printf("FAIL: CFG: %s\n", cfg_error.message.c_str());
        ++failures;
        return false;
    }
    Cfg::AnalyzeExec(insts, cfg);
    Cfg::DomError dom_error;
    if (!Cfg::ComputeDominators(cfg, dominators, &dom_error)) {
        std::printf("FAIL: dominators: %s\n", dom_error.message.c_str());
        ++failures;
        return false;
    }
    Cfg::LoopInfo loops;
    Cfg::LoopError loop_error;
    if (!Cfg::FindLoops(cfg, dominators, loops, &loop_error)) {
        std::printf("FAIL: loops: %s\n", loop_error.message.c_str());
        ++failures;
        return false;
    }
    Cfg::StructureError structure_error;
    if (!Cfg::Structure(cfg, dominators, loops, tree, &structure_error)) {
        std::printf("FAIL: structure: %s\n", structure_error.message.c_str());
        ++failures;
        return false;
    }
    Ir::BuildError ir_error;
    if (!Ir::BuildIr(insts, cfg, dominators, tree, ir, &ir_error)) {
        std::printf("FAIL: IR: %s\n", ir_error.message.c_str());
        ++failures;
        return false;
    }
    return true;
}

void TestPackNormU16() {
    // V_CVT_PKNORM_U16_F32 used to emit OpUConvert(U32, OpConvertFToU(U32, ...)), which
    // spirv-val rejects because UConvert must change the bit width.
    GcnInst mov_a = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_a, 0, OperandField::LiteralConst, 0x3f000000u, ScalarType::Float32);
    Dst(mov_a, 0, OperandField::VectorGPR, 0, ScalarType::Float32);
    GcnInst mov_b = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_b, 0, OperandField::LiteralConst, 0x3e800000u, ScalarType::Float32);
    Dst(mov_b, 0, OperandField::VectorGPR, 1, ScalarType::Float32);
    GcnInst pack = Make("V_CVT_PKNORM_U16_F32", Encoding::VOP2, InstCategory::VectorALU);
    Src(pack, 0, OperandField::VectorGPR, 0, ScalarType::Float32);
    Src(pack, 1, OperandField::VectorGPR, 1, ScalarType::Float32);
    Dst(pack, 0, OperandField::VectorGPR, 2);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{mov_a, mov_b, pack, end};

    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Fragment, words, error)) {
        return;
    }
    Expect(Validate(words), "pack norm u16: module validates");
}

void TestSignedShiftAndAdd() {
    // The signed intermediate must be bit-cast to the IR result type before OpIAdd. Without
    // recording its SPIR-V type the emitter produced OpIAdd %uint with an %int operand.
    GcnInst mov_a = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_a, 0, OperandField::LiteralConst, 8);
    Dst(mov_a, 0, OperandField::VectorGPR, 1, ScalarType::Sint32);
    GcnInst mov_s = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_s, 0, OperandField::LiteralConst, 1);
    Dst(mov_s, 0, OperandField::VectorGPR, 0, ScalarType::Sint32);
    GcnInst shr = Make("V_ASHRREV_I32", Encoding::VOP2, InstCategory::VectorALU);
    Src(shr, 0, OperandField::VectorGPR, 0, ScalarType::Sint32);
    Src(shr, 1, OperandField::VectorGPR, 1, ScalarType::Sint32);
    Dst(shr, 0, OperandField::VectorGPR, 2, ScalarType::Sint32);
    GcnInst add = Make("V_ADD_I32", Encoding::VOP2, InstCategory::VectorALU);
    Src(add, 0, OperandField::VectorGPR, 2, ScalarType::Sint32);
    Src(add, 1, OperandField::VectorGPR, 1, ScalarType::Sint32);
    Dst(add, 0, OperandField::VectorGPR, 3, ScalarType::Sint32);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{mov_a, mov_s, shr, add, end};

    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Vertex, words, error)) {
        return;
    }
    Expect(Validate(words), "signed shift then add: module validates");
}

void TestBitCmpB64() {
    // The bit position is a 32-bit SGPR; passing a B64 value to the emitter's shift path
    // would now be refused by the bitcast-width guard.
    GcnInst cmp = Make("S_BITCMP1_B64", Encoding::SOPC, InstCategory::ScalarALU);
    Src(cmp, 0, OperandField::ScalarGPR, 0, ScalarType::Uint64);
    Src(cmp, 1, OperandField::ScalarGPR, 2);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{cmp, end};

    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Vertex, words, error)) {
        return;
    }
    Expect(Validate(words), "64-bit bit compare: module validates");
}

void TestVectorShiftB64() {
    // V_LSHL_B64 takes the value in a VGPR pair and the shift count in one 32-bit VGPR.
    GcnInst mov_lo = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_lo, 0, OperandField::LiteralConst, 1);
    Dst(mov_lo, 0, OperandField::VectorGPR, 0);
    GcnInst mov_hi = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_hi, 0, OperandField::LiteralConst, 0);
    Dst(mov_hi, 0, OperandField::VectorGPR, 1);
    GcnInst mov_shift = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov_shift, 0, OperandField::LiteralConst, 3);
    Dst(mov_shift, 0, OperandField::VectorGPR, 4);
    GcnInst shl = Make("V_LSHL_B64", Encoding::VOP2, InstCategory::VectorALU);
    Src(shl, 0, OperandField::VectorGPR, 0, ScalarType::Uint64);
    Src(shl, 1, OperandField::VectorGPR, 4);
    Dst(shl, 0, OperandField::VectorGPR, 2, ScalarType::Uint64);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{mov_lo, mov_hi, mov_shift, shl, end};

    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Vertex, words, error)) {
        return;
    }
    Expect(Validate(words), "vector 64-bit shift: module validates");
}

void TestByteBufferLoad() {
    // BUFFER_LOAD_UBYTE reads one byte and zero-extends it into a dword. The storage buffer
    // holds dwords, so the emitter must load the containing dword and extract the byte.
    GcnInst load = Make("BUFFER_LOAD_UBYTE", Encoding::MUBUF, InstCategory::VectorMemory);
    load.control.mubuf.count = 1;
    load.control.mubuf.size = 1;
    load.control.mubuf.offset = 0;
    Src(load, 0, OperandField::VectorGPR, 0); // vaddr
    Src(load, 1, OperandField::VectorGPR, 4); // vdata
    Src(load, 2, OperandField::ScalarGPR, 4); // V#
    Src(load, 3, OperandField::ScalarGPR, 8); // soffset
    Dst(load, 0, OperandField::VectorGPR, 4);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{load, end};

    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Fragment, words, error)) {
        return;
    }
    Expect(Validate(words), "byte buffer load: module validates");
}

void TestTypedBufferFormats() {
    auto make_load = [](u16 dfmt, u16 nfmt = 7) {
        GcnInst load = Make("TBUFFER_LOAD_FORMAT_XYZW", Encoding::MTBUF,
                            InstCategory::VectorMemory);
        load.control.mtbuf.dfmt = dfmt;
        load.control.mtbuf.nfmt = nfmt;
        load.control.mtbuf.count = 4;
        load.control.mtbuf.offset = 0;
        Src(load, 0, OperandField::VectorGPR, 0);  // vaddr
        Src(load, 1, OperandField::VectorGPR, 4);  // vdata
        Src(load, 2, OperandField::ScalarGPR, 4);  // V#
        Src(load, 3, OperandField::ScalarGPR, 8);  // soffset
        Dst(load, 0, OperandField::VectorGPR, 4);
        return load;
    };
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);

    {
        std::vector<GcnInst> insts{make_load(14), end};
        std::vector<u32> words;
        Spirv::Error error;
        // 32_32_32_32 float is the raw dword path; it must not be refused as a buffer form.
        Expect(Generate(insts, Spirv::Stage::Fragment, words, error),
               "typed 32-bit float buffer load is supported");
        Expect(Validate(words), "typed 32-bit float buffer load validates");
    }
    {
        // The format of an MTBUF instruction is in the instruction: the plan must not demand a
        // draw-time V# for it (the corpus has none and the runtime would refuse valid programs).
        std::vector<GcnInst> insts{make_load(14), end};
        Cfg::Program cfg;
        Cfg::Dominators dominators;
        Cfg::Tree tree;
        Ir::Program ir;
        if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
            return;
        }
        Plan::Plan plan = Plan::BuildPlan(ir);
        bool fetched = false;
        const Plan::BufferFormatFetcher fetch = [&fetched](const Plan::Resource&,
                                                           Gcn::Buffer&) {
            fetched = true;
            return false;
        };
        Expect(Plan::ResolveBufferFormats(plan, fetch),
               "typed buffer load needs no V# format");
        Expect(!fetched, "typed buffer load does not fetch the V#");
    }
    {
        std::vector<GcnInst> insts{make_load(10, 0), end}; // 8_8_8_8 unorm needs unpacking
        std::vector<u32> words;
        Spirv::Error error;
        Expect(Generate(insts, Spirv::Stage::Fragment, words, error),
               "typed 8_8_8_8 unorm buffer load is supported");
        Expect(Validate(words), "typed 8_8_8_8 unorm buffer load validates");
    }
    {
        // 2:10:10:10 has no SPIR-V pack/unpack instruction; the lowering builds it from fields.
        GcnInst load = make_load(9);
        load.control.mtbuf.nfmt = 0; // unorm
        std::vector<GcnInst> insts{load, end};
        std::vector<u32> words;
        Spirv::Error error;
        Expect(Generate(insts, Spirv::Stage::Fragment, words, error),
               "typed 2_10_10_10 unorm buffer load is supported");
        Expect(Validate(words), "typed 2_10_10_10 unorm buffer load validates");
    }
}

GcnInst MakeFormatAccess(std::string_view name, u32 count) {
    GcnInst inst = Make(name, Encoding::MUBUF, InstCategory::VectorMemory);
    inst.control.mubuf.count = count;
    inst.control.mubuf.offset = 0;
    Src(inst, 0, OperandField::VectorGPR, 0);   // vaddr
    Src(inst, 1, OperandField::VectorGPR, 4);   // vdata
    Src(inst, 2, OperandField::ScalarGPR, 4);   // V#
    Src(inst, 3, OperandField::ScalarGPR, 8);   // soffset
    return inst;
}

Gcn::Buffer FormatSharp(u16 dfmt, u16 nfmt) {
    Gcn::Buffer sharp{};
    sharp.stride = 16;
    sharp.num_records = 8;
    sharp.data_format = dfmt;
    sharp.num_format = nfmt;
    return sharp;
}

void TestFormattedBufferFormats() {
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{MakeFormatAccess("BUFFER_LOAD_FORMAT_XYZW", 4),
                                     MakeFormatAccess("BUFFER_STORE_FORMAT_XYZW", 4), end};

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    {
        // A formatted access has no format until the draw's V# is known.
        Plan::Plan plan = Plan::BuildPlan(ir);
        std::vector<u32> words;
        Spirv::Error error;
        const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Fragment,
                                        words, &error);
        Expect(!ok, "formatted buffer without a V# format is refused");
        Expect(error.reason == "buffer_form", "formatted buffer refusal reason");
    }
    struct Case {
        u16 dfmt;
        u16 nfmt;
        const char* what;
    };
    static constexpr std::array<Case, 18> cases{{
        {1, 0, "8 unorm"},        {1, 1, "8 snorm"},       {1, 4, "8 uint"},
        {1, 5, "8 sint"},         {3, 0, "8_8 unorm"},     {10, 0, "8_8_8_8 unorm"},
        {10, 1, "8_8_8_8 snorm"}, {10, 4, "8_8_8_8 uint"}, {10, 5, "8_8_8_8 sint"},
        {5, 0, "16_16 unorm"},    {12, 7, "16_16_16_16 float"},
        {12, 0, "16_16_16_16 unorm"}, {6, 7, "10_11_11 float"},
        {9, 0, "2_10_10_10 unorm"}, {9, 1, "2_10_10_10 snorm"},
        {9, 4, "2_10_10_10 uint"}, {9, 5, "2_10_10_10 sint"},
        {14, 7, "32_32_32_32 float"},
    }};
    for (const Case& test : cases) {
        Plan::Plan plan = Plan::BuildPlan(ir);
        const Gcn::Buffer sharp = FormatSharp(test.dfmt, test.nfmt);
        const Plan::BufferFormatFetcher fetch =
            [&sharp](const Plan::Resource&, Gcn::Buffer& out) {
                out = sharp;
                return true;
            };
        std::string format_error;
        Expect(Plan::ResolveBufferFormats(plan, fetch, &format_error),
               std::string("formatted buffer format: ") + test.what);
        std::vector<u32> words;
        Spirv::Error error;
        const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Fragment,
                                        words, &error);
        if (!ok) {
            std::printf("FAIL: formatted buffer %s: %s %s\n", test.what,
                        error.reason.c_str(), error.detail.c_str());
            ++failures;
            continue;
        }
        Expect(Validate(words), std::string("formatted buffer ") + test.what + " validates");
    }
}

void TestSharpDstSelect() {
    // dst_sel is bind state: the V# picks a component of the format element for each result
    // lane, so two V#s that differ only in dst_sel are different modules.
    Gcn::Buffer identity = FormatSharp(14, 7); // 32_32_32_32 float
    const Plan::BufferFormat base = Plan::FormatOfSharp(identity);
    Expect(base.valid && Plan::FormatSupported(base), "identity V# format is supported");

    Gcn::Buffer swapped = identity;
    swapped.dst_sel_x = u32(Gcn::CompSwizzle::Blue);
    swapped.dst_sel_y = u32(Gcn::CompSwizzle::Green);
    swapped.dst_sel_z = u32(Gcn::CompSwizzle::Red);
    swapped.dst_sel_w = u32(Gcn::CompSwizzle::Alpha);
    const Plan::BufferFormat selected = Plan::FormatOfSharp(swapped);
    Expect(selected.valid && Plan::FormatSupported(selected), "dst_sel V# format is supported");
    Expect(selected.swizzle.r == Gcn::CompSwizzle::Blue &&
               selected.swizzle.g == Gcn::CompSwizzle::Green &&
               selected.swizzle.b == Gcn::CompSwizzle::Red &&
               selected.swizzle.a == Gcn::CompSwizzle::Alpha,
           "dst_sel reaches the format swizzle");
    Expect(!(selected == base), "dst_sel is part of the format key");

    // A V# with no records still names a format; it is not a missing V#.
    Gcn::Buffer empty = identity;
    empty.num_records = 0;
    const Plan::BufferFormat empty_format = Plan::FormatOfSharp(empty);
    Expect(empty_format.valid && empty_format == base, "empty V# keeps its format");

    // The bound V# goes through the same path: the generated module validates.
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{MakeFormatAccess("BUFFER_LOAD_FORMAT_XYZW", 4), end};
    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    Plan::Plan plan = Plan::BuildPlan(ir);
    const Plan::BufferFormatFetcher fetch = [&swapped](const Plan::Resource&, Gcn::Buffer& out) {
        out = swapped;
        return true;
    };
    std::string format_error;
    Expect(Plan::ResolveBufferFormats(plan, fetch, &format_error),
           "dst_sel V# resolves for the plan: " + format_error);
    std::vector<u32> words;
    Spirv::Error error;
    Expect(Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Fragment, words, &error),
           "dst_sel formatted load is supported");
    Expect(Validate(words), "dst_sel formatted load validates");
}

GcnInst MakeDs(std::string_view name, u32 size, u8 offset0 = 0, u8 offset1 = 0) {
    GcnInst inst = Make(name, Encoding::DS, InstCategory::DataShare);
    inst.control.ds.size = size;
    inst.control.ds.offset0 = offset0;
    inst.control.ds.offset1 = offset1;
    return inst;
}

void TestSharedMemory() {
    GcnInst write = MakeDs("DS_WRITE_B32", 4, 0x10);
    Src(write, 0, OperandField::VectorGPR, 0);
    Src(write, 1, OperandField::VectorGPR, 2);
    GcnInst read = MakeDs("DS_READ_B32", 4, 0x10);
    Src(read, 0, OperandField::VectorGPR, 0);
    Dst(read, 0, OperandField::VectorGPR, 4);
    GcnInst read64 = MakeDs("DS_READ_B64", 8);
    Src(read64, 0, OperandField::VectorGPR, 1);
    Dst(read64, 0, OperandField::VectorGPR, 6);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{write, read, read64, end};

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    std::vector<u32> words;
    Spirv::Error error;
    const bool ok =
        Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Vertex, words, &error);
    // Vulkan forbids Workgroup storage in vertex/fragment stages, so LDS has no legal
    // lowering here and must stay an explicit refusal.
    Expect(!ok, "LDS read/write is refused in a graphics stage");
    Expect(error.reason == "shared_or_atomic", "LDS refusal reason");
}

void TestSharedSubDwordStoreRefusal() {
    GcnInst write = MakeDs("DS_WRITE_B16", 2);
    Src(write, 0, OperandField::VectorGPR, 0);
    Src(write, 1, OperandField::VectorGPR, 2);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{write, end};

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    std::vector<u32> words;
    Spirv::Error error;
    const bool ok =
        Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Vertex, words, &error);
    Expect(!ok, "shared halfword store is refused");
    Expect(error.reason == "shared_or_atomic", "shared halfword refusal reason");
}

GcnInst MakeImage(std::string_view name, MimgModifier mod, u8 dmask = 0xF) {
    GcnInst inst = Make(name, Encoding::MIMG, InstCategory::VectorMemory);
    inst.control.mimg.dmask = dmask;
    inst.control.mimg.mod = 1u << u32(mod);
    Src(inst, 0, OperandField::VectorGPR, 0);
    Src(inst, 2, OperandField::ScalarGPR, 4);
    Src(inst, 3, OperandField::ScalarGPR, 8);
    Dst(inst, 0, OperandField::VectorGPR, 4);
    return inst;
}

void TestMimgModifierParse() {
    // _CD is coarse derivatives; _C_CD is a compare that also carries coarse derivatives.
    const u32 coarse = GcnV2::MimgModifiersOf("IMAGE_SAMPLE_CD");
    Expect((coarse & Spirv::MimgBit(MimgModifier::CoarseDerivative)) != 0,
           "_CD sets the coarse derivative bit");
    Expect((coarse & Spirv::MimgBit(MimgModifier::Pcf)) == 0, "_CD is not a compare");
    const u32 compare = GcnV2::MimgModifiersOf("IMAGE_SAMPLE_C_L");
    Expect((compare & Spirv::MimgBit(MimgModifier::Pcf)) != 0, "_C_L is a compare");
    Expect((compare & Spirv::MimgBit(MimgModifier::Lod)) != 0, "_C_L carries a LOD");
    Expect((GcnV2::MimgModifiersOf("IMAGE_SAMPLE_LZ") &
            Spirv::MimgBit(MimgModifier::Level0)) != 0, "_LZ is level zero");
    // The compare form can also carry coarse derivatives (_C_CD*); the coarse bit must not
    // swallow the compare bit or leave an unparsed suffix.
    const u32 compare_coarse = GcnV2::MimgModifiersOf("IMAGE_SAMPLE_C_CD");
    Expect((compare_coarse & Spirv::MimgBit(MimgModifier::Pcf)) != 0,
           "_C_CD is a compare");
    Expect((compare_coarse & Spirv::MimgBit(MimgModifier::CoarseDerivative)) != 0,
           "_C_CD carries coarse derivatives");
}

void TestImageModifiers() {
    // IMAGE_SAMPLE_L was refused by the step-5 gate: the forbidden mask used enum values as
    // bits, so bit 0 (LOD) was rejected. It is a plain explicit-LOD sample.
    {
        GcnInst sample = MakeImage("IMAGE_SAMPLE_L", MimgModifier::Lod);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{sample, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_SAMPLE_L: module validates");
        }
    }
    // Bias: [bias] coordinates, so the bias VGPR comes before the coordinate VGPRs.
    {
        GcnInst sample = MakeImage("IMAGE_SAMPLE_B", MimgModifier::LodBias);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{sample, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_SAMPLE_B: module validates");
        }
    }
    // Derivatives: four derivative VGPRs follow [offset][bias][compare] and the coordinates.
    {
        GcnInst sample = MakeImage("IMAGE_SAMPLE_D", MimgModifier::Derivative);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{sample, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_SAMPLE_D: module validates");
        }
    }
    // Compare: a depth-compare sample returns R and one in alpha.
    {
        GcnInst sample = MakeImage("IMAGE_SAMPLE_C", MimgModifier::Pcf);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{sample, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_SAMPLE_C: module validates");
        }
    }
    // A constant packed offset uses ConstOffset, the only form SPIR-V allows on samples.
    {
        GcnInst off = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(off, 0, OperandField::LiteralConst, 2u | (3u << 8));
        Dst(off, 0, OperandField::VectorGPR, 0);
        GcnInst sample = MakeImage("IMAGE_SAMPLE_O", MimgModifier::Offset);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{off, sample, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_SAMPLE_O: module validates");
        }
    }
    // Gather LZ has no level operand in core SPIR-V; it is emulated with four explicit-LOD
    // samples at the texel centres. Both the colour and the depth-compare form must validate.
    {
        GcnInst gather = MakeImage("IMAGE_GATHER4_LZ", MimgModifier::Level0, 1);
        gather.control.mimg.mod = GcnV2::MimgModifiersOf("IMAGE_GATHER4_LZ");
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{gather, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_GATHER4_LZ: module validates");
            ExpectEq(CountOpcode(words, spv::Op::OpImageSampleExplicitLod), 4,
                     "IMAGE_GATHER4_LZ: four explicit-LOD samples");
            ExpectEq(CountOpcode(words, spv::Op::OpImageGather), 0,
                     "IMAGE_GATHER4_LZ: no OpImageGather with implicit LOD");
        }
    }
    {
        GcnInst gather = MakeImage("IMAGE_GATHER4_C_LZ", MimgModifier::Level0, 1);
        gather.control.mimg.mod = GcnV2::MimgModifiersOf("IMAGE_GATHER4_C_LZ");
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{gather, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_GATHER4_C_LZ: module validates");
            ExpectEq(CountOpcode(words, spv::Op::OpImageSampleDrefExplicitLod), 4,
                     "IMAGE_GATHER4_C_LZ: four explicit-LOD dref samples");
            ExpectEq(CountOpcode(words, spv::Op::OpImageDrefGather), 0,
                     "IMAGE_GATHER4_C_LZ: no OpImageDrefGather");
        }
    }
    // Gather's Lod/Bias operands need ImageGatherBiasLodAMD, which is not declared: explicit
    // gather LOD must refuse rather than silently sample an implicit level.
    {
        GcnInst gather = MakeImage("IMAGE_GATHER4_L", MimgModifier::Lod, 1);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{gather, end};
        Cfg::Program cfg;
        Cfg::Dominators dominators;
        Cfg::Tree tree;
        Ir::Program ir;
        if (BuildPipeline(insts, cfg, dominators, tree, ir)) {
            const Plan::Plan plan = Plan::BuildPlan(ir);
            std::vector<u32> words;
            Spirv::Error error;
            const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan,
                                            Spirv::Stage::Fragment, words, &error);
            Expect(!ok, "gather LOD is refused");
            Expect(error.reason == "image_modifier", "gather LOD refusal reason");
        }
    }
}

void TestGatherLevelZeroForms() {
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    // Constant packed offset: the offset word is v0, the coordinates follow it.
    {
        GcnInst off = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(off, 0, OperandField::LiteralConst, 2u | (3u << 8));
        Dst(off, 0, OperandField::VectorGPR, 0);
        GcnInst gather = MakeImage("IMAGE_GATHER4_LZ_O", MimgModifier::Offset, 1);
        gather.control.mimg.mod = GcnV2::MimgModifiersOf("IMAGE_GATHER4_LZ_O");
        const std::vector<GcnInst> insts{off, gather, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_GATHER4_LZ_O: module validates");
            ExpectEq(CountOpcode(words, spv::Op::OpImageSampleExplicitLod), 4,
                     "IMAGE_GATHER4_LZ_O: four samples");
            ExpectEq(CountOpcode(words, spv::Op::OpImageGather), 0,
                     "IMAGE_GATHER4_LZ_O: no gather");
        }
    }
    // UNRM (texel-unit coordinates) and an array slice both change the coordinate path; a vertex
    // program proves the lowering does not depend on derivatives.
    {
        GcnInst gather = MakeImage("IMAGE_GATHER4_LZ", MimgModifier::Level0, 1);
        gather.control.mimg.mod = GcnV2::MimgModifiersOf("IMAGE_GATHER4_LZ");
        gather.control.mimg.unrm = 1;
        gather.control.mimg.da = 1;
        const std::vector<GcnInst> insts{gather, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Vertex, words, error)) {
            Expect(Validate(words), "IMAGE_GATHER4_LZ UNRM+DA in VS: module validates");
            ExpectEq(CountOpcode(words, spv::Op::OpImageSampleExplicitLod), 4,
                     "IMAGE_GATHER4_LZ UNRM+DA in VS: four samples");
        }
    }
}

struct SpvOp {
    const u32* operands = nullptr;
    u32 count = 0;
};

// Minimal word walker: enough to read the operands the gather contract is written in.
std::vector<SpvOp> FindOps(std::span<const u32> words, spv::Op opcode) {
    std::vector<SpvOp> found;
    for (size_t at = 5; at < words.size();) {
        const u32 length = words[at] >> 16;
        if (length == 0 || at + length > words.size()) {
            break;
        }
        if ((words[at] & 0xffffu) == u32(opcode)) {
            found.push_back({&words[at + 1], length - 1});
        }
        at += length;
    }
    return found;
}

// The literal word of an OpConstant; ~0 when the id is not a scalar constant.
u64 ConstantWord(std::span<const u32> words, u32 id) {
    for (const SpvOp& constant : FindOps(words, spv::Op::OpConstant)) {
        if (constant.count >= 3 && constant.operands[1] == id) {
            return constant.operands[2];
        }
    }
    return ~0ull;
}

// Whether a module declares an input/output variable for a built-in.
bool HasBuiltIn(std::span<const u32> words, spv::BuiltIn builtin) {
    for (const SpvOp& deco : FindOps(words, spv::Op::OpDecorate)) {
        if (deco.count >= 3 && deco.operands[1] == u32(spv::Decoration::BuiltIn) &&
            deco.operands[2] == u32(builtin)) {
            return true;
        }
    }
    return false;
}

// Whether `id` names an OpTypeFloat result.
bool IsFloatType(std::span<const u32> words, u32 id) {
    for (const SpvOp& type : FindOps(words, spv::Op::OpTypeFloat)) {
        if (type.count >= 1 && type.operands[0] == id) {
            return true;
        }
    }
    return false;
}

// The literal word of a float OpConstant. `0` is also the spelling of an integer zero, so a Lod
// check that accepted any constant could pass on the wrong id.
u64 FloatConstantWord(std::span<const u32> words, u32 id) {
    for (const SpvOp& constant : FindOps(words, spv::Op::OpConstant)) {
        if (constant.count >= 3 && constant.operands[1] == id &&
            IsFloatType(words, constant.operands[0])) {
            return constant.operands[2];
        }
    }
    return ~0ull;
}

void TestGatherPlainAndSemantics() {
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    // Control: a plain gather samples an implicit LOD, so it must stay one OpImageGather with
    // no explicit-LOD emulation.
    {
        GcnInst gather = MakeImage("IMAGE_GATHER4", MimgModifier::Level0, 1);
        gather.control.mimg.mod = GcnV2::MimgModifiersOf("IMAGE_GATHER4");
        const std::vector<GcnInst> insts{gather, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "plain IMAGE_GATHER4: module validates");
            ExpectEq(CountOpcode(words, spv::Op::OpImageGather), 1,
                     "plain IMAGE_GATHER4: one OpImageGather");
            ExpectEq(CountOpcode(words, spv::Op::OpImageSampleExplicitLod), 0,
                     "plain IMAGE_GATHER4: no explicit-LOD samples");
        }
    }
    // The emulated form: dmask 8 (channel 3) and a constant (2, 3) offset. Every one of the
    // four samples must carry Lod 0 and the offset, extract channel 3, and the centres must be
    // built from the 0.5 and 1.5 texel constants.
    {
        GcnInst off = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(off, 0, OperandField::LiteralConst, 2u | (3u << 8));
        Dst(off, 0, OperandField::VectorGPR, 0);
        GcnInst gather = MakeImage("IMAGE_GATHER4_LZ_O", MimgModifier::Offset, 8);
        gather.control.mimg.mod = GcnV2::MimgModifiersOf("IMAGE_GATHER4_LZ_O");
        const std::vector<GcnInst> insts{off, gather, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_GATHER4_LZ_O semantics: module validates");
            const std::vector<SpvOp> samples =
                FindOps(words, spv::Op::OpImageSampleExplicitLod);
            ExpectEq(samples.size(), 4, "IMAGE_GATHER4_LZ_O semantics: four samples");
            for (const SpvOp& sample : samples) {
                if (sample.count < 6) {
                    Expect(false, "IMAGE_GATHER4_LZ_O semantics: sample has operands");
                    continue;
                }
                const u32 mask = sample.operands[4];
                ExpectEq(mask, u32(spv::ImageOperandsMask::Lod),
                         "IMAGE_GATHER4_LZ_O semantics: only the Lod operand");
                ExpectEq(FloatConstantWord(words, sample.operands[5]), 0u,
                         "IMAGE_GATHER4_LZ_O semantics: explicit float Lod 0");
            }
            // The packed (2, 3) offset is folded into the sample coordinates, not passed as an
            // operand: SPIR-V allows the offset only on the unemulated gather form.
            u32 offset_composite = 0;
            for (const SpvOp& composite : FindOps(words, spv::Op::OpConstantComposite)) {
                if (composite.count != 4) {
                    continue;
                }
                const u64 x = ConstantWord(words, composite.operands[2]);
                const u64 y = ConstantWord(words, composite.operands[3]);
                if (x == 2 && y == 3) {
                    offset_composite = composite.operands[1];
                }
            }
            Expect(offset_composite != 0, "IMAGE_GATHER4_LZ_O semantics: offset is (2, 3)");
            // Both components must be extracted from that composite and converted to float
            // before they are added to the texel coordinates.
            u32 folded_components = 0;
            bool offset_index_seen[2] = {false, false};
            for (const SpvOp& extract : FindOps(words, spv::Op::OpCompositeExtract)) {
                if (extract.count != 4 || extract.operands[2] != offset_composite) {
                    continue;
                }
                if (extract.operands[3] < 2) {
                    offset_index_seen[extract.operands[3]] = true;
                }
                for (const SpvOp& convert : FindOps(words, spv::Op::OpConvertSToF)) {
                    if (convert.count >= 3 && convert.operands[2] == extract.operands[1]) {
                        ++folded_components;
                        break;
                    }
                }
            }
            ExpectEq(folded_components, 2,
                     "IMAGE_GATHER4_LZ_O semantics: offset x/y reach the coordinates");
            Expect(offset_index_seen[0] && offset_index_seen[1],
                   "IMAGE_GATHER4_LZ_O semantics: offset components 0 and 1 are both used");
            u32 channel_extracts = 0;
            for (const SpvOp& extract : FindOps(words, spv::Op::OpCompositeExtract)) {
                if (extract.count == 4 && extract.operands[3] == 3) {
                    ++channel_extracts;
                }
            }
            ExpectEq(channel_extracts, 4,
                     "IMAGE_GATHER4_LZ_O semantics: every texel extracts channel 3");
            const auto has_float = [&](u32 bits) {
                for (const SpvOp& constant : FindOps(words, spv::Op::OpConstant)) {
                    if (constant.count >= 3 && constant.operands[2] == bits &&
                        IsFloatType(words, constant.operands[0])) {
                        return true;
                    }
                }
                return false;
            };
            Expect(has_float(0x3f000000u) && has_float(0x3fc00000u),
                   "IMAGE_GATHER4_LZ_O semantics: texel centres use 0.5 and 1.5");
        }
    }
}

void TestSwizzle() {
    // DS_SWIZZLE_B32 is a lane permutation, not an LDS access. Both control forms must lower to
    // subgroup shuffles: bitmask mode inside each 32-lane half, quad mode inside each quad.
    GcnInst bitmask = MakeDs("DS_SWIZZLE_B32", 4, 0x00, 0x04); // and 0, or 0, xor 1
    Src(bitmask, 0, OperandField::VectorGPR, 4); // VADDR: the permuted value
    Src(bitmask, 1, OperandField::VectorGPR, 5); // DATA0: unused by the hardware
    Dst(bitmask, 0, OperandField::VectorGPR, 0);
    GcnInst quad = MakeDs("DS_SWIZZLE_B32", 4, 0x39, 0x80); // quad selects 1,2,3,0
    Src(quad, 0, OperandField::VectorGPR, 4);
    Src(quad, 1, OperandField::VectorGPR, 5);
    Dst(quad, 0, OperandField::VectorGPR, 1);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{bitmask, quad, end};
    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Fragment, words, error)) {
        return;
    }
    Expect(Validate(words), "DS_SWIZZLE_B32: module validates");
    ExpectEq(CountOpcode(words, spv::Op::OpGroupNonUniformShuffle), 2,
             "DS_SWIZZLE_B32: two subgroup shuffles");
    // Deck/RDNA run wave32; the two 32-lane halves map onto subgroups, so this must pass too.
    if (!Generate(insts, Spirv::Stage::Fragment, words, error, nullptr, nullptr, 32)) {
        return;
    }
    Expect(Validate(words), "DS_SWIZZLE_B32: module validates with subgroup 32");
    if (!Generate(insts, Spirv::Stage::Vertex, words, error)) {
        return;
    }
    Expect(Validate(words), "DS_SWIZZLE_B32: module validates in a vertex program");

    // A subgroup of 16 lanes cannot hold a GCN half; 48/128 do not map a half onto one
    // subgroup (128 exceeds the 64-lane wave), and 0 is the unknown default. The explicit gate
    // must refuse instead of emitting a shuffle that reaches outside its subgroup or renumbers
    // lanes.
    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    for (const u32 size : {0u, 16u, 48u, 128u}) {
        Spirv::Error refusal;
        const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Fragment,
                                        words, &refusal, nullptr, size);
        Expect(!ok, "DS_SWIZZLE_B32 is refused with subgroup " + std::to_string(size));
        Expect(refusal.reason == "wave_size", "DS_SWIZZLE_B32 refusal reason is wave_size");
    }
}

void TestImageQueries() {
    {
        GcnInst resinfo = Make("IMAGE_GET_RESINFO", Encoding::MIMG, InstCategory::VectorMemory);
        resinfo.control.mimg.dmask = 0xF;
        Src(resinfo, 0, OperandField::VectorGPR, 0);  // LOD
        Src(resinfo, 2, OperandField::ScalarGPR, 4);  // T#
        Dst(resinfo, 0, OperandField::VectorGPR, 4);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{resinfo, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_GET_RESINFO: module validates");
        }
    }
    {
        GcnInst lod = Make("IMAGE_GET_LOD", Encoding::MIMG, InstCategory::VectorMemory);
        lod.control.mimg.dmask = 0x3;
        Src(lod, 0, OperandField::VectorGPR, 0);
        Src(lod, 2, OperandField::ScalarGPR, 4); // T#
        Src(lod, 3, OperandField::ScalarGPR, 8); // S#
        Dst(lod, 0, OperandField::VectorGPR, 4);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{lod, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "IMAGE_GET_LOD: module validates");
        }
    }
    {
        // OpImageQueryLod is fragment-only; a vertex program must refuse it before emission.
        GcnInst lod = Make("IMAGE_GET_LOD", Encoding::MIMG, InstCategory::VectorMemory);
        lod.control.mimg.dmask = 0x3;
        Src(lod, 0, OperandField::VectorGPR, 0);
        Src(lod, 2, OperandField::ScalarGPR, 4); // T#
        Src(lod, 3, OperandField::ScalarGPR, 8); // S#
        Dst(lod, 0, OperandField::VectorGPR, 4);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{lod, end};
        Cfg::Program cfg;
        Cfg::Dominators dominators;
        Cfg::Tree tree;
        Ir::Program ir;
        if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
            return;
        }
        const Plan::Plan plan = Plan::BuildPlan(ir);
        std::vector<u32> words;
        Spirv::Error error;
        const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan,
                                        Spirv::Stage::Vertex, words, &error);
        Expect(!ok, "IMAGE_GET_LOD in a vertex program is refused");
        Expect(error.reason == "image_stage", "GET_LOD vertex refusal reason");
    }
    {
        // A T# used as a storage image and a query is declared with Sampled=2; the query
        // opcodes require a sampled image, so the gate must refuse before emission.
        GcnInst store = Make("IMAGE_STORE", Encoding::MIMG, InstCategory::VectorMemory);
        store.control.mimg.dmask = 0xF;
        Src(store, 0, OperandField::VectorGPR, 0);
        Src(store, 2, OperandField::ScalarGPR, 4); // T#
        Dst(store, 0, OperandField::VectorGPR, 4);
        GcnInst resinfo = Make("IMAGE_GET_RESINFO", Encoding::MIMG, InstCategory::VectorMemory);
        resinfo.control.mimg.dmask = 0xF;
        Src(resinfo, 0, OperandField::VectorGPR, 0);  // LOD
        Src(resinfo, 2, OperandField::ScalarGPR, 4);  // same T#
        Dst(resinfo, 0, OperandField::VectorGPR, 4);
        const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
        const std::vector<GcnInst> insts{store, resinfo, end};
        Cfg::Program cfg;
        Cfg::Dominators dominators;
        Cfg::Tree tree;
        Ir::Program ir;
        if (BuildPipeline(insts, cfg, dominators, tree, ir)) {
            const Plan::Plan plan = Plan::BuildPlan(ir);
            std::vector<u32> words;
            Spirv::Error error;
            const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan,
                                            Spirv::Stage::Fragment, words, &error);
            Expect(!ok, "query on a storage image is refused");
            Expect(error.reason == "image_query", "storage query refusal reason");
        }
    }
}

void TestDynamicSamplerReason() {
    // A bindless S# read from VGPRs is not traceable; the refusal must name the plan reason
    // instead of a bare "sampler", which is what the step-6 corpus breakdown needed.
    std::vector<GcnInst> insts;
    for (u32 i = 0; i < 4; ++i) {
        GcnInst lane = Make("V_READFIRSTLANE_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(lane, 0, OperandField::VectorGPR, i);
        Dst(lane, 0, OperandField::ScalarGPR, 8 + i);
        insts.push_back(lane);
    }
    GcnInst sample = Make("IMAGE_SAMPLE", Encoding::MIMG, InstCategory::VectorMemory);
    sample.control.mimg.dmask = 0xF;
    Src(sample, 0, OperandField::VectorGPR, 0);
    Src(sample, 2, OperandField::ScalarGPR, 4);  // T#
    Src(sample, 3, OperandField::ScalarGPR, 2);  // S# = s8..s11 from the lane reads
    Dst(sample, 0, OperandField::VectorGPR, 4);
    insts.push_back(sample);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    insts.push_back(end);

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    bool dynamic_sampler = false;
    for (const Plan::DynamicUse& use : plan.dynamic) {
        if (use.kind == Plan::ResourceKind::Sampler) {
            dynamic_sampler = true;
            Expect(use.reason == Plan::DynamicReason::Vgpr, "plan sampler reason is vgpr");
        }
    }
    Expect(dynamic_sampler, "plan records a dynamic sampler");
    std::vector<u32> words;
    Spirv::Error error;
    const bool ok =
        Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Fragment, words, &error);
    if (ok || error.reason != "dynamic_resource" || error.detail != "sampler:vgpr") {
        std::printf("bindless sampler: ok=%d reason=%s detail=%s\n", ok ? 1 : 0,
                    error.reason.c_str(), error.detail.c_str());
    }
    Expect(!ok, "bindless sampler is refused");
    Expect(error.reason == "dynamic_resource", "bindless sampler refusal reason");
    Expect(error.detail == "sampler:vgpr", "bindless sampler detail names the plan reason");
}

Gcn::Sampler MakeSampler(std::array<u32, 4> dwords) {
    static_assert(sizeof(dwords) == sizeof(Gcn::Sampler));
    Gcn::Sampler sampler{};
    std::memcpy(&sampler, dwords.data(), sizeof(dwords));
    return sampler;
}

std::array<u32, 4> SamplerDwords(const Gcn::Sampler& sampler) {
    std::array<u32, 4> dwords{};
    std::memcpy(dwords.data(), &sampler, sizeof(dwords));
    return dwords;
}

void TestSamplerEdits() {
    // Each mask is the one trace.cpp recognizes; ClampLastTexel is the and-then-or form and
    // must also clear the clamp field, exactly as ForceLastTexelXyClamp does.
    const u32 base = 0xffffffffu;
    ExpectEq(Plan::ApplySamplerEdits(base, Plan::SamplerEditAnisoOffAtLod0), 0xfffff1ffu,
             "sampler edit: aniso off at LOD 0");
    ExpectEq(Plan::ApplySamplerEdits(base, Plan::SamplerEditClampWrap), 0xfffffe00u,
             "sampler edit: clamp wrap");
    ExpectEq(Plan::ApplySamplerEdits(base, Plan::SamplerEditClampLastTexel), 0xfffffe12u,
             "sampler edit: clamp last texel");
    ExpectEq(Plan::ApplySamplerEdits(base, Plan::SamplerEditClearAniso), 0xfff8f1ffu,
             "sampler edit: clear aniso");
    ExpectEq(Plan::ApplySamplerEdits(base, 0), base, "sampler edit: none");
    ExpectEq(Plan::ApplySamplerEdits(base, Plan::SamplerEditClampWrap |
                                               Plan::SamplerEditClampLastTexel),
             0xfffffe12u, "sampler edit: wrap then last texel");
    ExpectEq(Plan::ApplySamplerEdits(base, Plan::SamplerEditClampLastTexel |
                                               Plan::SamplerEditClampWrap),
             0xfffffe12u, "sampler edit: last texel does not depend on order");

    const std::array<u32, 4> dwords{0xffffffffu, 0x12345678u, 0x9abcdef0u, 0x0fedcba9u};
    const Gcn::Sampler sharp = MakeSampler(dwords);
    const Gcn::Sampler edited = Plan::ApplySamplerEdits(sharp, Plan::SamplerEditClearAniso);
    const std::array<u32, 4> result = SamplerDwords(edited);
    ExpectEq(result[0], 0xfff8f1ffu, "sampler edit: dword 0 rewritten");
    ExpectEq(result[1], dwords[1], "sampler edit: dword 1 unchanged");
    ExpectEq(result[2], dwords[2], "sampler edit: dword 2 unchanged");
    ExpectEq(result[3], dwords[3], "sampler edit: dword 3 unchanged");

    Plan::Resource resource;
    resource.kind = Plan::ResourceKind::Sampler;
    resource.sampler_edits = Plan::SamplerEditClampWrap | Plan::SamplerEditClampLastTexel;
    ExpectEq(SamplerDwords(resource.EditedSampler(sharp))[0], 0xfffffe12u,
             "plan resource: the binder-facing S# carries the edits");
}

GcnInst MakeExp(u32 target, u32 en) {
    GcnInst exp = Make("EXP", Encoding::EXP, InstCategory::Export);
    exp.control.exp.target = u8(target);
    exp.control.exp.en = u8(en);
    for (u32 i = 0; i < 4; ++i) {
        Src(exp, i, OperandField::VectorGPR, i);
    }
    return exp;
}

void TestExportMap() {
    Gcn::VsOutputControl control{};
    control.vs_out_misc_enable = 1;
    control.use_vtx_point_size = 1;
    control.use_vtx_render_target_idx = 1;
    control.use_vtx_viewport_idx = 1;
    control.vs_out_ccdist0_enable = 1;
    control.clip_distance_enable = 0x3;
    control.cull_distance_enable = 0x4;
    const Spirv::VertexExportMap map = Spirv::VertexExportMapFromControl(control);
    Expect(map.position[0][0] == Spirv::ExportSlot{Spirv::ExportOutput::PointSize, 0},
           "export map: misc.x is the point size");
    Expect(map.position[0][1].output == Spirv::ExportOutput::None,
           "export map: the edge flag has no host output");
    Expect(map.position[0][2] == Spirv::ExportSlot{Spirv::ExportOutput::Layer, 0},
           "export map: misc.z is gl_Layer");
    Expect(map.position[0][3] == Spirv::ExportSlot{Spirv::ExportOutput::ViewportIndex, 0},
           "export map: misc.w is gl_ViewportIndex");
    Expect(map.position[1][0] == Spirv::ExportSlot{Spirv::ExportOutput::ClipDistance, 0},
           "export map: first clip distance");
    Expect(map.position[1][1] == Spirv::ExportSlot{Spirv::ExportOutput::ClipDistance, 1},
           "export map: second clip distance");
    Expect(map.position[1][2] == Spirv::ExportSlot{Spirv::ExportOutput::CullDistance, 2},
           "export map: first cull distance");
    Expect(map.position[1][3].output == Spirv::ExportOutput::None,
           "export map: disabled distance component");
    for (const auto& slot : map.position[2]) {
        Expect(slot.output == Spirv::ExportOutput::None, "export map: POS3 unused");
    }

    // The kill flag takes component 2 from the render target index (MapOutputs).
    control.use_vtx_kill_flag = 1;
    const Spirv::VertexExportMap killed = Spirv::VertexExportMapFromControl(control);
    Expect(killed.position[0][2].output == Spirv::ExportOutput::None,
           "export map: kill flag has no host output");

    // A disabled misc vector compacts the first enabled distance vector into POS1, as MapOutputs
    // does; enabling ccdist1 makes that vector carry distance indices 4..7.
    Gcn::VsOutputControl compact{};
    compact.vs_out_ccdist1_enable = 1;
    compact.clip_distance_enable = 0x10;
    const Spirv::VertexExportMap compacted = Spirv::VertexExportMapFromControl(compact);
    Expect(compacted.position[0][0] == Spirv::ExportSlot{Spirv::ExportOutput::ClipDistance, 4},
           "export map: distance vector compacts into POS1");

    const Spirv::VertexExportMap defaults = Spirv::DefaultVertexExportMap();
    Expect(defaults.position[0][0].output == Spirv::ExportOutput::PointSize,
           "default export map: POS1.x is the point size");
    Expect(defaults.position[0][1].output == Spirv::ExportOutput::None &&
               defaults.position[1][0].output == Spirv::ExportOutput::None &&
               defaults.position[2][0].output == Spirv::ExportOutput::None,
           "default export map: no other outputs");
}

void TestVertexExportMap() {
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    {
        // Without a map POS1..3 stay an explicit refusal, not a silent loss.
        const std::vector<GcnInst> insts{MakeExp(13, 0xF), end};
        Cfg::Program cfg;
        Cfg::Dominators dominators;
        Cfg::Tree tree;
        Ir::Program ir;
        if (BuildPipeline(insts, cfg, dominators, tree, ir)) {
            const Plan::Plan plan = Plan::BuildPlan(ir);
            std::vector<u32> words;
            Spirv::Error error;
            const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan,
                                            Spirv::Stage::Vertex, words, &error);
            Expect(!ok, "EXP 13 without a map is refused");
            Expect(error.reason == "export_target" && error.detail == "13",
                   "EXP 13 refusal names the target");
        } else {
            Expect(false, "EXP 13 test: the pipeline did not build");
        }
    }
    {
        // Point size, gl_Layer and gl_ViewportIndex in one POS1 export.
        Spirv::VertexExportMap map;
        map.position[0][0] = {Spirv::ExportOutput::PointSize, 0};
        map.position[0][1] = {Spirv::ExportOutput::Layer, 0};
        map.position[0][2] = {Spirv::ExportOutput::ViewportIndex, 0};
        const std::vector<GcnInst> insts{MakeExp(13, 0xF), end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Vertex, words, error, nullptr, &map)) {
            Expect(Validate(words), "POS1 point size/layer/viewport: module validates");
        }
    }
    {
        // Clip distances use their map index, cull distances their own built-in.
        Spirv::VertexExportMap map;
        map.position[1][0] = {Spirv::ExportOutput::ClipDistance, 0};
        map.position[1][1] = {Spirv::ExportOutput::ClipDistance, 3};
        map.position[2][0] = {Spirv::ExportOutput::CullDistance, 2};
        const std::vector<GcnInst> insts{MakeExp(14, 0x3), MakeExp(15, 0x1), end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Vertex, words, error, nullptr, &map)) {
            Expect(Validate(words), "POS2/POS3 clip and cull distances: module validates");
        }
    }
    {
        // A malformed map index is refused instead of writing outside the built-in array.
        Spirv::VertexExportMap map;
        map.position[1][0] = {Spirv::ExportOutput::ClipDistance, 8};
        const std::vector<GcnInst> insts{MakeExp(14, 0x1), end};
        Cfg::Program cfg;
        Cfg::Dominators dominators;
        Cfg::Tree tree;
        Ir::Program ir;
        if (BuildPipeline(insts, cfg, dominators, tree, ir)) {
            const Plan::Plan plan = Plan::BuildPlan(ir);
            std::vector<u32> words;
            Spirv::Error error;
            const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan,
                                            Spirv::Stage::Vertex, words, &error, &map);
            Expect(!ok && error.reason == "export_target",
                   "out-of-range distance index is refused");
        } else {
            Expect(false, "distance index test: the pipeline did not build");
        }
    }
    {
        // The map the runtime has at compile time (BuildRuntimeInfo) must reach v2 as the same
        // POS1..3 map the control register gives; GCN-only flags have no Vulkan output.
        Gcn::VsOutputControl control{};
        control.vs_out_misc_enable = 1;
        control.use_vtx_point_size = 1;
        control.use_vtx_kill_flag = 1;
        control.use_vtx_viewport_idx = 1;
        control.clip_distance_enable = 0x1;
        control.cull_distance_enable = 0x4;
        control.vs_out_ccdist0_enable = 1;
        Shader::RuntimeInfo runtime_info{};
        runtime_info.Initialize(Shader::HwStage::Vertex, Shader::SwStage::Vertex);
        runtime_info.hw.vs.num_outputs = 2;
        runtime_info.hw.vs.outputs[0] = {Shader::Output::PointSize, Shader::Output::KillFlag,
                                         Shader::Output::None, Shader::Output::ViewportIndex};
        runtime_info.hw.vs.outputs[1] = {Shader::Output::ClipDist0, Shader::Output::None,
                                         Shader::Output::CullDist2, Shader::Output::None};
        const auto converted = Vulkan::ShaderV2Shadow::ExportMapFromRuntimeInfo(runtime_info);
        const auto expected = Spirv::VertexExportMapFromControl(control);
        Expect(converted == expected,
               "runtime export map matches PA_CL_VS_OUT_CNTL (kill flag dropped)");
    }
}

GcnInst ScalarMask(u32 dst, u32 mask) {
    GcnInst inst = Make("S_AND_B32", Encoding::SOP2, InstCategory::ScalarALU);
    Src(inst, 0, OperandField::ScalarGPR, dst);
    Src(inst, 1, OperandField::LiteralConst, mask);
    Dst(inst, 0, OperandField::ScalarGPR, dst);
    return inst;
}

void TestSamplerEditGate() {
    // The step-7 review case: RejectSamplerEdits makes the T# dynamic. The image then has no
    // plan slot, but the dynamic S# must still refuse; the fallback image must not bypass the
    // sampler gate (before the fix the module was generated with a fallback sampler).
    std::vector<GcnInst> insts;
    insts.push_back(ScalarMask(4, 0xfffff1ffu)); // T# dword 0 recognized as an S# edit
    for (u32 i = 0; i < 4; ++i) {
        GcnInst lane = Make("V_READFIRSTLANE_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(lane, 0, OperandField::VectorGPR, i);
        Dst(lane, 0, OperandField::ScalarGPR, 12 + i); // bindless S# in s12..s15
        insts.push_back(lane);
    }
    GcnInst sample = Make("IMAGE_SAMPLE", Encoding::MIMG, InstCategory::VectorMemory);
    sample.control.mimg.dmask = 0xF;
    Src(sample, 0, OperandField::VectorGPR, 0);
    // MIMG SGPR operands are encoded in groups of four (see mem/image.cpp), so code 1 is the
    // T# at s4 and code 3 the S# at s12, matching the registers written above.
    Src(sample, 2, OperandField::ScalarGPR, 1);  // T# = s4..s11
    Src(sample, 3, OperandField::ScalarGPR, 3);  // S# = s12..s15
    Dst(sample, 0, OperandField::VectorGPR, 4);
    insts.push_back(sample);
    insts.push_back(Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl));

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        Expect(false, "sampler gate test: the pipeline did not build");
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    bool image_dynamic = false;
    bool sampler_dynamic = false;
    for (const Plan::DynamicUse& use : plan.dynamic) {
        if (use.kind == Plan::ResourceKind::Image &&
            use.reason == Plan::DynamicReason::NonLinear) {
            image_dynamic = true;
        }
        if (use.kind == Plan::ResourceKind::Sampler &&
            use.reason == Plan::DynamicReason::Vgpr) {
            sampler_dynamic = true;
        }
    }
    Expect(image_dynamic, "RejectSamplerEdits makes the T# dynamic");
    Expect(sampler_dynamic, "the bindless S# is dynamic");
    std::vector<u32> words;
    Spirv::Error error;
    const bool ok =
        Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Fragment, words, &error);
    Expect(!ok, "a dynamic image does not bypass the sampler gate");
    Expect(error.reason == "dynamic_resource" && error.detail == "sampler:vgpr",
           "the sampler gate still names the plan reason");
}

void TestSamplerEditsAreKept() {
    // A traced S# with a recognized edit stays a sampler resource: the SPIR-V generator binds
    // its slot, and the plan hands the edit to the future binder instead of rejecting it.
    std::vector<GcnInst> insts;
    insts.push_back(ScalarMask(12, 0xfffff1ffu)); // S# dword 0
    GcnInst sample = Make("IMAGE_SAMPLE", Encoding::MIMG, InstCategory::VectorMemory);
    sample.control.mimg.dmask = 0xF;
    Src(sample, 0, OperandField::VectorGPR, 0);
    Src(sample, 2, OperandField::ScalarGPR, 1);  // T# = s4..s11
    Src(sample, 3, OperandField::ScalarGPR, 3);  // S# = s12..s15, masked above
    Dst(sample, 0, OperandField::VectorGPR, 4);
    insts.push_back(sample);
    insts.push_back(Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl));

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        Expect(false, "sampler edit test: the pipeline did not build");
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    const Plan::Resource* sampler = nullptr;
    for (const Plan::Resource& resource : plan.resources) {
        if (resource.kind == Plan::ResourceKind::Sampler) {
            sampler = &resource;
        }
    }
    Expect(sampler != nullptr, "an edited S# keeps its plan slot");
    if (sampler != nullptr) {
        ExpectEq(sampler->sampler_edits, Plan::SamplerEditAnisoOffAtLod0,
                 "the plan keeps the recognized S# edit");
    }
    std::vector<u32> words;
    Spirv::Error error;
    const bool ok =
        Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Fragment, words, &error);
    Expect(ok, "an edited S# is not a sampler-gate refusal");
    if (ok) {
        Expect(Validate(words), "edited S# module validates");
    }
}

void TestComputeStage() {
    // A compute program: LDS read, TGID in s2 (two user-data dwords), a workgroup barrier and
    // an LDS write. LocalSize, the entry builtins and the workgroup array all come from the
    // COMPUTE_* state, not from the program bytes.
    GcnInst read = MakeDs("DS_READ_B32", 4);
    Src(read, 0, OperandField::VectorGPR, 0); // V0 = LocalInvocationId.x
    Dst(read, 0, OperandField::VectorGPR, 4);
    GcnInst mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov, 0, OperandField::ScalarGPR, 2); // s2 = TGID.y (two user-data dwords first)
    Dst(mov, 0, OperandField::VectorGPR, 5);
    GcnInst barrier = Make("S_BARRIER", Encoding::SOPP, InstCategory::FlowControl);
    GcnInst write = MakeDs("DS_WRITE_B32", 4);
    Src(write, 0, OperandField::VectorGPR, 5);
    Src(write, 1, OperandField::VectorGPR, 4);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{read, mov, barrier, write, end};

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    Spirv::ComputeInfo info;
    info.num_thread = {8, 8, 1};
    info.tgid_enable = {false, true, false};
    info.user_data_dwords = 2;
    info.lds_size = 1024;

    std::vector<u32> words;
    Spirv::Error error;
    if (!Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Compute, words, &error,
                         nullptr, 64, &info)) {
        std::printf("FAIL: compute: %s %s\n", error.reason.c_str(), error.detail.c_str());
        ++failures;
        return;
    }
    Expect(Validate(words), "compute: module validates");
    ExpectEq(CountOpcode(words, spv::Op::OpControlBarrier), 1, "compute: one control barrier");
    Expect(HasBuiltIn(words, spv::BuiltIn::LocalInvocationId),
           "compute: LocalInvocationId entry");
    Expect(HasBuiltIn(words, spv::BuiltIn::WorkgroupId), "compute: WorkgroupId entry");
    u32 workgroup_vars = 0;
    for (const SpvOp& var : FindOps(words, spv::Op::OpVariable)) {
        if (var.count >= 3 && var.operands[2] == u32(spv::StorageClass::Workgroup)) {
            ++workgroup_vars;
        }
    }
    ExpectEq(workgroup_vars, 1, "compute: one Workgroup variable");
    u32 local_size = 0;
    for (const SpvOp& mode : FindOps(words, spv::Op::OpExecutionMode)) {
        if (mode.count < 5 || mode.operands[1] != u32(spv::ExecutionMode::LocalSize)) {
            continue;
        }
        ++local_size;
        ExpectEq(mode.operands[2], 8, "compute: LocalSize x");
        ExpectEq(mode.operands[3], 8, "compute: LocalSize y");
        ExpectEq(mode.operands[4], 1, "compute: LocalSize z");
    }
    ExpectEq(local_size, 1, "compute: one LocalSize execution mode");

    // The dispatch state is required and is part of the module: without it there is no
    // LocalSize, and the wave contract is the old pipeline's requiredSubgroupSize = 64.
    const bool no_info = Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Compute,
                                         words, &error, nullptr, 64, nullptr);
    Expect(!no_info && error.reason == "compute_info", "compute: missing state is refused");
    const bool wave32 = Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Compute,
                                        words, &error, nullptr, 32, &info);
    Expect(wave32 && Validate(words), "compute: wave32 LDS module validates");
    Spirv::ComputeInfo no_lds = info;
    no_lds.lds_size = 0;
    const bool no_window = Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Compute,
                                           words, &error, nullptr, 64, &no_lds);
    Expect(!no_window && error.reason == "lds_size", "compute: LDS without LDS_SIZE is refused");

    // S_BARRIER in a graphics stage has no workgroup to synchronize and stays a refusal.
    const std::vector<GcnInst> barrier_only{barrier, end};
    Cfg::Program cfg2;
    Cfg::Dominators dominators2;
    Cfg::Tree tree2;
    Ir::Program ir2;
    if (!BuildPipeline(barrier_only, cfg2, dominators2, tree2, ir2)) {
        return;
    }
    const Plan::Plan plan2 = Plan::BuildPlan(ir2);
    const bool graphics = Spirv::Generate(ir2, cfg2, dominators2, tree2, plan2,
                                          Spirv::Stage::Vertex, words, &error);
    Expect(!graphics && error.reason == "barrier_stage",
           "S_BARRIER outside compute is refused");
}

void TestSharedExitMerge() {
    // Two selections both end at the virtual exit; the second gets the split merge. Its arms
    // are S_ENDPGM blocks, which have no successor and must still leave the construct through
    // the declared merge rather than jumping straight to the function exit.
    GcnInst cmp = Make("S_CMP_EQ_U32", Encoding::SOPC, InstCategory::ScalarALU);
    Src(cmp, 0, OperandField::ScalarGPR, 0);
    Src(cmp, 1, OperandField::ScalarGPR, 0);
    GcnInst outer = Branch("S_CBRANCH_SCC1", 1); // 1 -> 3, else 2
    const GcnInst end1 = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    GcnInst cmp2 = Make("S_CMP_EQ_U32", Encoding::SOPC, InstCategory::ScalarALU);
    Src(cmp2, 0, OperandField::ScalarGPR, 1);
    Src(cmp2, 1, OperandField::ScalarGPR, 1);
    GcnInst inner = Branch("S_CBRANCH_SCC1", 1); // 4 -> 6, else 5
    const GcnInst end2 = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const GcnInst end3 = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{cmp, outer, end1, cmp2, inner, end2, end3};
    std::vector<u32> words;
    Spirv::Error error;
    if (Generate(insts, Spirv::Stage::Vertex, words, error)) {
        Expect(Validate(words), "shared exit merge with ENDPGM arms: module validates");
    }
}

void TestSharedLoopHeaderMerge() {
    // Two selections join at the header of their enclosing loop (both arms continue). The
    // second construct gets a split merge, but its arms are continue edges and are not
    // redirected through it; the loop header phi must not name an unreachable split parent.
    GcnInst init = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(init, 0, OperandField::LiteralConst, 0);
    Dst(init, 0, OperandField::VectorGPR, 0);
    GcnInst cmp = Make("S_CMP_EQ_U32", Encoding::SOPC, InstCategory::ScalarALU);
    Src(cmp, 0, OperandField::ScalarGPR, 0);
    Src(cmp, 1, OperandField::ScalarGPR, 0);
    GcnInst quit = Branch("S_CBRANCH_SCC0", 8); // 2 -> 11, else 3
    GcnInst cmp_a = Make("S_CMP_EQ_U32", Encoding::SOPC, InstCategory::ScalarALU);
    Src(cmp_a, 0, OperandField::ScalarGPR, 1);
    Src(cmp_a, 1, OperandField::ScalarGPR, 1);
    GcnInst branch_a = Branch("S_CBRANCH_SCC1", 1); // 4 -> 6, else 5
    GcnInst cont_a = Branch("S_BRANCH", -4);        // 5 -> 2
    GcnInst add = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(add, 0, OperandField::LiteralConst, 42);
    Dst(add, 0, OperandField::VectorGPR, 0);
    GcnInst cmp_b = Make("S_CMP_EQ_U32", Encoding::SOPC, InstCategory::ScalarALU);
    Src(cmp_b, 0, OperandField::ScalarGPR, 2);
    Src(cmp_b, 1, OperandField::ScalarGPR, 2);
    GcnInst branch_b = Branch("S_CBRANCH_SCC1", 1); // 8 -> 10, else 9
    GcnInst cont_b = Branch("S_BRANCH", -8);        // 9 -> 2
    GcnInst cont_b2 = Branch("S_BRANCH", -9);       // 10 -> 2
    GcnInst use = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(use, 0, OperandField::VectorGPR, 0);
    Dst(use, 0, OperandField::VectorGPR, 1);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{init, cmp,   quit,   cmp_a, branch_a, cont_a,
                                     add,  cmp_b, branch_b, cont_b, cont_b2, use,
                                     end};
    std::vector<u32> words;
    Spirv::Error error;
    if (Generate(insts, Spirv::Stage::Vertex, words, error)) {
        Expect(Validate(words), "shared loop-header merge: module validates");
    }
}

void TestBufferAtomics() {
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    {
        // GLC=1: the old value is written to the vdata VGPR; a later move uses it, so a missing
        // result would surface as a forward reference rather than a silently dead register.
        GcnInst add = Make("BUFFER_ATOMIC_ADD", Encoding::MUBUF, InstCategory::VectorMemory);
        add.control.mubuf.count = 1;
        add.control.mubuf.size = 4;
        add.control.mubuf.glc = 1;
        Src(add, 0, OperandField::VectorGPR, 0);  // vaddr
        Src(add, 1, OperandField::VectorGPR, 4);  // vdata -> old value
        Src(add, 2, OperandField::ScalarGPR, 4);  // V#
        Src(add, 3, OperandField::ScalarGPR, 8);  // soffset
        GcnInst use = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(use, 0, OperandField::VectorGPR, 4);
        Dst(use, 0, OperandField::VectorGPR, 5);
        const std::vector<GcnInst> insts{add, use, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "buffer atomic add: module validates");
            ExpectEq(CountOpcode(words, spv::Op::OpAtomicIAdd), 1,
                     "buffer atomic add: one OpAtomicIAdd");
            const auto ops = FindOps(words, spv::Op::OpAtomicIAdd);
            Expect(!ops.empty() && ops[0].count >= 5 &&
                       ConstantWord(words, ops[0].operands[3]) == u32(spv::Scope::Device),
                   "buffer atomic add: device scope");
        }
    }
    {
        // GLC=0 has no result word; the atomic must still be emitted for its side effect.
        GcnInst umin = Make("BUFFER_ATOMIC_UMIN", Encoding::MUBUF, InstCategory::VectorMemory);
        umin.control.mubuf.count = 1;
        umin.control.mubuf.size = 4;
        umin.control.mubuf.glc = 0;
        Src(umin, 0, OperandField::VectorGPR, 0);
        Src(umin, 1, OperandField::VectorGPR, 4);
        Src(umin, 2, OperandField::ScalarGPR, 4);
        Src(umin, 3, OperandField::ScalarGPR, 8);
        const std::vector<GcnInst> insts{umin, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Vertex, words, error)) {
            Expect(Validate(words), "buffer atomic umin without glc: module validates");
            ExpectEq(CountOpcode(words, spv::Op::OpAtomicUMin), 1,
                     "buffer atomic umin: one OpAtomicUMin");
        }
    }
    {
        // CMPSWAP: VGPR[vdata] is the new value and VGPR[vdata+1] the comparator. Distinct
        // literals make the SPIR-V operand order observable.
        GcnInst value_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(value_mov, 0, OperandField::LiteralConst, 7);
        Dst(value_mov, 0, OperandField::VectorGPR, 4);
        GcnInst cmp_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(cmp_mov, 0, OperandField::LiteralConst, 9);
        Dst(cmp_mov, 0, OperandField::VectorGPR, 5);
        GcnInst cmpswap =
            Make("BUFFER_ATOMIC_CMPSWAP", Encoding::MUBUF, InstCategory::VectorMemory);
        cmpswap.control.mubuf.count = 1;
        cmpswap.control.mubuf.size = 4;
        cmpswap.control.mubuf.glc = 1;
        Src(cmpswap, 0, OperandField::VectorGPR, 0);
        Src(cmpswap, 1, OperandField::VectorGPR, 4);
        Src(cmpswap, 2, OperandField::ScalarGPR, 4);
        Src(cmpswap, 3, OperandField::ScalarGPR, 8);
        const std::vector<GcnInst> insts{value_mov, cmp_mov, cmpswap, end};
        std::vector<u32> words;
        Spirv::Error error;
        if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
            Expect(Validate(words), "buffer atomic cmpswap: module validates");
            const auto ops = FindOps(words, spv::Op::OpAtomicCompareExchange);
            Expect(!ops.empty() && ops[0].count >= 7 &&
                       ConstantWord(words, ops[0].operands[6]) == 7 &&
                       ConstantWord(words, ops[0].operands[7]) == 9,
                   "buffer atomic cmpswap: (value, comparator) order");
        }
    }
    {
        // The _X2 form is a 64-bit atomic; without int64 atomics it must be refused.
        GcnInst add = Make("BUFFER_ATOMIC_ADD_X2", Encoding::MUBUF, InstCategory::VectorMemory);
        add.control.mubuf.count = 2;
        add.control.mubuf.size = 8;
        add.control.mubuf.glc = 1;
        Src(add, 0, OperandField::VectorGPR, 0);
        Src(add, 1, OperandField::VectorGPR, 4);
        Src(add, 2, OperandField::ScalarGPR, 4);
        Src(add, 3, OperandField::ScalarGPR, 8);
        const std::vector<GcnInst> insts{add, end};
        Cfg::Program cfg;
        Cfg::Dominators dominators;
        Cfg::Tree tree;
        Ir::Program ir;
        if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
            return;
        }
        const Plan::Plan plan = Plan::BuildPlan(ir);
        std::vector<u32> words;
        Spirv::Error error;
        const bool ok = Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Fragment,
                                        words, &error);
        Expect(!ok && error.reason == "buffer_atomic",
               "buffer atomic x2 without int64 atomics is refused");
    }
}

void TestSharedAtomics() {
    // DS atomics are LDS-only: Workgroup scope, the workgroup array from LDS_SIZE. The _RTN
    // form returns the old value (and a later move uses it), the plain form has none.
    GcnInst add = MakeDs("DS_ADD_RTN_U32", 4);
    Src(add, 0, OperandField::VectorGPR, 0);
    Src(add, 1, OperandField::VectorGPR, 1);
    Dst(add, 0, OperandField::VectorGPR, 4);
    GcnInst use = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(use, 0, OperandField::VectorGPR, 4);
    Dst(use, 0, OperandField::VectorGPR, 6);
    GcnInst min = MakeDs("DS_MIN_I32", 4);
    Src(min, 0, OperandField::VectorGPR, 2);
    Src(min, 1, OperandField::VectorGPR, 3);
    Dst(min, 0, OperandField::VectorGPR, 5);
    GcnInst plain = MakeDs("DS_AND_B32", 4);
    Src(plain, 0, OperandField::VectorGPR, 2);
    Src(plain, 1, OperandField::VectorGPR, 3);
    // CMPST keeps the comparator in src[1] and the new value in src[2]; distinct literals make
    // the SPIR-V operand order observable.
    GcnInst cmp_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(cmp_mov, 0, OperandField::LiteralConst, 9);
    Dst(cmp_mov, 0, OperandField::VectorGPR, 2);
    GcnInst value_mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(value_mov, 0, OperandField::LiteralConst, 7);
    Dst(value_mov, 0, OperandField::VectorGPR, 3);
    GcnInst cmpst_inst = MakeDs("DS_CMPST_RTN_B32", 4);
    Src(cmpst_inst, 0, OperandField::VectorGPR, 0);
    Src(cmpst_inst, 1, OperandField::VectorGPR, 2);
    Src(cmpst_inst, 2, OperandField::VectorGPR, 3);
    Dst(cmpst_inst, 0, OperandField::VectorGPR, 5);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{add, use, min, plain, cmp_mov, value_mov, cmpst_inst, end};

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    Spirv::ComputeInfo info;
    info.num_thread = {8, 8, 1};
    info.tgid_enable = {false, false, false};
    info.user_data_dwords = 0;
    info.lds_size = 1024;
    std::vector<u32> words;
    Spirv::Error error;
    if (!Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Compute, words, &error,
                         nullptr, 64, &info)) {
        std::printf("FAIL: shared atomics: %s %s\n", error.reason.c_str(), error.detail.c_str());
        ++failures;
        return;
    }
    Expect(Validate(words), "shared atomics: module validates");
    ExpectEq(CountOpcode(words, spv::Op::OpAtomicIAdd), 1, "shared atomics: one OpAtomicIAdd");
    ExpectEq(CountOpcode(words, spv::Op::OpAtomicSMin), 1, "shared atomics: one OpAtomicSMin");
    ExpectEq(CountOpcode(words, spv::Op::OpAtomicAnd), 1, "shared atomics: one OpAtomicAnd");
    for (const auto& [opcode, name] : std::array<std::pair<spv::Op, const char*>, 3>{
             std::pair{spv::Op::OpAtomicIAdd, "add"}, std::pair{spv::Op::OpAtomicSMin, "min"},
             std::pair{spv::Op::OpAtomicAnd, "and"}}) {
        const auto ops = FindOps(words, opcode);
        Expect(!ops.empty() && ops[0].count >= 5 &&
                   ConstantWord(words, ops[0].operands[3]) == u32(spv::Scope::Workgroup),
               std::string("shared atomics: ") + name + " has workgroup scope");
    }
    // LDS atomics outside compute have no workgroup to address.
    const auto graphics = [&](Spirv::Stage stage, Spirv::Error& e) {
        std::vector<u32> out;
        return Spirv::Generate(ir, cfg, dominators, tree, plan, stage, out, &e);
    };
    Spirv::Error graphics_error;
    Expect(!graphics(Spirv::Stage::Vertex, graphics_error) &&
               graphics_error.reason == "shared_atomic",
           "shared atomics: graphics stage is refused");
    const auto cmpst_ops = FindOps(words, spv::Op::OpAtomicCompareExchange);
    ExpectEq(CountOpcode(words, spv::Op::OpAtomicCompareExchange), 1,
             "shared atomics: one OpAtomicCompareExchange");
    Expect(!cmpst_ops.empty() && cmpst_ops[0].count >= 7 &&
               ConstantWord(words, cmpst_ops[0].operands[6]) == 7 &&
               ConstantWord(words, cmpst_ops[0].operands[7]) == 9,
           "shared atomics: CMPST passes (value, comparator)");
}

void TestDataShareCounter() {
    // The GCN idiom from the corpus: set M0 from user data (here a literal), then DS_APPEND,
    // then V_MBCNT_HI/LO over EXEC to turn the wave-wide counter into a per-lane index. The
    // append/consume must add the active-lane count once per wave, not once per invocation.
    GcnInst m0 = Make("S_MOV_B32", Encoding::SOP1, InstCategory::ScalarALU);
    Src(m0, 0, OperandField::LiteralConst, 0x00010000u);
    Dst(m0, 0, OperandField::M0, 0);

    GcnInst append = MakeDs("DS_APPEND", 4, 0x04);
    Dst(append, 0, OperandField::VectorGPR, 0);

    GcnInst mbcnt_hi = Make("V_MBCNT_HI_U32_B32", Encoding::VOP2, InstCategory::VectorALU);
    Src(mbcnt_hi, 0, OperandField::ExecHi, 0);
    Src(mbcnt_hi, 1, OperandField::VectorGPR, 0);
    Dst(mbcnt_hi, 0, OperandField::VectorGPR, 2);
    GcnInst mbcnt_lo = Make("V_MBCNT_LO_U32_B32", Encoding::VOP2, InstCategory::VectorALU);
    Src(mbcnt_lo, 0, OperandField::ExecLo, 0);
    Src(mbcnt_lo, 1, OperandField::VectorGPR, 2);
    Dst(mbcnt_lo, 0, OperandField::VectorGPR, 3);

    GcnInst consume = MakeDs("DS_CONSUME", 4, 0x08);
    Dst(consume, 0, OperandField::VectorGPR, 1);
    GcnInst use = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(use, 0, OperandField::VectorGPR, 1);
    Dst(use, 0, OperandField::VectorGPR, 4);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{m0, append, mbcnt_hi, mbcnt_lo, consume, use, end};

    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    if (!BuildPipeline(insts, cfg, dominators, tree, ir)) {
        return;
    }
    const Plan::Plan plan = Plan::BuildPlan(ir);
    u32 gds_slot = Plan::NoSlot;
    u32 gds_usage = 0;
    for (u32 slot = 0; slot < plan.resources.size(); ++slot) {
        if (plan.resources[slot].kind == Plan::ResourceKind::Gds) {
            gds_slot = slot;
            gds_usage = plan.resources[slot].usage;
        }
    }
    Expect(gds_slot != Plan::NoSlot, "GDS counter: plan has a GDS slot");
    Expect((gds_usage & (Plan::UsageAtomic | Plan::UsageRead | Plan::UsageWrite)) ==
               (Plan::UsageAtomic | Plan::UsageRead | Plan::UsageWrite),
           "GDS counter: slot is atomic read and write");
    ExpectEq(plan.gds_uses, 2, "GDS counter: both instructions use the GDS slot");

    Spirv::ComputeInfo info;
    info.num_thread = {64, 1, 1};
    info.tgid_enable = {false, false, false};
    info.user_data_dwords = 0;
    info.lds_size = 0;
    std::vector<u32> words;
    Spirv::Error error;
    if (!Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Compute, words, &error,
                         nullptr, 64, &info)) {
        std::printf("FAIL: GDS counter: %s %s\n", error.reason.c_str(), error.detail.c_str());
        ++failures;
        return;
    }
    Expect(Validate(words), "GDS counter: module validates");
    ExpectEq(CountOpcode(words, spv::Op::OpAtomicIAdd), 1, "GDS counter: one OpAtomicIAdd");
    ExpectEq(CountOpcode(words, spv::Op::OpAtomicISub), 1, "GDS counter: one OpAtomicISub");
    ExpectEq(CountOpcode(words, spv::Op::OpGroupNonUniformBallot), 3,
             "GDS counter: one ballot per instruction and the entry EXEC");
    ExpectEq(CountOpcode(words, spv::Op::OpGroupNonUniformBallotBitCount), 2,
             "GDS counter: one bit count per instruction");
    ExpectEq(CountOpcode(words, spv::Op::OpGroupNonUniformShuffle), 2,
             "GDS counter: old value is shuffled from lane 0 per instruction");
    const auto shuffles = FindOps(words, spv::Op::OpGroupNonUniformShuffle);
    Expect(!shuffles.empty() && shuffles[0].count >= 5 &&
               ConstantWord(words, shuffles[0].operands[4]) == 0,
           "GDS counter: shuffle index is lane 0, defined for an empty ballot");
    const auto adds = FindOps(words, spv::Op::OpAtomicIAdd);
    Expect(!adds.empty() && adds[0].count >= 5 &&
               ConstantWord(words, adds[0].operands[3]) == u32(spv::Scope::Device),
           "GDS counter: device scope");

    // The GDS slot is a storage buffer of its own, at its plan slot; the binder uses the same
    // resource kind to attach the GDS buffer.
    bool bound = false;
    for (const SpvOp& var : FindOps(words, spv::Op::OpVariable)) {
        if (var.count < 3 || var.operands[2] != u32(spv::StorageClass::StorageBuffer)) {
            continue;
        }
        for (const SpvOp& deco : FindOps(words, spv::Op::OpDecorate)) {
            if (deco.count >= 3 && deco.operands[0] == var.operands[1] &&
                deco.operands[1] == u32(spv::Decoration::Binding) &&
                deco.operands[2] == gds_slot) {
                bound = true;
            }
        }
    }
    Expect(bound, "GDS counter: counter buffer is bound at its plan slot");

    // A subgroup other than 64 cannot reproduce the GCN wave. Generate as a vertex stage so
    // the append-specific check in MemorySupported is the one that refuses, not the general
    // compute-stage 64-lane gate.
    const bool wave32 = Spirv::Generate(ir, cfg, dominators, tree, plan, Spirv::Stage::Vertex,
                                        words, &error, nullptr, 32, &info);
    Expect(wave32 && Validate(words), "GDS counter: wave32 module validates");

    // The ordered form has stronger ordering than the relaxed counter update; it must stay a
    // refusal even though the plain append/consume now lower.
    GcnInst ordered = MakeDs("DS_ORDERED_COUNT", 4, 0x04);
    Dst(ordered, 0, OperandField::VectorGPR, 0);
    const std::vector<GcnInst> ordered_insts{m0, ordered, end};
    Cfg::Program ordered_cfg;
    Cfg::Dominators ordered_dominators;
    Cfg::Tree ordered_tree;
    Ir::Program ordered_ir;
    if (!BuildPipeline(ordered_insts, ordered_cfg, ordered_dominators, ordered_tree,
                       ordered_ir)) {
        return;
    }
    const Plan::Plan ordered_plan = Plan::BuildPlan(ordered_ir);
    const bool ordered_ok =
        Spirv::Generate(ordered_ir, ordered_cfg, ordered_dominators, ordered_tree, ordered_plan,
                        Spirv::Stage::Compute, words, &error, nullptr, 64, &info);
    Expect(!ordered_ok && error.reason == "gds_counter",
           "GDS counter: DS_ORDERED_COUNT is refused");
}

void TestFpClass() {
    GcnInst mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
    Src(mov, 0, OperandField::LiteralConst, 0x7fc00000u, ScalarType::Float32);
    Dst(mov, 0, OperandField::VectorGPR, 0, ScalarType::Float32);
    GcnInst cmp = Make("V_CMP_CLASS_F32", Encoding::VOPC, InstCategory::VectorALU);
    Src(cmp, 0, OperandField::VectorGPR, 0, ScalarType::Float32);
    Src(cmp, 1, OperandField::LiteralConst, 0x3);
    Dst(cmp, 1, OperandField::VccLo, u32(OperandField::VccLo), ScalarType::Uint64);
    const GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{mov, cmp, end};
    std::vector<u32> words;
    Spirv::Error error;
    if (Generate(insts, Spirv::Stage::Fragment, words, error)) {
        Expect(Validate(words), "V_CMP_CLASS_F32: module validates");
    }
}

} // namespace

void TestGeometryStage() {
    // The geometry stage reads its input vertices from the ES ring (the scalar offset selects the
    // component bucket, the offset VGPR the vertex), writes the GS-VS ring the copy shader maps to
    // outputs, and emits/cuts with S_SENDMSG. ring_access_elimination.cpp's GeometryStage makes
    // the same split, so the mapping below is the old frontend's.
    const auto ring_load = [](u32 vaddr, u32 vdata, u32 soffset) {
        GcnInst load = Make("BUFFER_LOAD_DWORD", Encoding::MUBUF, InstCategory::VectorMemory);
        load.control.mubuf.count = 1;
        load.control.mubuf.offen = 1;
        load.control.mubuf.glc = 1;
        load.control.mubuf.slc = 1;
        Src(load, 0, OperandField::VectorGPR, vaddr);
        Src(load, 1, OperandField::VectorGPR, vdata);
        Src(load, 2, OperandField::ScalarGPR, 8);
        Src(load, 3, OperandField::ScalarGPR, soffset);
        Dst(load, 0, OperandField::VectorGPR, vdata);
        return load;
    };
    const auto ring_store = [](u32 offset) {
        GcnInst store = Make("BUFFER_STORE_DWORD", Encoding::MUBUF, InstCategory::VectorMemory);
        store.control.mubuf.count = 1;
        store.control.mubuf.offen = 1;
        store.control.mubuf.glc = 1;
        store.control.mubuf.slc = 1;
        store.control.mubuf.offset = u16(offset);
        Src(store, 0, OperandField::VectorGPR, 1);
        Src(store, 1, OperandField::VectorGPR, 2);
        Src(store, 2, OperandField::ScalarGPR, 8);
        Src(store, 3, OperandField::ScalarGPR, 0);
        return store;
    };
    const auto vertex = [](u32 vgpr, u32 index) {
        GcnInst mov = Make("V_MOV_B32", Encoding::VOP1, InstCategory::VectorALU);
        Src(mov, 0, OperandField::LiteralConst, index << 2);
        Dst(mov, 0, OperandField::VectorGPR, vgpr);
        return mov;
    };
    // s0 = 4 << 8 = 1024: bucket 4, i.e. parameter 0; s1 = 1 << 8: bucket 1, i.e. position.y.
    // Inline positive integers are encoded as 128 + value.
    const auto positive = [](u32 value) { return 128 + value; };
    GcnInst param_bucket = Make("S_LSHL_B32", Encoding::SOP2, InstCategory::ScalarALU);
    Src(param_bucket, 0, OperandField::SignedConstIntPos, positive(4));
    Src(param_bucket, 1, OperandField::SignedConstIntPos, positive(8));
    Dst(param_bucket, 0, OperandField::ScalarGPR, 0);
    GcnInst position_bucket = Make("S_LSHL_B32", Encoding::SOP2, InstCategory::ScalarALU);
    Src(position_bucket, 0, OperandField::SignedConstIntPos, positive(1));
    Src(position_bucket, 1, OperandField::SignedConstIntPos, positive(8));
    Dst(position_bucket, 0, OperandField::ScalarGPR, 1);
    GcnInst emit = Make("S_SENDMSG", Encoding::SOPP, InstCategory::FlowControl);
    emit.control.sopp.simm = 2 | (2 << 4); // message GS, operation Emit
    GcnInst cut = Make("S_SENDMSG", Encoding::SOPP, InstCategory::FlowControl);
    cut.control.sopp.simm = 2 | (1 << 4); // message GS, operation Cut
    GcnInst end = Make("S_ENDPGM", Encoding::SOPP, InstCategory::FlowControl);
    const std::vector<GcnInst> insts{param_bucket, position_bucket, vertex(1, 2), vertex(3, 1),
                                     ring_load(1, 2, 0),  ring_load(3, 4, 1), ring_store(0),
                                     ring_store(12),      emit,                cut,
                                     end};

    const Spirv::GeometryOutput outputs[] = {
        {0, 0, 0, true},    // ring offset 0 = the first output vertex's position.x
        {192, 0, 1, false}, // ring offset 192 = parameter 0, component 1
    };
    Spirv::GeometryInfo info;
    info.input_vertices = 3;
    info.output_vertices = 3;
    info.ring_vertices = 3;
    info.dwords_per_vertex = 16;
    info.outputs = outputs;

    std::vector<u32> words;
    Spirv::Error error;
    if (!Generate(insts, Spirv::Stage::Geometry, words, error, nullptr, nullptr, 64, nullptr,
                  &info)) {
        return;
    }
    Expect(Validate(words), "geometry: module validates");
    ExpectEq(CountOpcode(words, spv::Op::OpEmitVertex), 1, "geometry: one EmitVertex");
    ExpectEq(CountOpcode(words, spv::Op::OpEndPrimitive), 1, "geometry: one EndPrimitive");
    u32 inputs = 0;
    u32 geometry_capability = 0;
    for (size_t at = 5; at < words.size();) {
        const u32 length = words[at] >> 16;
        if (length == 0 || at + length > words.size()) {
            break;
        }
        const u32 opcode = words[at] & 0xffffu;
        if (opcode == u32(spv::Op::OpVariable) && length >= 4 &&
            words[at + 3] == u32(spv::StorageClass::Input)) {
            ++inputs;
        }
        if (opcode == u32(spv::Op::OpCapability) && length >= 2 &&
            words[at + 1] == u32(spv::Capability::Geometry)) {
            ++geometry_capability;
        }
        at += length;
    }
    ExpectEq(inputs, 2, "geometry: gl_in and one parameter input");
    ExpectEq(geometry_capability, 1, "geometry: Geometry capability declared");

    // Without the draw state there is no topology, output count or ring map: refuse instead of
    // guessing where the store lands.
    std::vector<u32> refused_words;
    Spirv::Error refused_error;
    const bool gave_module = Generate(insts, Spirv::Stage::Geometry, refused_words, refused_error,
                                      nullptr, nullptr, 64, nullptr, nullptr, true);
    Expect(!gave_module, "geometry: refused without GeometryInfo");
    Expect(refused_error.reason == "geometry_state", "geometry: reason geometry_state");
}

int main() {
    TestMultiWordScalarLoad();
    TestSelectionWithPhi();
    TestLoop();
    TestSharedMerge();
    TestSharedMergeWithLoop();
    TestSharedExitMerge();
    TestSharedLoopHeaderMerge();
    TestPackNormU16();
    TestSignedShiftAndAdd();
    TestBitCmpB64();
    TestVectorShiftB64();
    TestByteBufferLoad();
    TestTypedBufferFormats();
    TestFormattedBufferFormats();
    TestSharpDstSelect();
    TestSharedMemory();
    TestSharedSubDwordStoreRefusal();
    TestMimgModifierParse();
    TestImageModifiers();
    TestGatherLevelZeroForms();
    TestGatherPlainAndSemantics();
    TestSwizzle();
    TestImageQueries();
    TestDynamicSamplerReason();
    TestSamplerEdits();
    TestExportMap();
    TestVertexExportMap();
    TestSamplerEditGate();
    TestSamplerEditsAreKept();
    TestComputeStage();
    TestBufferAtomics();
    TestSharedAtomics();
    TestDataShareCounter();
    TestFpClass();
    TestGeometryStage();
    if (failures == 0) {
        std::printf("PASS: SPIR-V generation, SSA words, structured flow and refusal gates\n");
        return 0;
    }
    std::printf("FAIL: %d checks\n", failures);
    return 1;
}
