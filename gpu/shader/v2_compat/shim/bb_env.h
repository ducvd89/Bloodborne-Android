// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Translator v2 glue: upstream's environment helpers.
#pragma once

#include <cstdlib>
#include <cstring>

/// The variable's value, or nullptr when unset.
inline const char* bb_env(const char* name) {
    return std::getenv(name);
}

/// Set, not empty and not "0".
inline int bb_env_on(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

/// Set to a value starting with "0".
inline int bb_env_off(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == '0';
}

/// BB_SHADER_V2 with this tree's default: unset, empty, "0" and "off" are "off" (upstream's
/// default is "on").
inline const char* bb_shader_v2_mode() {
    const char* value = std::getenv("BB_SHADER_V2");
    if (value == nullptr || value[0] == '\0' || std::strcmp(value, "0") == 0) {
        return "off";
    }
    return value;
}
