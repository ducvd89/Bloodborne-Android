// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/plan/trace.h"

#include <utility>

namespace GcnV2::Plan {

namespace {

using Ir::Op;
using Ir::ValueKind;
using Ir::VarKind;

/// Constant bits behind a value (a bare Const, the halves of a Make64, or a copy of one).
bool ConstBits(const Ir::Program& program, u32 value, u64& bits) {
    if (value == Ir::NoValue || value >= program.values.size()) {
        return false;
    }
    const Ir::ValueInfo& info = program.Value(value);
    if (info.kind != ValueKind::Inst || info.block == Ir::NoBlock) {
        return false;
    }
    const Ir::Inst& inst = program.blocks[info.block].insts[info.index];
    const auto args = program.Args(inst);
    switch (inst.op) {
    case Op::Const:
        bits = inst.imm;
        return true;
    case Op::Copy:
    case Op::Bitcast:
        return !args.empty() && ConstBits(program, args[0], bits);
    case Op::Lo32: {
        u64 wide = 0;
        if (!args.empty() && ConstBits(program, args[0], wide)) {
            bits = u32(wide);
            return true;
        }
        return false;
    }
    case Op::Hi32: {
        u64 wide = 0;
        if (!args.empty() && ConstBits(program, args[0], wide)) {
            bits = wide >> 32;
            return true;
        }
        return false;
    }
    case Op::Make64: {
        u64 lo = 0;
        u64 hi = 0;
        if (args.size() == 2 && ConstBits(program, args[0], lo) &&
            ConstBits(program, args[1], hi)) {
            bits = lo | (hi << 32);
            return true;
        }
        return false;
    }
    default:
        return false;
    }
}

} // namespace


const char* DynamicReasonName(DynamicReason reason) noexcept {
    switch (reason) {
    case DynamicReason::None:
        return "none";
    case DynamicReason::Vgpr:
        return "vgpr";
    case DynamicReason::Offset:
        return "offset";
    case DynamicReason::Phi:
        return "phi";
    case DynamicReason::Partial:
        return "partial";
    case DynamicReason::Missing:
        return "missing";
    case DynamicReason::NonLinear:
        return "non-linear";
    case DynamicReason::Chain:
        return "chain";
    }
    return "?";
}

namespace {

/// Whether two origins denote the same descriptor dword. The Phi/Select branches use this:
/// Combine() for TraceDwords deliberately merges the *different* sources of one descriptor.
/// A select of an S# dword with one of the known sampler edits applied is still the same
/// descriptor: the post operation only changes sampler state that lives in that one word.
bool SameReference(const Origin& first, const Origin& next) {
    if (first.kind != next.kind || first.root != next.root || first.offset != next.offset ||
        first.value != next.value || first.table != next.table ||
        first.nested_table != next.nested_table || first.ptr_offset != next.ptr_offset) {
        return false;
    }
    if (first.modified == next.modified && first.patch == next.patch &&
        first.sampler_edits == next.sampler_edits) {
        return true;
    }
    // When every post operation on both paths is a recognized sampler edit, the location is
    // the same and only the edited word differs. Any unknown and/or operation keeps the use
    // dynamic: dropping it would change an arbitrary descriptor bit.
    return first.modified == first.benign_ops && next.modified == next.benign_ops;
}

/// Merges two origins that SameReference accepted. The location is the same, but the temporary
/// ABI binds the S# from constant memory and cannot bind an edited sampler, so prefer the path
/// with no post operation: that keeps the DwordSource equal to a plain use of the same S#
/// (one plan slot) instead of an edited word the ABI would ignore anyway. The recognized edits
/// are still recorded on the merged origin for a future sampler-variant path.
Origin MergeReference(const Origin& first, const Origin& next) {
    const bool first_plain = first.modified == 0;
    const bool next_plain = next.modified == 0;
    Origin result = (!first_plain && next_plain) ? next : first;
    result.sampler_edits = first.sampler_edits | next.sampler_edits;
    return result;
}

} // namespace

Origin Tracer::Dynamic(DynamicReason reason) {
    Origin origin;
    origin.kind = RefKind::Dynamic;
    origin.reason = reason;
    return origin;
}

Origin Tracer::Combine(const Origin& first, const Origin& next, bool& ok) const {
    if (!ok) {
        return first;
    }
    if (first.kind == RefKind::Dynamic) {
        return first;
    }
    if (next.kind == RefKind::Dynamic) {
        ok = false;
        return next;
    }
    if (first.kind == RefKind::None || next.kind == RefKind::None) {
        ok = false;
        return Dynamic(DynamicReason::Missing);
    }
    // Every dword is statically known; the resource keeps all per-dword sources, so a
    // descriptor assembled from separate S_LOADs is still traced (not one contiguous range).
    Origin result = first;
    result.modified += next.modified;
    result.benign_ops += next.benign_ops;
    result.sampler_edits |= next.sampler_edits;
    return result;
}

Origin Tracer::TraceDwords(std::span<const u32> args, u32 first, u32 count, bool& ok,
                           std::vector<Origin>* details) {
    ok = true;
    if (count == 0 || first == Ir::NoArg || first >= args.size() ||
        first + count > args.size()) {
        ok = false;
        return Dynamic(DynamicReason::Missing);
    }
    Origin result = Trace(args[first]);
    if (details != nullptr) {
        details->clear();
        details->reserve(count);
        details->push_back(result);
    }
    if (result.kind == RefKind::Dynamic || result.kind == RefKind::None) {
        ok = false;
        return result;
    }
    for (u32 i = 1; i < count; ++i) {
        const Origin next = Trace(args[first + i]);
        if (details != nullptr) {
            details->push_back(next);
        }
        result = Combine(result, next, ok);
        if (!ok) {
            break;
        }
    }
    return result;
}

Origin Tracer::Trace(u32 value) {
    if (value == Ir::NoValue || value >= program.values.size()) {
        return Dynamic(DynamicReason::Missing);
    }
    switch (state[value]) {
    case 1:
        return Dynamic(DynamicReason::NonLinear); // a phi cycle on the current path
    case 2:
        return memo[value];
    default:
        break;
    }
    state[value] = 1;
    Origin origin = TraceImpl(value);
    state[value] = 2;
    memo[value] = origin;
    return origin;
}

Origin Tracer::TraceLane(u32 value, u32 lane, u32 depth) {
    // A constant-lane read of a vector built by WriteLane is a direct copy of the SGPR/constant
    // written into that lane: the common "assemble an S# in VGPRs, then read each dword back"
    // form. Anything else leaves the lane contents unknown.
    if (depth > 64 || value == Ir::NoValue || value >= program.values.size()) {
        return Dynamic(DynamicReason::Vgpr);
    }
    const Ir::ValueInfo& info = program.Value(value);
    if (info.kind != ValueKind::Inst || info.block == Ir::NoBlock) {
        return Dynamic(DynamicReason::Vgpr);
    }
    const Ir::Inst& inst = program.blocks[info.block].insts[info.index];
    const auto args = program.Args(inst);
    if (inst.op == Op::Copy || inst.op == Op::Bitcast) {
        return args.empty() ? Dynamic(DynamicReason::Vgpr)
                            : TraceLane(args[0], lane, depth + 1);
    }
    if (inst.op != Op::WriteLane || args.size() < 3) {
        return Dynamic(DynamicReason::Vgpr);
    }
    u64 index = 0;
    if (!ConstBits(program, args[2], index)) {
        return Dynamic(DynamicReason::Vgpr); // a dynamic write may overwrite any lane
    }
    // V_WRITELANE_B32 and V_READLANE_B32 use the low six bits of the lane index (see
    // ir/interp.cpp and spirv_alu.cpp), so 64 writes lane 0, not another lane.
    if ((u32(index) & 63) == lane) {
        return Trace(args[1]);
    }
    return TraceLane(args[0], lane, depth + 1);
}

Origin Tracer::TraceImpl(u32 value) {
    const Ir::ValueInfo& info = program.Value(value);
    if (info.kind == ValueKind::Entry) {
        if (info.var == Ir::NoVar) {
            return Dynamic(DynamicReason::Missing);
        }
        const Ir::VarRef var = Ir::VariableOf(info.var);
        if (var.kind == VarKind::Sgpr) {
            Origin origin;
            origin.kind = RefKind::UserData;
            origin.root = var.index;
            return origin;
        }
        return Dynamic(DynamicReason::Vgpr);
    }
    if (info.kind == ValueKind::Phi) {
        const Ir::Phi& phi = program.blocks[info.block].phis[info.index];
        const auto phi_incoming = program.Incoming(phi);
        Origin result = Dynamic(DynamicReason::Missing);
        bool have = false;
        for (const u32 cfg_pred : predecessors[info.block]) {
            if (cfg_pred >= phi_incoming.size()) {
                continue;
            }
            const u32 incoming = phi_incoming[cfg_pred];
            if (incoming == Ir::NoValue) {
                continue;
            }
            const Origin next = Trace(incoming);
            if (next.kind == RefKind::None) {
                continue;
            }
            if (!have) {
                result = next;
                have = true;
                continue;
            }
            // Inputs must denote the same descriptor dword. Merging different roots/offsets
            // would report one traced resource for two different ones.
            if (next.kind == RefKind::Dynamic || !SameReference(result, next)) {
                return Dynamic(DynamicReason::Phi);
            }
            result = MergeReference(result, next);
        }
        return have ? result : Dynamic(DynamicReason::Missing);
    }

    // A dword folded to a constant keeps its bits: two different immediate descriptors must not
    // merge into one resource. ConstBits also covers Const/Make64/Hi32 of constants.
    u64 folded = 0;
    if (ConstBits(program, value, folded)) {
        Origin origin;
        origin.kind = RefKind::Immediate;
        origin.value = folded;
        return origin;
    }

    const Ir::Inst& inst = program.blocks[info.block].insts[info.index];
    const auto args = program.Args(inst);
    const auto arg = [args](u32 i) {
        return i < args.size() ? args[i] : Ir::NoValue;
    };
    switch (inst.op) {
    case Op::Copy:
    case Op::Bitcast:
    case Op::Lo32:
        return Trace(arg(0));
    case Op::Hi32: {
        Origin origin = Trace(arg(0));
        if (origin.kind == RefKind::UserData) {
            origin.offset += 4;
        } else if (origin.kind == RefKind::Immediate) {
            origin.value >>= 32;
        }
        return origin;
    }
    case Op::Make64:
        return Trace(arg(0));
    case Op::Const: {
        Origin origin;
        origin.kind = RefKind::Immediate;
        origin.value = inst.imm;
        return origin;
    }
    case Op::IAdd: {
        u64 right_bits = 0;
        u64 left_bits = 0;
        if (ConstBits(program, arg(1), right_bits)) {
            Origin origin = Trace(arg(0));
            if (origin.kind == RefKind::UserData) {
                origin.offset += u32(right_bits);
            } else if (origin.kind == RefKind::Immediate) {
                origin.value = u32(origin.value + right_bits);
            }
            return origin;
        }
        if (ConstBits(program, arg(0), left_bits)) {
            Origin origin = Trace(arg(1));
            if (origin.kind == RefKind::UserData) {
                origin.offset += u32(left_bits);
            } else if (origin.kind == RefKind::Immediate) {
                origin.value = u32(origin.value + left_bits);
            }
            return origin;
        }
        return Dynamic(DynamicReason::NonLinear);
    }
    case Op::Shl: {
        u64 shift = 0;
        if (!ConstBits(program, arg(1), shift) || shift >= 32) {
            return Dynamic(DynamicReason::NonLinear);
        }
        Origin origin = Trace(arg(0));
        if (origin.kind == RefKind::UserData) {
            origin.offset <<= u32(shift);
        } else if (origin.kind == RefKind::Immediate) {
            origin.value = u32(origin.value << shift);
        }
        return origin;
    }
    case Op::And:
    case Op::Or:
    case Op::Xor: {
        u64 bits = 0;
        const bool left = ConstBits(program, arg(0), bits);
        u64 right_bits = 0;
        const bool right = ConstBits(program, arg(1), right_bits);
        if (left == right) {
            return Dynamic(DynamicReason::NonLinear);
        }
        Origin origin = Trace(left ? arg(1) : arg(0));
        const u64 constant = left ? bits : right_bits;
        if (origin.kind == RefKind::UserData) {
            ++origin.modified;
            // Order-sensitive hash: s_and with 0xff and s_and with 0xff00 must not compare
            // equal just because both applied one post operation.
            origin.patch = origin.patch * 0x100000001b3ull + (u64(inst.op) << 32) + u32(constant);
            // The same masks the old frontend recognizes as S# dword 0 edits
            // (resource_discover_pass.cpp). They change sampler state only; the location of
            // the descriptor word is unchanged.
            u32 edit = SamplerEditNone;
            if (inst.op == Op::And) {
                switch (u32(constant)) {
                case 0xfffff1ffu:
                    edit = SamplerEditAnisoOffAtLod0;
                    break;
                case 0xfffffe00u:
                    edit = SamplerEditClampWrap;
                    break;
                case 0xfff8f1ffu:
                    edit = SamplerEditClearAniso;
                    break;
                default:
                    break;
                }
            } else if (inst.op == Op::Or && u32(constant) == 0x12u &&
                       (origin.sampler_edits & SamplerEditClampWrap) != 0) {
                edit = SamplerEditClampLastTexel;
            }
            if (edit != SamplerEditNone) {
                origin.sampler_edits |= edit;
                ++origin.benign_ops;
            }
        } else if (origin.kind == RefKind::Immediate) {
            const u32 mask = u32(constant);
            if (inst.op == Op::And) {
                origin.value &= mask;
            } else if (inst.op == Op::Or) {
                origin.value |= mask;
            } else {
                origin.value ^= mask;
            }
        }
        return origin;
    }
    case Op::Select:
    case Op::LaneSelect: {
        const Origin first = Trace(arg(1));
        const Origin second = Trace(arg(2));
        if (first.kind == RefKind::None || second.kind == RefKind::None ||
            first.kind == RefKind::Dynamic || second.kind == RefKind::Dynamic ||
            !SameReference(first, second)) {
            return Dynamic(DynamicReason::Phi);
        }
        return MergeReference(first, second);
    }
    case Op::ReadFirstLane:
        return Trace(arg(0));
    case Op::ReadLane: {
        u64 lane = 0;
        if (ConstBits(program, arg(1), lane)) {
            return TraceLane(arg(0), u32(lane & 63), 0);
        }
        return Dynamic(DynamicReason::Vgpr);
    }
    case Op::ScalarLoad: {
        const Ir::MemInfo& mem = program.mem[inst.imm];
        if (mem.kind == Ir::MemKind::Clock) {
            return Dynamic(DynamicReason::Missing);
        }
        if (mem.resource_arg != Ir::NoArg) {
            // S_BUFFER_LOAD reads through a V#. The loaded dword is addressed by the V# contents,
            // not by the V#'s own user-data root plus an offset, so a descriptor built from it
            // needs a parent-resource chain the plan does not represent yet. Reporting the V#
            // root as a user-data offset would be a false "traced".
            return Dynamic(DynamicReason::Chain);
        }
        Origin base = Dynamic(DynamicReason::Missing);
        if (mem.address_arg != Ir::NoArg) {
            base = Trace(arg(mem.address_arg));
        }
        if (base.kind != RefKind::UserData && base.kind != RefKind::Immediate) {
            return base.kind == RefKind::None ? Dynamic(DynamicReason::Missing) : base;
        }
        if (base.kind == RefKind::UserData && base.sampler_edits != 0) {
            // The recognized masks name S# dword 0 fields, but this origin is an address:
            // an and/or on a table pointer (e.g. 0xfffffe00 alignment) is not a sampler edit.
            // Treating it as one would merge two different addresses into one "S#".
            return Dynamic(DynamicReason::Offset);
        }
        u32 delta = mem.offset + 4 * u32(mem.word);
        if ((mem.flags & Ir::MemImmOffset) == 0) {
            // A register offset is a byte offset. When the register holds a constant (the common
            // "s_mov sN, imm; s_load s[x:y], s[a:b], sN" form), the table entry is still known;
            // only a runtime-computed offset makes the descriptor dynamic.
            u64 offset_bits = 0;
            if (mem.offset_arg == Ir::NoArg ||
                !ConstBits(program, arg(mem.offset_arg), offset_bits)) {
                return Dynamic(DynamicReason::Offset);
            }
            delta += u32(offset_bits);
        }
        if (base.kind == RefKind::UserData) {
            if (base.nested_table) {
                return Dynamic(DynamicReason::Chain); // 3rd-level SRT is not traced
            }
            if (base.table) {
                // 2nd-level SRT: ud[root] -> SRT1[ptr_offset] -> SRT2[delta]. Verify the high
                // 32 bits of Make64(lo, hi) come from SRT1[ptr_offset + 4] when Make64 is present.
                u32 addr_val = arg(mem.address_arg);
                for (u32 d = 0; d < 16 && addr_val != Ir::NoValue && addr_val < program.values.size();
                     ++d) {
                    const Ir::ValueInfo& ai = program.Value(addr_val);
                    if (ai.kind != ValueKind::Inst || ai.block == Ir::NoBlock) {
                        break;
                    }
                    const Ir::Inst& ainst = program.blocks[ai.block].insts[ai.index];
                    if ((ainst.op == Op::Copy || ainst.op == Op::Bitcast) &&
                        !program.Args(ainst).empty()) {
                        addr_val = program.Args(ainst)[0];
                    } else if (ainst.op == Op::Make64 && program.Args(ainst).size() == 2) {
                        const Origin hi = Trace(program.Args(ainst)[1]);
                        if (hi.kind != RefKind::UserData || !hi.table || hi.nested_table ||
                            hi.root != base.root || hi.offset != base.offset + 4u) {
                            return Dynamic(DynamicReason::Chain);
                        }
                        break;
                    } else {
                        break;
                    }
                }
                base.nested_table = true;
                base.ptr_offset = base.offset;
                base.offset = delta;
            } else {
                base.offset += delta;
                // The address SGPR points at a constant table bound at 16384 + root, not at a
                // value inside the user-data block.
                base.table = true;
            }
        } else if (base.kind == RefKind::Immediate) {
            // The address is a 64-bit constant here; keep the upper half (two pointers that
            // differ above 4 GiB must not merge into one constant resource).
            base.value += delta;
        }
        return base;
    }
    default:
        break;
    }
    if (!info.uniform) {
        return Dynamic(DynamicReason::Vgpr);
    }
    return Dynamic(DynamicReason::NonLinear);
}

} // namespace GcnV2::Plan
