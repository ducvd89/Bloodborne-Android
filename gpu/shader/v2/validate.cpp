// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/validate.h"

#include <vector>

#ifdef BB_HAVE_SPIRV_TOOLS
#include <spirv-tools/libspirv.h>
#endif

namespace GcnV2 {

bool ValidateModule(std::span<const u32> words, std::string& message) {
#ifdef BB_HAVE_SPIRV_TOOLS
    spv_context context = spvContextCreate(SPV_ENV_VULKAN_1_1);
    if (context == nullptr) {
        message = "spvContextCreate failed";
        return false;
    }
    spv_diagnostic diagnostic = nullptr;
    spv_const_binary_t binary{words.data(), words.size()};
    const spv_result_t result = spvValidate(context, &binary, &diagnostic);
    if (result != SPV_SUCCESS) {
        message = diagnostic != nullptr && diagnostic->error != nullptr ? diagnostic->error
                                                                        : "validation failed";
    }
    if (diagnostic != nullptr) {
        spvDiagnosticDestroy(diagnostic);
    }
    spvContextDestroy(context);
    return result == SPV_SUCCESS;
#else
    (void)words;
    message = "SPIRV-Tools is not linked";
    return false;
#endif
}

} // namespace GcnV2
