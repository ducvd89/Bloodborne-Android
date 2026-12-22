// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Translator v2 glue: the code generation switches it takes from upstream's game profile, at the
// values of a profile that does not override them (upstream games/game_profile.h).
#pragma once

#include <cstdint>
#include <string_view>

#include "shim/bb_env.h"

namespace Game {

/// The variable when set and not "0"/empty; `unset` when it is not in the environment.
inline bool V2Switch(const char* name, bool unset) {
    return bb_env(name) == nullptr ? unset : bb_env_on(name) != 0;
}
inline bool V2DeferLaneSelect() {
    return V2Switch("BB_V2_DEFER_LANE_SELECT", true);
}
inline bool V2LaneRegions() {
    return V2Switch("BB_V2_LANE_REGIONS", true);
}
inline bool V2AccessWords() {
    return bb_env_on("BB_V2_ACCESS_WORDS") != 0;
}
inline bool V2ExportF16Direct() {
    return bb_env_on("BB_V2_EXPORT_F16_DIRECT") != 0;
}
inline bool ResolveShaderAlias(std::string_view, std::string_view, std::uint64_t&) {
    return false;
}

} // namespace Game
