# Shader translator v2 (GCN -> SPIR-V), upstream bbport's own: v2/ and abi_v2/ are copies of
# upstream (commit 25759ba), to be updated by copying again. v2_compat/ maps the names and headers
# they expect onto this tree's (AmdGpu types, recompiler headers).
file(GLOB_RECURSE SHADER_V2_SOURCES CONFIGURE_DEPENDS v2/*.cpp)
add_library(bbshaderv2 STATIC ${SHADER_V2_SOURCES})
target_include_directories(bbshaderv2 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/.. ${CMAKE_CURRENT_SOURCE_DIR}/v2_compat)
target_include_directories(bbshaderv2 PRIVATE ../shim ../shadps4)
target_compile_definitions(bbshaderv2 PRIVATE NDEBUG)
# As bbgpu, which it is linked into.
target_compile_options(bbshaderv2 PRIVATE -ftls-model=initial-exec)
target_link_libraries(bbshaderv2 PUBLIC sirit fmt::fmt Boost::headers magic_enum::magic_enum)

# The SPIR-V validator, where the target has it (the Android prefix does not: the shadow mode then
# counts modules as unchecked; the host tests validate).
pkg_check_modules(SPIRV_TOOLS IMPORTED_TARGET SPIRV-Tools)
if (SPIRV_TOOLS_FOUND)
    target_link_libraries(bbshaderv2 PUBLIC PkgConfig::SPIRV_TOOLS)
    target_compile_definitions(bbshaderv2 PUBLIC BB_HAVE_SPIRV_TOOLS=1)
else()
    message(STATUS "Shader translator v2 validation: off (SPIRV-Tools missing)")
endif()
