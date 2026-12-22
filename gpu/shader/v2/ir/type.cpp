// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/type.h"

namespace GcnV2::Ir {

u32 BitWidth(Type type) noexcept {
    switch (type) {
    case Type::U1:
        return 1;
    case Type::B32:
    case Type::F32:
        return 32;
    case Type::B64:
    case Type::F64:
        return 64;
    case Type::F16:
        return 16;
    default:
        return 0;
    }
}

bool IsFloat(Type type) noexcept {
    return type == Type::F16 || type == Type::F32 || type == Type::F64;
}

Type StorageType(Type type) noexcept {
    switch (type) {
    case Type::F16:
        return Type::F16;
    case Type::F32:
    case Type::F64:
        return type == Type::F32 ? Type::B32 : Type::B64;
    default:
        return type;
    }
}

const char* TypeName(Type type) noexcept {
    switch (type) {
    case Type::U1:
        return "u1";
    case Type::B32:
        return "b32";
    case Type::B64:
        return "b64";
    case Type::F16:
        return "f16";
    case Type::F32:
        return "f32";
    case Type::F64:
        return "f64";
    default:
        return "undef";
    }
}

} // namespace GcnV2::Ir
