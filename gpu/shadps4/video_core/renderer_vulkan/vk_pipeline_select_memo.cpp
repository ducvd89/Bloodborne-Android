// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the remembered pipeline selection (vk_pipeline_select_memo.h). Ported by hand from
// upstream bloodborne_pc 0.8 (render/pipeline_select_memo.cpp and pipeline_select_fast.cpp, from
// bine, 2026-10-30) onto this tree's PipelineCache. A direct draw whose registers still select
// what the previous one did gets its pipeline without rebuilding the key: each stage's program is
// checked by its hash, its info takes the draw's user data, and its permutation's specialization
// is built and compared with the remembered one, as GetProgram's found path does.

#include "video_core/renderer_vulkan/vk_pipeline_select_memo.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <xxhash.h>

#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/motion_history.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"

namespace Vulkan {

using Shader::HwStage;
using Shader::SwStage;
using AmdGpu::RegDirty;
using AmdGpu::Regs;

// ---- The registers' key ------------------------------------------------------------------------

int RegsState::Mode() {
    static const int mode = [] {
        const char* env = std::getenv("BB_PIPELINE_MEMO");
        const int value = env && *env ? std::atoi(env) : 1;
        if (value == 0) {
            std::printf("GPU: remembered pipeline selection off (BB_PIPELINE_MEMO=0)\n");
        } else if (value == 2) {
            std::printf("GPU: remembered pipeline selection in checking mode (BB_PIPELINE_MEMO=2)\n");
        }
        return value;
    }();
    return mode;
}

namespace {
size_t WordOf(const Regs& regs, const void* field) {
    return size_t(reinterpret_cast<const u8*>(field) -
                  reinterpret_cast<const u8*>(regs.reg_array.data())) /
           sizeof(u32);
}
bool WhyOn() {
    static const bool on = [] {
        const char* env = std::getenv("BB_PIPELINE_MEMO_WHY");
        return env && env[0] == '1';
    }();
    return on;
}
} // namespace

RegsState::RegsState(const Regs& regs) : blocks{std::make_unique<Key[]>(RegDirty::NumBlocks)} {
    const auto ignore = [&](const auto& field) {
        const size_t first = WordOf(regs, &field);
        const size_t words = (sizeof(field) + sizeof(u32) - 1) / sizeof(u32);
        for (size_t w = first; w < first + words && w < ignored.size(); ++w) {
            ignored.set(w);
        }
    };
    // User data: the specialization check reads the resources it points to, and every stage's
    // info takes it anew (PipelineCache::TryRememberedSelection).
    for (const auto* program : {&regs.ps_program, &regs.vs_program, &regs.gs_program,
                                &regs.es_program, &regs.hs_program, &regs.ls_program}) {
        ignore(program->user_data);
    }
    // Compute: a graphics selection does not read it.
    ignore(regs.cs_program);
    // Dynamic state and draw parameters.
    ignore(regs.viewports);
    ignore(regs.viewport_scissors);
    ignore(regs.viewport_depths);
    ignore(regs.screen_scissor);
    ignore(regs.window_scissor);
    ignore(regs.generic_scissor);
    ignore(regs.blend_constants);
    ignore(regs.stencil_ref_front);
    ignore(regs.stencil_ref_back);
    ignore(regs.stencil_clear);
    ignore(regs.index_offset);
    ignore(regs.index_base_address);
    ignore(regs.index_size);
    ignore(regs.max_index_size);
    ignore(regs.num_indices);
    ignore(regs.num_instances);
    ignore(regs.draw_initiator);
    // Target addresses: selection only asks whether a target is bound (the formats decide the
    // rest). Render targets move every frame (a ring, double buffers): with their addresses in the
    // key a frame found few of its states again.
    const auto flag = [&](const auto& field) { as_flag.set(WordOf(regs, &field)); };
    for (const auto& cb : regs.color_buffers) {
        flag(cb.base_address);
        flag(cb.cmask_base_address);
        flag(cb.fmask_base_address);
        ignore(cb.clear_word0);
        ignore(cb.clear_word1);
    }
    flag(regs.depth_buffer.z_read_base);
    flag(regs.depth_buffer.stencil_read_base);
    flag(regs.depth_buffer.z_write_base);
    flag(regs.depth_buffer.stencil_write_base);
    flag(regs.depth_htile_data_base);
    // The hull stage's configuration counts only with that stage enabled (games leave another
    // draw's patch counts there).
    stage_enable_word = WordOf(regs, &regs.stage_enable);
    ls_hs_config_word = WordOf(regs, &regs.ls_hs_config);
    hashed = std::make_unique<u32[]>(Regs::NumRegs);
    ignore_masks = std::make_unique<u32[]>(RegDirty::NumBlocks);
    flag_masks = std::make_unique<u32[]>(RegDirty::NumBlocks);
    for (size_t w = 0; w < Regs::NumRegs; ++w) {
        const u32 bit = 1u << (w % RegDirty::BlockWords);
        ignore_masks[w / RegDirty::BlockWords] |= ignored.test(w) ? bit : 0;
        flag_masks[w / RegDirty::BlockWords] |= as_flag.test(w) ? bit : 0;
    }
}

void RegsState::Accumulate(const RegDirty& dirty) {
    changed |= dirty.blocks;
    reset_seen |= dirty.reset;
}

RegsState::Key RegsState::BlockKey(const Regs& regs, size_t block) const {
    static_assert(RegDirty::BlockWords == 32);
    const size_t first = block * RegDirty::BlockWords;
    std::array<u32, RegDirty::BlockWords> words;
    std::memcpy(words.data(), regs.reg_array.data() + first, sizeof(words));
    if (const u32 ignore = ignore_masks[block], flag = flag_masks[block]; ignore | flag) {
        for (u32 w = 0; w < 32; ++w) {
            const u32 bit = 1u << w;
            words[w] = (ignore & bit) ? 0u : (flag & bit) ? u32(words[w] != 0) : words[w];
        }
    }
    if (ls_hs_config_word / RegDirty::BlockWords == block &&
        !std::bit_cast<AmdGpu::ShaderStageEnable>(regs.reg_array[stage_enable_word]).hs_en) {
        words[ls_hs_config_word - first] = 0;
    }
    const XXH128_hash_t hash = XXH3_128bits_withSeed(words.data(), sizeof(words), block + 1);
    return {hash.low64, hash.high64};
}

namespace {
/// Bit w set: word w of the two 32-word blocks differs.
u32 DifferingWords(const u32* a, const u32* b) {
    u32 differ = 0;
    for (u32 w = 0; w < 32; ++w) {
        differ |= u32(a[w] != b[w]) << w;
    }
    return differ;
}

/// BB_PIPELINE_MEMO_WHY=1: the register words selection reads that change most often between
/// draws, every 2^16 updates.
struct WhyStats {
    std::unique_ptr<u32[]> last = std::make_unique<u32[]>(Regs::NumRegs);
    std::unique_ptr<u32[]> counts = std::make_unique<u32[]>(Regs::NumRegs);
    u64 updates = 0;
};
} // namespace

RegsState::Key RegsState::Update(const Regs& regs, const RegDirty& pending) {
    const bool why = WhyOn();
    static WhyStats stats;
    if (why) {
        for (size_t w = 0; w < Regs::NumRegs; ++w) {
            if (!ignored.test(w) && !as_flag.test(w) && regs.reg_array[w] != stats.last[w]) {
                ++stats.counts[w];
                stats.last[w] = regs.reg_array[w];
            }
        }
        if ((++stats.updates & 0xFFFF) == 0) {
            std::vector<std::pair<u32, u32>> top;
            for (u32 w = 0; w < Regs::NumRegs; ++w) {
                if (stats.counts[w]) {
                    top.emplace_back(stats.counts[w], w);
                }
            }
            std::sort(top.rbegin(), top.rend());
            std::printf("Pipeline memo why (%llu updates):", (unsigned long long)stats.updates);
            for (size_t i = 0; i < std::min<size_t>(24, top.size()); ++i) {
                std::printf(" %#x:%u", top[i].second, top[i].first);
            }
            std::printf("\n");
            std::fflush(stdout);
            std::fill_n(stats.counts.get(), Regs::NumRegs, 0u);
        }
    }
    const auto apply = [&](size_t block) {
        ++blocks_seen;
        u32* last = hashed.get() + block * RegDirty::BlockWords;
        const u32* now_words = regs.reg_array.data() + block * RegDirty::BlockWords;
        // Rewritten with the same words where selection looks (user data changes every draw).
        if (valid && (DifferingWords(now_words, last) & ~ignore_masks[block]) == 0) {
            return;
        }
        std::memcpy(last, now_words, RegDirty::BlockWords * sizeof(u32));
        ++blocks_hashed;
        const Key now = BlockKey(regs, block);
        sum.low += now.low - blocks[block].low;
        sum.high += now.high - blocks[block].high;
        blocks[block] = now;
    };
    if (!valid) {
        sum = {};
        for (size_t block = 0; block < RegDirty::NumBlocks; ++block) {
            blocks[block] = {};
            apply(block);
        }
        valid = true;
    } else if (pending.reset || reset_seen) {
        // CLEAR_STATE: any block may have changed; the unchanged ones are skipped by their words.
        ++resets;
        for (size_t block = 0; block < RegDirty::NumBlocks; ++block) {
            apply(block);
        }
    } else {
        const auto all = changed | pending.blocks;
        for (size_t block = 0; block < all.size(); ++block) {
            if (all.test(block)) {
                apply(block);
            }
        }
    }
    changed.reset();
    reset_seen = false;
    if (why && (stats.updates & 63) == 0) {
        // The incremental key against a full one: blocks written without a dirty mark.
        Key full{};
        u32 stale = 0, first_stale = ~0u;
        for (size_t block = 0; block < RegDirty::NumBlocks; ++block) {
            const Key k = BlockKey(regs, block);
            full.low += k.low;
            full.high += k.high;
            if (!(k == blocks[block])) {
                ++stale;
                first_stale = std::min<u32>(first_stale, u32(block));
                blocks[block] = k;
                std::memcpy(hashed.get() + block * RegDirty::BlockWords,
                            regs.reg_array.data() + block * RegDirty::BlockWords,
                            RegDirty::BlockWords * sizeof(u32));
            }
        }
        if (stale) {
            static u32 told = 0;
            if (told++ < 20) {
                std::printf("Pipeline memo why: %u blocks changed without a mark (first word %#x)\n",
                            stale, first_stale * RegDirty::BlockWords);
                std::fflush(stdout);
            }
            sum = full;
        }
    }
    return sum;
}

// ---- Parts of the full selection the remembered one repeats ------------------------------------

u32 PipelineCache::FillColorTargets(const Regs& regs, GraphicsPipelineKey& key) {
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable) {
        return 0;
    }
    u32 num_bound = 0;
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            continue; // no attachment bound or writing to it is disabled
        }
        ++num_bound;
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();
        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }
    return num_bound;
}

bool PipelineCache::MotionPossible(const Regs& regs, u32 num_bound) {
    return Shader::MotionVectors::positions_address != 0 && num_bound >= 5 &&
           !regs.color_buffers[Shader::MotionVectors::Output] && regs.depth_buffer.DepthValid() &&
           regs.depth_buffer.NumSamples() == 1 && !regs.IsClipDisabled() &&
           regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs;
}

bool PipelineCache::MotionWanted(const Shader::Info* vs) {
    // BB_OBJECT_MOTION_ALL=1: the old broad selection, for visual A/B tests.
    static const bool all_motion = [] {
        const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
        return value && value[0] == '1';
    }();
    if (all_motion) {
        return true;
    }
    if (!vs) {
        return false;
    }
    // Shaders with a bone palette (motion_history.h). Small skeletons (weapons, props) also
    // include static world pieces: the rasterizer gives those history only while their
    // constants change.
    for (const auto& resource : vs->buffers) {
        if (resource.IsSpecial()) {
            continue;
        }
        const auto buffer = resource.GetSharp(*vs);
        if (buffer.Valid() && buffer.GetStride() == 16 &&
            Motion::ClassifyBuffer(buffer.GetSize()) != Motion::BufferRole::Other) {
            return true;
        }
    }
    return false;
}

// ---- The remembered selection ------------------------------------------------------------------

void PipelineCache::InitRememberedSelection() {
    if (RegsState::Mode() != 0) {
        select_regs = std::make_unique<RegsState>(liverpool->regs);
        remembered = std::make_unique<RememberedSelection[]>(RememberedSlots);
    }
}

void PipelineCache::NoteRegsSent(const AmdGpu::RegDirty& dirty) {
    if (select_regs) {
        select_regs->Accumulate(dirty);
    }
}

void PipelineCache::ForgetSelection() {
    if (select_regs) {
        select_regs->Invalidate();
    }
}

void PipelineCache::PrintRememberedStats() {
    // BB_FRAME_STATS: how often the selection was remembered, every 2^18 lookups.
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (!stats || ((remembered_hits + remembered_misses) & 0x3FFFF) != 0x3FFFF) {
        return;
    }
    const double all = double(remembered_hits + remembered_misses);
    std::printf("Pipeline selection: %.1f%% remembered, %llu mismatches checked; misses: empty "
                "%llu, other key %llu, program %llu, hash %llu, fetch %llu, spec %llu, motion "
                "%llu, linked/replaced %llu; not remembered: stages %llu, program %llu, "
                "permutation %llu\n",
                100.0 * double(remembered_hits) / all, (unsigned long long)remembered_mismatches,
                (unsigned long long)remembered_why[0], (unsigned long long)remembered_why[1],
                (unsigned long long)remembered_why[2], (unsigned long long)remembered_why[3],
                (unsigned long long)remembered_why[4], (unsigned long long)remembered_why[5],
                (unsigned long long)remembered_why[6], (unsigned long long)remembered_why[7],
                (unsigned long long)remembered_why[8], (unsigned long long)remembered_why[9],
                (unsigned long long)remembered_why[10]);
    std::printf("Pipeline selection: %llu register resets, %.1f blocks a draw looked at, %.1f "
                "hashed\n",
                (unsigned long long)select_regs->resets, double(select_regs->blocks_seen) / all,
                double(select_regs->blocks_hashed) / all);
    std::fflush(stdout);
    select_regs->resets = select_regs->blocks_seen = select_regs->blocks_hashed = 0;
    remembered_why = {};
    remembered_hits = remembered_misses = 0;
}

const GraphicsPipeline* PipelineCache::TryRememberedSelection() {
    PrintRememberedStats();
    const auto& regs = liverpool->regs;
    select_key = select_regs->Update(regs, liverpool->pipe_dirty);
    auto& r = remembered[select_key.low % RememberedSlots];
    if (!r.pipeline || !(r.key == select_key) || r.epoch != pipelines_epoch) {
        ++remembered_misses;
        ++remembered_why[r.pipeline && r.epoch == pipelines_epoch ? 1 : 0];
        return nullptr;
    }
    u32 reason = 2;
    const auto forget = [&]() -> const GraphicsPipeline* {
        r.pipeline = nullptr;
        ++remembered_misses;
        ++remembered_why[reason];
        return nullptr;
    };
    // As RefreshGraphicsKey has it when the stages are looked up: the targets' formats (the
    // fragment stage's runtime info) and the motion choice (the vertex stage's).
    sel.motion = r.motion;
    std::memset(&sel.graphics_key, 0, sizeof(GraphicsPipelineKey));
    const u32 num_bound = FillColorTargets(regs, sel.graphics_key);
    Shader::Backend::Bindings binding{};
    for (const auto& s : r.stages) {
        reason = 2;
        const auto* pgm = regs.ProgramForStage(u32(s.hw));
        if (!pgm || !pgm->Address<u32*>() || !LooksLikeProgram(pgm->Address<u32*>(), s.hw, true)) {
            return forget();
        }
        const auto params = AmdGpu::GetParams(*pgm);
        reason = 3;
        if (params.hash != s.hash) {
            return forget(); // another program at that address
        }
        Program& program = *s.program;
        auto& info = program.info;
        info.pgm_base = params.Base(); // the inline constant buffer addresses depend on it
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
        reason = 4;
        if (info.has_fetch_shader &&
            !Shader::Gcn::FetchShaderDecodes(
                Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base))) {
            return forget(); // the full selection reads it back or skips the draw
        }
        const auto& runtime_info = BuildRuntimeInfo(sel, s.hw, s.sw);
        reason = 5;
        if (s.perm >= program.modules.size() ||
            !(program.modules[s.perm].spec ==
              Shader::StageSpecialization(info, runtime_info, profile, binding))) {
            return forget();
        }
        info.AddBindings(binding);
        program.last_used = s.perm;
    }
    const auto vs = std::ranges::find(r.stages, SwStage::Vertex, &RememberedSelection::Stage::sw);
    const bool motion = MotionPossible(regs, num_bound) &&
                        MotionWanted(vs != r.stages.end() ? &vs->program->info : nullptr);
    reason = 6;
    if (motion != r.motion) {
        return forget();
    }
    reason = 7;
    if (r.pipeline->bb_fast_linked) {
        return forget(); // the full lookup swaps in the optimized build (ResolveLinked)
    }
    ++remembered_hits;
    r.pipeline->bb_used = true;
    return r.pipeline;
}

void PipelineCache::ForgetRemembered() {
    ++pipelines_epoch; // every remembered selection: the pipeline it names may be gone
}

void PipelineCache::RememberSelection(GraphicsPipeline* pipeline) {
    auto& slot = remembered[select_key.low % RememberedSlots];
    slot.pipeline = nullptr;
    const auto& regs = liverpool->regs;
    // The plain vertex-fragment configuration (the hardware stages of most draws); geometry and
    // tessellation stages take the full selection.
    if (regs.stage_enable.raw != AmdGpu::ShaderStageEnable::VgtStages::Vs ||
        pipeline->bb_fast_linked) {
        ++remembered_why[8];
        return;
    }
    RememberedSelection r{.key = select_key, .pipeline = pipeline, .epoch = pipelines_epoch,
                          .motion = sel.motion};
    // In the full selection's order (the bindings run on from one stage to the next).
    for (const auto [hw, sw] : {std::pair{HwStage::Fragment, SwStage::Fragment},
                                std::pair{HwStage::Vertex, SwStage::Vertex}}) {
        const auto* info = sel.infos[u32(sw)];
        if (!info) {
            continue;
        }
        const auto* pgm = regs.ProgramForStage(u32(hw));
        if (!pgm || !pgm->Address<u32*>() || !AmdGpu::DirectBinaryInfo(pgm->Address<u32*>())) {
            ++remembered_why[9];
            return;
        }
        const u64 hash = AmdGpu::GetParams(*pgm).hash;
        const auto found = program_cache.find(hash);
        if (found == program_cache.end()) {
            ++remembered_why[9];
            return;
        }
        Program* program = found.value().get();
        // The permutation GetProgram took is the one it noted last.
        if (&program->info != info || program->last_used >= program->modules.size() ||
            program->modules[program->last_used].module != sel.modules[u32(sw)]) {
            ++remembered_why[10];
            return;
        }
        r.stages.push_back({program, program->last_used, hash, hw, sw});
    }
    slot = r;
}

} // namespace Vulkan
