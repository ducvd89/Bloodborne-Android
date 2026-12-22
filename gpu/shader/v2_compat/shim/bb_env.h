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
