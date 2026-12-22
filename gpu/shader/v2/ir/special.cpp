// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

u32 Emitter::Scc() {
    return ValueOfVar(VariableId(VarKind::Scc, 0));
}

void Emitter::SetScc(u32 value) {
    DefineVar(VariableId(VarKind::Scc, 0), EnsureType(value, Type::U1));
}

u32 Emitter::Exec() {
    return ValueOfVar(VariableId(VarKind::Exec, 0));
}

void Emitter::SetExec(u32 value) {
    DefineVar(VariableId(VarKind::Exec, 0), EnsureType(value, Type::B64));
}

} // namespace GcnV2::Ir
