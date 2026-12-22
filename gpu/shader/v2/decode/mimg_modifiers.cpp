// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/mimg_modifiers.h"

#include <string_view>

namespace GcnV2 {

u32 MimgModifiersOf(std::string_view name) noexcept {
    u32 flags = 0;
    const auto set = [&flags](MimgModifier modifier) {
        flags |= 1u << u32(modifier);
    };
    // Sampling: IMAGE_SAMPLE[_C][_D|_L|_B|_LZ|_CD][_CL][_O]; gathers the same without
    // derivatives. The names carry the modifiers.
    const bool sample = name.starts_with("IMAGE_SAMPLE");
    const bool gather = name.starts_with("IMAGE_GATHER4");
    if (!sample && !gather) {
        return flags;
    }
    std::string_view rest = name.substr(sample ? 12 : 13);
    if (gather && rest.starts_with("_H")) {
        return flags; // IMAGE_GATHER4H: not a sampling form with modifiers
    }
    const auto take = [&rest](std::string_view part) {
        if (rest.starts_with(part) &&
            (rest.size() == part.size() || rest[part.size()] == '_')) {
            rest.remove_prefix(part.size());
            return true;
        }
        return false;
    };
    // _CD is a modifier of its own; the compare form (_C_CD*) carries both bits, so the
    // coarse check follows _C as well.
    if (take("_CD")) {
        set(MimgModifier::CoarseDerivative);
    } else if (take("_C")) {
        set(MimgModifier::Pcf);
        if (take("_CD")) {
            set(MimgModifier::CoarseDerivative);
        }
    }
    if (take("_D")) {
        set(MimgModifier::Derivative);
    } else if (take("_L")) {
        set(MimgModifier::Lod);
    } else if (take("_B")) {
        set(MimgModifier::LodBias);
    } else if (take("_LZ")) {
        set(MimgModifier::Level0);
    }
    if (take("_CL")) {
        set(MimgModifier::LodClamp);
    }
    if (take("_O")) {
        set(MimgModifier::Offset);
    }
    return rest.empty() ? flags : 0;
}

} // namespace GcnV2
