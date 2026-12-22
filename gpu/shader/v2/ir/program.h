// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: the SSA IR program. One Block here is one leaf of the structured
// control-flow tree of step 2 (a Block node, or one case of the state-machine fallback), and
// values are SSA nodes with an explicit uniform (SGPR/wave mask) or varying (VGPR) class.
#pragma once

#include <array>
#include <initializer_list>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/ir/mem.h"
#include "shader/v2/ir/op.h"
#include "shader/v2/ir/type.h"

namespace GcnV2::Ir {

inline constexpr u32 NoValue = 0xFFFFFFFFu;
inline constexpr u32 NoVar = 0xFFFFu;
inline constexpr u32 NoBlock = Cfg::NoBlock;

/// Lightweight non-allocating argument slice acceptor for AddInst / AddVoid / SetArgs.
struct ArgList {
    const u32* ptr = nullptr;
    size_t len = 0;

    constexpr ArgList() noexcept = default;
    constexpr ArgList(std::initializer_list<u32> list) noexcept
        : ptr{list.begin()}, len{list.size()} {}
    constexpr ArgList(std::span<const u32> span) noexcept
        : ptr{span.data()}, len{span.size()} {}
    template <size_t N>
    constexpr ArgList(const std::array<u32, N>& arr) noexcept
        : ptr{arr.data()}, len{N} {}
    ArgList(const std::vector<u32>& vec) noexcept
        : ptr{vec.data()}, len{vec.size()} {}

    [[nodiscard]] constexpr std::span<const u32> Span() const noexcept { return {ptr, len}; }
    [[nodiscard]] constexpr const u32* data() const noexcept { return ptr; }
    [[nodiscard]] constexpr size_t size() const noexcept { return len; }
    [[nodiscard]] constexpr bool empty() const noexcept { return len == 0; }
    [[nodiscard]] constexpr const u32* begin() const noexcept { return ptr; }
    [[nodiscard]] constexpr const u32* end() const noexcept { return ptr + len; }
};

/// Non-owning read-only view into `Program::arg_pool`, rebound when `Program` is copied or moved.
struct ArgView {
    const std::vector<u32>* pool = nullptr;
    u32 begin_idx = 0;
    u32 count = 0;

    [[nodiscard]] bool empty() const noexcept { return count == 0; }
    [[nodiscard]] size_t size() const noexcept { return count; }
    [[nodiscard]] const u32* data() const noexcept {
        return (pool != nullptr && count != 0) ? pool->data() + begin_idx : nullptr;
    }
    [[nodiscard]] const u32* begin() const noexcept { return data(); }
    [[nodiscard]] const u32* end() const noexcept { return data() + count; }
    [[nodiscard]] u32 operator[](size_t i) const noexcept { return (*pool)[begin_idx + i]; }
    [[nodiscard]] operator std::span<const u32>() const noexcept { return {data(), size()}; }
};

/// The machine register a variable stands for. A 64-bit SGPR/VGPR operand spans two adjacent
/// 32-bit variables; VCC/EXEC are one 64-bit wave mask, SCC one bit, M0 one dword.
enum class VarKind : u8 {
    Sgpr,
    Vgpr,
    Vcc,
    Exec,
    Scc,
    M0,
};

enum class ValueKind : u8 {
    Entry, ///< the value a register has on entry (undef, or the architectural reset value)
    Inst,
    Phi,
};

struct VarRef {
    VarKind kind = VarKind::Sgpr;
    u16 index = 0;
};

inline constexpr u32 SgprCount = 104;
inline constexpr u32 VgprCount = 256;
inline constexpr u32 VarCount = SgprCount + VgprCount + 4;

[[nodiscard]] u32 VariableId(VarKind kind, u32 index) noexcept;
[[nodiscard]] VarRef VariableOf(u32 id) noexcept;
[[nodiscard]] Type VariableType(u32 id) noexcept;
[[nodiscard]] bool VariableUniform(u32 id) noexcept;
[[nodiscard]] std::string VariableName(u32 id);

struct ValueInfo {
    Type type = Type::Undefined;
    bool uniform = false;
    ValueKind kind = ValueKind::Entry;
    u32 var = NoVar;       ///< the register this value belongs to, when it defines one
    u32 block = NoBlock;   ///< defining block/index for Inst and Phi
    u32 index = 0;
    u64 entry_bits = 0;    ///< initial bits for Entry values
};

struct Inst {
    Op op = Op::Nop;
    Type type = Type::Undefined;
    bool uniform = true;
    u32 flags = 0;
    u32 imm = 0; ///< constant bits, compare condition, or opaque name index
    u32 pc = 0;
    u32 result = NoValue;
    u32 arg_begin = 0;
    u32 arg_count = 0;
    ArgView args{};
};

struct Phi {
    u32 result = NoValue;
    u32 var = NoVar;
    Type type = Type::Undefined;
    bool uniform = true;
    u32 arg_begin = 0;
    u32 arg_count = 0;
    ArgView incoming{}; ///< one per CFG predecessor, NoValue when not on a reachable path
};

struct Block {
    u32 cfg_block = NoBlock;
    u32 order = 0;
    u32 begin_pc = 0;
    u32 end_pc = 0;
    bool divergent = false;
    Cfg::BranchCond cond = Cfg::BranchCond::None;
    u32 branch_cond = NoValue; ///< per-lane U1 condition for BranchCond::LaneTrue/LaneFalse
    std::vector<Cfg::Edge> succ;
    std::vector<Phi> phis;
    std::vector<Inst> insts;
};

struct Program {
    std::vector<ValueInfo> values;
    std::vector<Block> blocks;
    std::vector<u32> block_of_cfg; ///< CFG block -> IR block (NoBlock for unreachable blocks)
    std::vector<std::string> opaque_names;
    std::vector<std::string> unsupported; ///< one entry per machine instruction not translated
    std::vector<MemInfo> mem;             ///< typed memory payloads, `Inst::imm` indexes this
    std::vector<std::string> mem_names;   ///< machine mnemonic of each MemInfo (for dumps)
    std::unordered_map<u64, u32> undef_cache;
    std::vector<u32> arg_pool;            ///< flat argument arena for all Inst::arg_* and Phi::arg_*

    u64 machine_instructions = 0;
    u64 alu_translated = 0;
    u64 alu_unsupported = 0;
    u64 memory_nodes = 0;
    u64 memory_unsupported = 0; ///< memory instructions the translator refuses silently to mis-lower
    u64 control_ignored = 0;
    u64 other_nodes = 0;
    bool order_fallback = false;

    Program() = default;
    Program(const Program& other);
    Program(Program&& other) noexcept;
    Program& operator=(const Program& other);
    Program& operator=(Program&& other) noexcept;

    /// Rebinds every instruction and phi `ArgView` to this `Program::arg_pool`.
    void RebindArgViews() noexcept;

    [[nodiscard]] const ValueInfo& Value(u32 id) const {
        return values[id];
    }
    [[nodiscard]] ValueInfo& Value(u32 id) {
        return values[id];
    }

    [[nodiscard]] std::span<const u32> Args(const Inst& inst) const noexcept {
        return inst.arg_count == 0
                   ? std::span<const u32>{}
                   : std::span<const u32>{arg_pool.data() + inst.arg_begin, inst.arg_count};
    }
    [[nodiscard]] std::span<u32> MutableArgs(Inst& inst) noexcept {
        return inst.arg_count == 0
                   ? std::span<u32>{}
                   : std::span<u32>{arg_pool.data() + inst.arg_begin, inst.arg_count};
    }
    [[nodiscard]] std::span<const u32> Incoming(const Phi& phi) const noexcept {
        return phi.arg_count == 0
                   ? std::span<const u32>{}
                   : std::span<const u32>{arg_pool.data() + phi.arg_begin, phi.arg_count};
    }
    [[nodiscard]] std::span<u32> MutableIncoming(Phi& phi) noexcept {
        return phi.arg_count == 0
                   ? std::span<u32>{}
                   : std::span<u32>{arg_pool.data() + phi.arg_begin, phi.arg_count};
    }

    void SetArgs(Inst& inst, ArgList new_args);
    void AppendArg(Inst& inst, u32 arg);
    void SetIncoming(Phi& phi, ArgList new_incoming);
    void AssignIncoming(Phi& phi, u32 count, u32 fill = NoValue);
    void AppendIncoming(Phi& phi, u32 value);

    /// Allocates a value record and returns its id.
    u32 AddValue(Type type, bool uniform, ValueKind kind, u32 var = NoVar, u64 entry_bits = 0);
    /// Appends an instruction whose result is `type`; returns the result value id.
    u32 AddInst(Block& block, Op op, Type type, bool uniform, ArgList args, u32 imm = 0,
                u32 flags = 0, u32 pc = 0);
    /// Appends an instruction without a result (Nop, stores).
    void AddVoid(Block& block, Op op, ArgList args, u32 imm = 0, u32 flags = 0,
                 u32 pc = 0);
    /// A shared Undef value of `type`.
    u32 Undef(Type type, bool uniform);
    /// An opaque node with a symbol name; its result is `type`.
    u32 AddOpaque(Block& block, std::string name, Type type, bool uniform,
                  ArgList args, u32 pc);
};

} // namespace GcnV2::Ir

#include "shader/v2/ir/uses.h"
