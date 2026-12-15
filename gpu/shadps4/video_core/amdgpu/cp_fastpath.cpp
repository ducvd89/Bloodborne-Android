// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: graphics register packets and the batched register walk (cp_fastpath.h). The walk is
// ported from upstream bloodborne_pc 0.8 (CommandProcessor::FastPackets, from bine) onto this
// tree's shadPS4-style walk (Liverpool::ProcessGraphics).

#include "video_core/amdgpu/cp_fastpath.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "common/assert.h"
#include "video_core/amdgpu/pm4_cmds.h"

namespace AmdGpu {

// ---- What a register packet does (moved here from liverpool.cpp) -----------------------------

// The GPU thread and the draw-preparation workers both go through ApplyPacket, and both fold
// every register-writing packet into a running checksum: equal checksums at a draw mean equal
// register files.
u64 Pm4Regs::HashPacket(u64 checksum, const u32* words, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        checksum = (checksum ^ words[i]) * 0x9E3779B97F4A7C15ull;
        checksum ^= checksum >> 29;
    }
    return checksum;
}

namespace {
constexpr u32 ComputeShOffset = 0x200;
constexpr u32 ComputeWords = sizeof(ComputeProgram) / 4;

bool InComputeRange(u32 offset) {
    return offset >= ComputeShOffset && offset <= ComputeShOffset + ComputeWords;
}
} // namespace

void Pm4Regs::ApplyPacket(Regs& regs, const PM4Header* header, u64& checksum, RegDirty* dirty) {
    const u32 count = header->type3.NumWords();
    const auto* payload = reinterpret_cast<const u32*>(header + 2);
    const auto mark = [&](u32 word, u32 words) {
        if (dirty) {
            dirty->Mark(word, words);
        }
    };
    const auto mark_field = [&](const auto& field) {
        if (dirty) {
            dirty->MarkField(regs, field);
        }
    };
    switch (header->type3.opcode) {
    case PM4ItOpcode::ClearState:
        regs.SetDefaults();
        if (dirty) {
            dirty->Clear();
            dirty->reset = true;
        }
        break;
    case PM4ItOpcode::SetConfigReg: {
        const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
        std::memcpy(&regs.reg_array[Regs::ConfigRegWordOffset + set_data->reg_offset], payload,
                    (count - 1) * sizeof(u32));
        mark(Regs::ConfigRegWordOffset + set_data->reg_offset, count - 1);
        break;
    }
    case PM4ItOpcode::SetContextReg: {
        const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
        std::memcpy(&regs.reg_array[Regs::ContextRegWordOffset + set_data->reg_offset], payload,
                    (count - 1) * sizeof(u32));
        mark(Regs::ContextRegWordOffset + set_data->reg_offset, count - 1);
        break;
    }
    case PM4ItOpcode::SetShReg: {
        const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
        // The compute program range goes to the queue's cs_state, not to regs.
        if (!InComputeRange(set_data->reg_offset)) {
            std::memcpy(&regs.reg_array[Regs::ShRegWordOffset + set_data->reg_offset], payload,
                        (count - 1) * sizeof(u32));
            mark(Regs::ShRegWordOffset + set_data->reg_offset, count - 1);
        }
        break;
    }
    case PM4ItOpcode::SetUconfigReg: {
        const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
        std::memcpy(&regs.reg_array[Regs::UconfigRegWordOffset + set_data->reg_offset], payload,
                    (count - 1) * sizeof(u32));
        mark(Regs::UconfigRegWordOffset + set_data->reg_offset, count - 1);
        break;
    }
    case PM4ItOpcode::IndexType:
        regs.index_buffer_type.raw = reinterpret_cast<const PM4CmdDrawIndexType*>(header)->raw;
        mark_field(regs.index_buffer_type);
        break;
    case PM4ItOpcode::DrawIndex2: {
        const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndex2*>(header);
        regs.max_index_size = draw_index->max_size;
        regs.index_base_address.base_addr_lo = draw_index->index_base_lo;
        regs.index_base_address.base_addr_hi = draw_index->index_base_hi;
        regs.num_indices = draw_index->index_count;
        mark_field(regs.max_index_size);
        mark_field(regs.index_base_address);
        mark_field(regs.num_indices);
        regs.draw_initiator = draw_index->draw_initiator;
        mark_field(regs.draw_initiator);
        break;
    }
    case PM4ItOpcode::DrawIndexOffset2: {
        const auto* draw_index_off = reinterpret_cast<const PM4CmdDrawIndexOffset2*>(header);
        regs.max_index_size = draw_index_off->max_size;
        regs.num_indices = draw_index_off->index_count;
        regs.draw_initiator = draw_index_off->draw_initiator;
        mark_field(regs.max_index_size);
        mark_field(regs.num_indices);
        mark_field(regs.draw_initiator);
        break;
    }
    case PM4ItOpcode::DrawIndexAuto: {
        const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndexAuto*>(header);
        mark_field(regs.num_indices);
        mark_field(regs.draw_initiator);
        regs.num_indices = draw_index->index_count;
        regs.draw_initiator = draw_index->draw_initiator;
        break;
    }
    case PM4ItOpcode::NumInstances:
        regs.num_instances.num_instances =
            reinterpret_cast<const PM4CmdDrawNumInstances*>(header)->num_instances;
        mark_field(regs.num_instances);
        break;
    case PM4ItOpcode::IndexBase: {
        const auto* index_base = reinterpret_cast<const PM4CmdDrawIndexBase*>(header);
        regs.index_base_address.base_addr_lo = index_base->addr_lo;
        regs.index_base_address.base_addr_hi = index_base->addr_hi;
        mark_field(regs.index_base_address);
        break;
    }
    case PM4ItOpcode::IndexBufferSize:
        regs.num_indices = reinterpret_cast<const PM4CmdDrawIndexBufferSize*>(header)->num_indices;
        mark_field(regs.num_indices);
        break;
    case PM4ItOpcode::EventWrite: {
        const auto* event = reinterpret_cast<const PM4CmdEventWrite*>(header);
        if (event->event_type.Value() != EventType::SoVgtStreamoutFlush) {
            return;
        }
        // TODO: handle proper synchronization, for now signal that update is done immediately
        regs.cp_strmout_cntl.offset_update_done = 1;
        mark_field(regs.cp_strmout_cntl);
        break;
    }
    default:
        return;
    }
    checksum = HashPacket(checksum, reinterpret_cast<const u32*>(header), count + 1);
}

void Pm4Regs::ApplyContextHints(const PM4Header* header,
                                std::array<CbDbExtent, NUM_COLOR_BUFFERS>& cb, CbDbExtent& db) {
    // In the case of HW, render target memory has alignment as color block operates on tiles.
    // There is no information of actual resource extents stored in CB context regs, so any
    // deduction of it from slices/pitch will lead to a larger surface created. The same applies
    // to the depth targets. Fortunately, the guest always sends a trailing NOP packet right after
    // the context regs setup, so we can use the heuristic below and extract the hint to
    // determine actual resource dims.
    enum : u32 {
        DbZInfo = 0xA010,
        CbColor0Base = 0xA318,
        CbColor1Base = 0xA327,
        CbColor7Base = 0xA381,
        CbColor0Cmask = 0xA31F,
        CbColor1Cmask = 0xA32E,
        CbColor7Cmask = 0xA388,
    };
    const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
    const u32 reg_addr = Regs::ContextRegWordOffset + set_data->reg_offset;
    const auto* payload = reinterpret_cast<const u32*>(header + 2);
    constexpr u32 BaseStride = CbColor1Base - CbColor0Base;
    constexpr u32 CmaskStride = CbColor1Cmask - CbColor0Cmask;
    if (reg_addr >= CbColor0Base && reg_addr <= CbColor7Base &&
        (reg_addr - CbColor0Base) % BaseStride == 0) {
        const u32 col_buf_id = (reg_addr - CbColor0Base) / BaseStride;
        ASSERT(col_buf_id < NUM_COLOR_BUFFERS);
        const u32 nop_offset = header->type3.count;
        if (nop_offset == 0x0e || nop_offset == 0x0d || nop_offset == 0x0b) {
            ASSERT_MSG(payload[nop_offset] == 0xc0001000,
                       "NOP hint is missing in CB setup sequence");
            cb[col_buf_id].raw = payload[nop_offset + 1];
        } else {
            cb[col_buf_id].raw = 0;
        }
    } else if (reg_addr >= CbColor0Cmask && reg_addr <= CbColor7Cmask &&
               (reg_addr - CbColor0Cmask) % CmaskStride == 0) {
        const u32 col_buf_id = (reg_addr - CbColor0Cmask) / CmaskStride;
        ASSERT(col_buf_id < NUM_COLOR_BUFFERS);
        const u32 nop_offset = header->type3.count;
        if (nop_offset == 0x04) {
            ASSERT_MSG(payload[nop_offset] == 0xc0001000,
                       "NOP hint is missing in CB setup sequence");
            cb[col_buf_id].raw = payload[nop_offset + 1];
        }
    } else if (reg_addr == DbZInfo) {
        if (header->type3.count == 8) {
            ASSERT_MSG(payload[20] == 0xc0001000, "NOP hint is missing in DB setup sequence");
            db.raw = payload[21];
        } else {
            db.raw = 0;
        }
    }
}

// ---- The batched walk -------------------------------------------------------------------------

namespace CpFastPath {

Mode ParseMode(const char* value) {
    if (value == nullptr || *value == '\0') {
        return Mode::On;
    }
    if (value[0] == '0' || std::strcmp(value, "off") == 0 || std::strcmp(value, "false") == 0) {
        return Mode::Off;
    }
    return std::strcmp(value, "verify") == 0 ? Mode::Verify : Mode::On;
}

Mode GetMode() {
    static const Mode mode = [] {
        const Mode parsed = ParseMode(std::getenv("BB_CP_FASTPATH"));
        if (parsed == Mode::Off) {
            std::printf("GPU: batched PM4 register walk off (BB_CP_FASTPATH=0)\n");
        } else if (parsed == Mode::Verify) {
            std::printf("GPU: batched PM4 register walk in verify mode (BB_CP_FASTPATH=verify): "
                        "every register packet is applied both ways and compared\n");
        }
        return parsed;
    }();
    return mode;
}

Counters& Stats() {
    static Counters counters;
    return counters;
}

namespace {

/// The register words of a SET_*_REG packet, copied through a small size switch (one word
/// directly) instead of one variable-length memcpy call for every tiny packet.
inline void CopyWords(u32* dst, const u32* src, u32 count) {
    switch (count) {
    case 1:
        dst[0] = src[0];
        return;
    case 2:
        std::memcpy(dst, src, 2 * sizeof(u32));
        return;
    case 3:
        std::memcpy(dst, src, 3 * sizeof(u32));
        return;
    case 4:
        std::memcpy(dst, src, 4 * sizeof(u32));
        return;
    default:
        std::memcpy(dst, src, count * sizeof(u32));
        return;
    }
}

/// Whether a NOP does nothing on the regular walk (its payload is none the walk acts on).
inline bool PlainNop(u32 body_words, const u32* body) {
    if (body_words <= 1) {
        // header.count == 0: the walk looks no further (data_block[0] is not read).
        return true;
    }
    switch (body[0]) {
    case PM4CmdNop::PayloadType::PatchedFlip:
    case PM4CmdNop::PayloadType::DebugMarkerPush:
    case PM4CmdNop::PayloadType::DebugColorMarkerPush:
    case PM4CmdNop::PayloadType::DebugMarkerPop:
        return false;
    default:
        return true;
    }
}

/// One register packet the fast way: the regular walk's effects without its per-packet overhead.
inline void FastApply(const State& s, const u32* packet, u32 body_words, u32 index,
                      const u32* values, u32 count, bool hints) {
    if (count != 0) {
        CopyWords(s.regs->reg_array.data() + index, values, count);
        s.dirty->Mark(index, count);
    }
    *s.checksum = Pm4Regs::HashPacket(*s.checksum, packet, body_words + 1);
    if (hints) {
        Pm4Regs::ApplyContextHints(reinterpret_cast<const PM4Header*>(packet), *s.cb_extent,
                                   *s.db_extent);
    }
}

/// BB_CP_FASTPATH=verify: one register packet both ways. The regular one is the reference and
/// stays; a difference is counted and the first one printed.
void Verify(const State& s, const u32* packet, u32 body_words, u32 index, const u32* values,
            u32 count, bool hints) {
    thread_local std::vector<u32> saved, wanted;
    auto& regs = *s.regs;
    u32* const dst = count != 0 ? regs.reg_array.data() + index : nullptr;
    saved.assign(dst, dst + count);
    const RegDirty saved_dirty = *s.dirty;
    const u64 saved_checksum = *s.checksum;
    const auto saved_cb = *s.cb_extent;
    const CbDbExtent saved_db = *s.db_extent;

    // The regular way, as the walk does it.
    const auto* header = reinterpret_cast<const PM4Header*>(packet);
    Pm4Regs::ApplyPacket(regs, header, *s.checksum, s.dirty);
    if (hints) {
        Pm4Regs::ApplyContextHints(header, *s.cb_extent, *s.db_extent);
    }
    wanted.assign(dst, dst + count);
    const RegDirty wanted_dirty = *s.dirty;
    const u64 wanted_checksum = *s.checksum;
    const auto wanted_cb = *s.cb_extent;
    const CbDbExtent wanted_db = *s.db_extent;

    // Back to before the packet, then the fast way.
    std::copy(saved.begin(), saved.end(), dst);
    *s.dirty = saved_dirty;
    *s.checksum = saved_checksum;
    *s.cb_extent = saved_cb;
    *s.db_extent = saved_db;
    FastApply(s, packet, body_words, index, values, count, hints);

    const bool values_same = std::equal(wanted.begin(), wanted.end(), dst);
    const bool dirty_same =
        s.dirty->blocks == wanted_dirty.blocks && s.dirty->reset == wanted_dirty.reset;
    const bool checksum_same = *s.checksum == wanted_checksum;
    bool hints_same = s.db_extent->raw == wanted_db.raw;
    for (u32 i = 0; i < NUM_COLOR_BUFFERS; ++i) {
        hints_same &= (*s.cb_extent)[i].raw == wanted_cb[i].raw;
    }
    auto& stats = Stats();
    stats.verified.fetch_add(1, std::memory_order_relaxed);
    if (values_same && dirty_same && checksum_same && hints_same) {
        return;
    }
    // The regular result stays.
    std::copy(wanted.begin(), wanted.end(), dst);
    *s.dirty = wanted_dirty;
    *s.checksum = wanted_checksum;
    *s.cb_extent = wanted_cb;
    *s.db_extent = wanted_db;
    if (stats.mismatches.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::printf("BB_CP_FASTPATH=verify: FIRST MISMATCH in packet %#010x (%u words) writing "
                    "%#x+%u: values %s, dirty blocks %s, checksum %s, extent hints %s\n",
                    packet[0], body_words + 1, index, count, values_same ? "same" : "DIFFER",
                    dirty_same ? "same" : "DIFFER", checksum_same ? "same" : "DIFFER",
                    hints_same ? "same" : "DIFFER");
        std::fflush(stdout);
    }
}

} // namespace

const u32* Run(const State& s, const u32* at, const u32* const end, Mode mode,
               const std::atomic<u32>* interrupt) {
    const u32* const start = at;
    u64 packets = 0;
    auto& regs = *s.regs;
    const auto apply = [&](const u32* packet, u32 body_words, u32 index, const u32* values,
                           u32 count, bool hints) {
        if (mode == Mode::Verify) {
            Verify(s, packet, body_words, index, values, count, hints);
        } else {
            FastApply(s, packet, body_words, index, values, count, hints);
        }
    };
    const auto field_index = [&](const auto& field) {
        return u32((reinterpret_cast<const u8*>(&field) -
                    reinterpret_cast<const u8*>(regs.reg_array.data())) /
                   sizeof(u32));
    };

    while (at < end) {
        // Commands queued for this thread run between packets, as on the regular walk.
        if (interrupt != nullptr && interrupt->load(std::memory_order_relaxed) != 0) {
            break;
        }
        const u32 header = *at;
        const u32 type = header >> 30;
        if (type == 2) { // filler, one dword
            ++at;
            ++packets;
            continue;
        }
        if (type != 3) {
            break; // the regular walk reports it
        }
        const auto& h = *reinterpret_cast<const PM4Header*>(at);
        const u32 body_words = h.type3.NumWords();
        if (body_words == 0 || at + 1 + body_words > end) {
            break; // malformed or cut short: the regular walk's business
        }
        const u32* const body = at + 1;
        const PM4ItOpcode op = h.type3.opcode;
        switch (op) {
        case PM4ItOpcode::Nop:
            if (!PlainNop(body_words, body)) {
                goto stop; // markers and the flip do work
            }
            break;
        case PM4ItOpcode::ContextControl:
        case PM4ItOpcode::AcquireMem:
        case PM4ItOpcode::PfpSyncMe:
            break; // nothing on the regular walk either
        case PM4ItOpcode::SetConfigReg:
        case PM4ItOpcode::SetContextReg:
        case PM4ItOpcode::SetShReg:
        case PM4ItOpcode::SetUconfigReg: {
            const u32 offset = body[0] & 0xFFFF;
            if (op == PM4ItOpcode::SetShReg && InComputeRange(offset)) {
                goto stop; // the compute program: the queue's cs_state
            }
            const u32 bank = op == PM4ItOpcode::SetConfigReg    ? Regs::ConfigRegWordOffset
                             : op == PM4ItOpcode::SetContextReg ? Regs::ContextRegWordOffset
                             : op == PM4ItOpcode::SetShReg      ? Regs::ShRegWordOffset
                                                                : Regs::UconfigRegWordOffset;
            const u32 index = bank + offset;
            const u32 count = body_words - 1;
            if (index + count > Regs::NumRegs) {
                goto stop;
            }
            apply(at, body_words, index, body + 1, count, op == PM4ItOpcode::SetContextReg);
            break;
        }
        case PM4ItOpcode::IndexType:
            apply(at, body_words, field_index(regs.index_buffer_type), body, 1, false);
            break;
        case PM4ItOpcode::NumInstances:
            apply(at, body_words, field_index(regs.num_instances), body, 1, false);
            break;
        case PM4ItOpcode::IndexBufferSize:
            apply(at, body_words, field_index(regs.num_indices), body, 1, false);
            break;
        default:
            goto stop;
        }
        at += 1 + body_words;
        ++packets;
    }
stop:
    if (mode == Mode::Verify && at != start) {
        // Counted in verify mode only (no shared counter on the hot path).
        auto& stats = Stats();
        stats.packets.fetch_add(packets, std::memory_order_relaxed);
        stats.runs.fetch_add(1, std::memory_order_relaxed);
    }
    return at;
}

} // namespace CpFastPath

} // namespace AmdGpu
