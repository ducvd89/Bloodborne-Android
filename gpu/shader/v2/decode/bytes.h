// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstring>
#include <span>

#include "common/types.h"
#include "shader/v2/decode/decode.h"

namespace GcnV2 {

inline u32 ReadU32(std::span<const u8> code, size_t offset) {
    u32 value;
    std::memcpy(&value, code.data() + offset, sizeof(value));
    return value;
}

inline u64 ReadU64(std::span<const u8> code, size_t offset) {
    u64 value;
    std::memcpy(&value, code.data() + offset, sizeof(value));
    return value;
}

inline bool DecodeFail(DecodeError* error, size_t offset, const char* message) {
    if (error != nullptr) {
        error->offset = u32(offset);
        error->message = message;
    }
    return false;
}

} // namespace GcnV2
