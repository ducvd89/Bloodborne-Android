// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <string>

#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

u32 VariableId(VarKind kind, u32 index) noexcept {
    switch (kind) {
    case VarKind::Sgpr:
        return index < SgprCount ? index : NoVar;
    case VarKind::Vgpr:
        return index < VgprCount ? SgprCount + index : NoVar;
    case VarKind::Vcc:
        return SgprCount + VgprCount;
    case VarKind::Exec:
        return SgprCount + VgprCount + 1;
    case VarKind::Scc:
        return SgprCount + VgprCount + 2;
    case VarKind::M0:
        return SgprCount + VgprCount + 3;
    }
    return NoVar;
}

VarRef VariableOf(u32 id) noexcept {
    if (id < SgprCount) {
        return {VarKind::Sgpr, u16(id)};
    }
    if (id < SgprCount + VgprCount) {
        return {VarKind::Vgpr, u16(id - SgprCount)};
    }
    switch (id - (SgprCount + VgprCount)) {
    case 0:
        return {VarKind::Vcc, 0};
    case 1:
        return {VarKind::Exec, 0};
    case 2:
        return {VarKind::Scc, 0};
    default:
        return {VarKind::M0, 0};
    }
}

Type VariableType(u32 id) noexcept {
    switch (VariableOf(id).kind) {
    case VarKind::Vcc:
    case VarKind::Exec:
        return Type::B64;
    case VarKind::Scc:
        return Type::U1;
    default:
        return Type::B32;
    }
}

bool VariableUniform(u32 id) noexcept {
    // A VGPR is one value per lane. VCC/EXEC are wave-wide masks: every lane of the wave agrees
    // on them, so they are uniform (a vector compare produces a varying u1 first and Ballot of
    // it is the uniform mask).
    return VariableOf(id).kind != VarKind::Vgpr;
}

std::string VariableName(u32 id) {
    const VarRef var = VariableOf(id);
    switch (var.kind) {
    case VarKind::Sgpr:
        return "s" + std::to_string(var.index);
    case VarKind::Vgpr:
        return "v" + std::to_string(var.index);
    case VarKind::Vcc:
        return "vcc";
    case VarKind::Exec:
        return "exec";
    case VarKind::Scc:
        return "scc";
    case VarKind::M0:
        return "m0";
    }
    return "?";
}

} // namespace GcnV2::Ir
