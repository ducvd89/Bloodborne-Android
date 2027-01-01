# bbport GPU library: shadPS4 video core + shader recompiler + Gnm/VideoOut
# drivers, adapted to the native_probe runtime through shims in shim/.
cmake_minimum_required(VERSION 3.24)
project(bbgpu LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
# Frame pointers keep the loader's thread dumps (watchdog, SIGUSR2 sampling) walkable.
add_compile_options(-fno-omit-frame-pointer)

# bbport: link-time optimization (BB_LTO, default on) and profile-guided optimization
# (BB_PGO: off, generate = instrumented build writing into BB_PGO_DIR, use = build with that
# profile). Covers bbgpu and the static libraries linked into it. No -march: the same build
# runs on the Steam Deck.
option(BB_LTO "Link-time optimization of bbgpu" ON)
set(BB_PGO "off" CACHE STRING "Profile-guided optimization: off, generate, use")
set(BB_PGO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pgo" CACHE PATH "Profile directory")
if (BB_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT bb_ipo_ok OUTPUT bb_ipo_error)
    if (bb_ipo_ok)
        # bbport: ThinLTO with clang (the NDK): full LTO of the GPU library needs minutes and
        # gigabytes at the link; ThinLTO links in parallel with most of the gain.
        if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            set(CMAKE_C_COMPILE_OPTIONS_IPO -flto=thin)
            set(CMAKE_CXX_COMPILE_OPTIONS_IPO -flto=thin)
            set(CMAKE_C_LINK_OPTIONS_IPO -flto=thin)
            set(CMAKE_CXX_LINK_OPTIONS_IPO -flto=thin)
        endif()
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(WARNING "LTO unavailable: ${bb_ipo_error}")
    endif()
endif()
if (BB_PGO STREQUAL "generate")
    # Atomic counters: the GPU, recording, preparation and copy threads run the same code.
    add_compile_options(-fprofile-generate=${BB_PGO_DIR} -fprofile-update=atomic)
    add_link_options(-fprofile-generate=${BB_PGO_DIR})
    add_compile_definitions(BB_PGO_GENERATE)
elseif (BB_PGO STREQUAL "use")
    # Partial training keeps unprofiled code optimized normally; counters from concurrent
    # threads can be slightly inconsistent (correction). Functions changed since the profile
    # (or built differently for it, bbgpu_init) are compiled without it.
    add_compile_options(-fprofile-use=${BB_PGO_DIR} -fprofile-partial-training
                        -fprofile-correction -Wno-missing-profile -Wno-coverage-mismatch)
endif()

if (ANDROID)
    # Bionic: no libvulkan is linked (bbport vk_driver_loader dlopens the driver); only the headers
    # are needed. The NDK's are too old for vulkan-hpp (1.3.275, no .hpp), so the Vulkan-Headers
    # from tools/android/build_bionic_deps.sh come first; Vulkan::Vulkan is just those headers.
    find_package(VulkanHeaders CONFIG REQUIRED)
    add_library(Vulkan::Vulkan INTERFACE IMPORTED)
    target_link_libraries(Vulkan::Vulkan INTERFACE Vulkan::Headers)
else()
    find_package(Vulkan REQUIRED)
endif()
find_package(fmt REQUIRED)
find_package(Boost REQUIRED)
find_package(magic_enum REQUIRED)
find_package(tsl-robin-map REQUIRED)
find_package(VulkanMemoryAllocator CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
if (ANDROID)
    # Bionic: libbbgpu uses neither SDL (no window: frames go to the app through the AHB swapchain,
    # shim/bb_present_client.cpp; input and audio are the runtime's) nor X11.
    add_library(bb_sdl3 INTERFACE)
    add_library(PkgConfig::SDL3 ALIAS bb_sdl3)
    add_library(bb_no_x11 INTERFACE)
    add_library(PkgConfig::X11 ALIAS bb_no_x11)
else()
    pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
    pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
endif()
find_package(miniz REQUIRED)
find_package(Zydis REQUIRED)
find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/sirit EXCLUDE_FROM_ALL)
# bbport: shader translator v2 (gpu/shader, upstream's GCN -> SPIR-V), used only under BB_SHADER_V2.
add_subdirectory(shader)

# bbport: FSR 3.1 temporal upscaling / frame generation, native Vulkan (MIT, FireBurn/FSR-Vulkan).
set(FFX_VK_PORTABLE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FFX_VK_PORTABLE_BUILD_PROBE OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/fsr-vulkan EXCLUDE_FROM_ALL)

# Host shaders -> headers (same scheme as shadPS4's host_shaders/CMakeLists.txt).
set(SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/shadps4/video_core/host_shaders)
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/video_core/host_shaders)
set(SHADER_HEADERS "")
function(add_host_shader FILENAME SHADER_NAME)
    set(OUT ${SHADER_DIR}/${SHADER_NAME}.h)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(DEFINES ${ARGN})
    list(TRANSFORM DEFINES PREPEND "-D")
    add_custom_command(OUTPUT ${OUT}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3 -o ${OUT} --vn ${SYMBOL} ${DEFINES} ${SHADER_SRC}/${FILENAME}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${OUT}" -P ${SHADER_SRC}/AddShaderHeaderInclude.cmake
        DEPENDS ${SHADER_SRC}/${FILENAME} VERBATIM)
    set(SHADER_HEADERS ${SHADER_HEADERS} ${OUT} PARENT_SCOPE)
endfunction()
add_host_shader(color_to_ms_depth.frag color_to_ms_depth_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_msaa_frag SRC_MSAA=1)
add_host_shader(fault_buffer_process.comp fault_buffer_process_comp)
add_host_shader(fs_tri.vert fs_tri_vert)
add_host_shader(fsr.comp fsr_easu_comp SAMPLE_EASU=1)
add_host_shader(fsr.comp fsr_rcas_comp SAMPLE_RCAS=1)
add_host_shader(post_process.frag post_process_frag)
add_host_shader(camera_motion.comp camera_motion_comp)
add_host_shader(upscale_merge.comp upscale_merge_comp)
add_host_shader(upscale_reactive.comp upscale_reactive_comp)
add_host_shader(scene_moved.comp scene_moved_comp)
add_host_shader(taa.comp taa_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_ldr_comp LDR_OUTPUT=1)
add_host_shader(fsr4_color.comp fsr4_decode_comp)
add_host_shader(fsr4_color.comp fsr4_encode_comp ENCODE=1)
add_host_shader(fsr4_reactive.comp fsr4_reactive_comp)
add_host_shader(gsr2_convert.comp gsr2_convert_comp)
add_host_shader(gsr2_upscale.comp gsr2_upscale_comp)
add_host_shader(frame_gen.comp frame_gen_capture_comp CAPTURE=1)
add_host_shader(frame_gen.comp frame_gen_compose_comp)
add_host_shader(buffer_multi_copy.comp buffer_multi_copy_comp)
add_host_shader(occlusion_resolve.comp occlusion_resolve_comp)
add_host_shader(gpu_timestamp.comp gpu_timestamp_comp)
add_host_shader(indirect_guard.comp indirect_guard_comp)
add_host_shader(depth_resample.frag depth_resample_frag)
add_host_shader(depth_resample.frag depth_stencil_resample_frag HAS_STENCIL=1)
add_host_shader(depth_resample.frag depth_stencil_bits_frag STENCIL_BITS=1)
add_host_shader(camera_motion.comp camera_motion_debug_comp DEBUG_OVERLAY=1)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS})

file(GLOB_RECURSE VIDEO_CORE CONFIGURE_DEPENDS shadps4/video_core/*.cpp)
file(GLOB_RECURSE RECOMPILER CONFIGURE_DEPENDS shadps4/shader_recompiler/*.cpp)
list(FILTER VIDEO_CORE EXCLUDE REGEX "renderdoc\\.cpp$")
if (ANDROID)
    # FSR 4.1.1 (fsr411/) and FSR 4 are PC only: the Android menus offer FSR 3.1 and GSR 2 (vk_fsr4.cpp and
    # vk_dlss.cpp compile to stand-ins there).
    list(FILTER VIDEO_CORE EXCLUDE REGEX "renderer_vulkan/fsr411/")
endif()
set(COMMON
    shadps4/common/decoder.cpp shadps4/common/error.cpp
    shadps4/common/io_file.cpp shadps4/common/native_clock.cpp shadps4/common/number_utils.cpp
    shadps4/common/path_util.cpp shadps4/common/rdtsc.cpp shadps4/common/spin_lock.cpp shadps4/common/recursive_lock.cpp
    shadps4/common/string_util.cpp shadps4/common/thread.cpp shadps4/common/signal_context.cpp
    shim/common/logging/log.cpp)
file(GLOB AVPLAYER CONFIGURE_DEPENDS shadps4/core/libraries/avplayer/*.cpp)
if (ANDROID)
    set(PKG_CONFIG_ARGN --static) # static FFmpeg: its private libraries (-lm, ...) too
endif()
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
unset(PKG_CONFIG_ARGN)
file(GLOB SHIM_SOURCES CONFIGURE_DEPENDS shim/*.cpp shim/*/*.cpp)
if (NOT ANDROID)
    # Bionic only: the glibc build links libvulkan, direct vk* calls resolve there.
    list(FILTER SHIM_SOURCES EXCLUDE REGEX "vk_forwarders\\.cpp$")
endif()
# The layer's own modules (independent of the shadPS4 code): layer/.
file(GLOB LAYER_SOURCES CONFIGURE_DEPENDS layer/*.cpp)
# Game profiles (what the translator knows about one game, out of its core): games/.
file(GLOB GAME_SOURCES CONFIGURE_DEPENDS games/*.cpp)
# The translator's own command processor (docs/TRANSLATOR_ARCHITECTURE.ru.md, step 2): cp/.
file(GLOB CP_SOURCES CONFIGURE_DEPENDS cp/*.cpp)
add_library(bbgpu SHARED ${VIDEO_CORE} ${RECOMPILER} ${COMMON} ${SHIM_SOURCES} ${LAYER_SOURCES} ${GAME_SOURCES} ${CP_SOURCES}
    shadps4/core/libraries/gnmdriver/gnmdriver.cpp
    shadps4/core/libraries/videoout/driver.cpp shadps4/core/libraries/videoout/video_out.cpp
    shadps4/core/libraries/kernel/equeue.cpp ${AVPLAYER}
    shadps4/core/libraries/videodec/video_utils.cpp)
add_dependencies(bbgpu host_shaders)
# In-game settings menu: Dear ImGui (third_party/imgui, MIT) with its Vulkan backend, and an
# embedded Cyrillic font (third_party/fonts).
target_sources(bbgpu PRIVATE third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(bbgpu PRIVATE third_party/imgui third_party/imgui/backends)
# Dear ImGui stays private to libbbgpu.so. The library is linked into bb-probe, so its exports are
# in the global symbol scope; a Vulkan layer carrying its own Dear ImGui without -Bsymbolic
# (vkShade 0.1) had its ImGui_ImplVulkan_Init bound to this copy, which called the Vulkan loader
# with the layer's down-chain physical device handle ("Invalid physicalDevice", abort).
set_source_files_properties(third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_compile_definitions(bbgpu PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    BB_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf")
set_source_files_properties(shim/bbport_overlay.cpp PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf")
target_include_directories(bbgpu PRIVATE shim layer games cp shadps4 ${SHADER_INCLUDE} third_party/gcn/include third_party/half/include)
target_compile_definitions(bbgpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_options(bbgpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
# Loaded with bb-probe at startup (DT_NEEDED, never dlopen): thread_local access without a
# TLS descriptor call (_dl_tlsdesc_return was ~2% of the draw recording thread).
target_compile_options(bbgpu PRIVATE -ftls-model=initial-exec)
if (ANDROID)
    # Direct vk* calls of third-party C code (FidelityFX, FSR 4) go to the dispatcher
    # (shim/vk_forwarders.cpp, generated by tools/android/gen_vk_forwarders.py; the check script lists
    # any that are missing).
    # The AHB swapchain: AHardwareBuffer_* (libnativewindow), the Vulkan Android platform types, the
    # shared wire format with the app (tools/android/present). Every vulkan.hpp user must see the same
    # platform defines (the dispatcher's layout depends on them).
    target_compile_definitions(bbgpu PRIVATE VK_USE_PLATFORM_ANDROID_KHR)
    target_include_directories(bbgpu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../tools/android/present)
    # Lossless Scaling frame generation: the C API of libbloodframe.so (dlopen'ed only when it is on,
    # tools/android/build_bloodframe.sh); no link-time dependency.
    target_include_directories(bbgpu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../tools/android/lsfg)
    target_link_libraries(bbgpu PRIVATE nativewindow)
    # FFmpeg's arm64 assembly addresses its tables with adrp/add: its symbols must not be
    # preemptible inside the shared object.
    target_link_options(bbgpu PRIVATE
        -Wl,--exclude-libs,libavcodec.a:libavformat.a:libavutil.a:libswscale.a:libswresample.a
        # The runtime_* functions come from bb-probe (see below); the NDK's --no-undefined would
        # refuse them. tools/android/check_bionic_symbols.sh verifies every one is provided.
        -Wl,-z,undefs)
endif()
# Runtime symbols (runtime_memory_*, runtime_process_*) resolve against bb-probe.
target_link_options(bbgpu PRIVATE -Wl,--allow-shlib-undefined)
target_link_libraries(bbgpu PRIVATE ffx-vulkan::portable ffx-vulkan::fsr3-vk-framegeneration-3.1.6)
if (NOT ANDROID)
    target_link_libraries(bbgpu PRIVATE ffx-vulkan::fsr4-v07-vulkan) # FSR 4: PC only
endif()
target_link_libraries(bbgpu PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    tsl::robin_map GPUOpen::VulkanMemoryAllocator PkgConfig::XXHASH PkgConfig::SDL3 PkgConfig::X11 PkgConfig::FFMPEG miniz::miniz Zydis::Zydis sirit)
target_link_libraries(bbgpu PRIVATE bbshaderv2)

# Explicit test targets; neither launches the game nor needs a Vulkan device.
# Which cores each thread gets (shim/bbport_place.h).
add_executable(place-test EXCLUDE_FROM_ALL ../tests/test_place.cpp)
target_compile_options(place-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(place-test PRIVATE shim)
add_executable(motion-history-test EXCLUDE_FROM_ALL ../tests/test_motion_history.cpp)
target_compile_options(motion-history-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(motion-history-test PRIVATE ..)
add_executable(motion-shader-test EXCLUDE_FROM_ALL ../tests/test_motion_shaders.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(motion-shader-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(motion-shader-test PRIVATE bbgpu)
add_executable(ui-composition-test EXCLUDE_FROM_ALL ../tests/test_ui_composition.cpp)
target_compile_options(ui-composition-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(ui-composition-test PRIVATE ..)
add_executable(cp-decoder-test EXCLUDE_FROM_ALL ../tests/test_cp_decoder.cpp cp/cp_decoder.cpp)
target_compile_options(cp-decoder-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(cp-decoder-test PRIVATE cp)
# Pipeline-library precompilation policy (BB_SHADER_PRECOMPILE): no Vulkan device.
add_executable(gpl-precompile-test EXCLUDE_FROM_ALL ../tests/test_gpl_precompile.cpp
               shadps4/video_core/renderer_vulkan/vk_gpl_precompile.cpp)
target_compile_options(gpl-precompile-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(gpl-precompile-test PRIVATE shadps4)
# BB_CP_FASTPATH: the batched register walk against the regular one (tests/test_cp_fastpath.cpp).
add_executable(cp-fastpath-test EXCLUDE_FROM_ALL ../tests/test_cp_fastpath.cpp
    shadps4/video_core/amdgpu/cp_fastpath.cpp shadps4/video_core/amdgpu/regs.cpp)
target_compile_options(cp-fastpath-test PRIVATE -UNDEBUG)
target_include_directories(cp-fastpath-test PRIVATE shim shadps4 third_party/gcn/include)
target_link_libraries(cp-fastpath-test PRIVATE fmt::fmt Boost::headers)
# Register block sets, the block compare and the draw pipe's targeted wake against what they replace.
add_executable(cpu-paths-test EXCLUDE_FROM_ALL ../tests/test_cpu_paths.cpp)
target_compile_options(cpu-paths-test PRIVATE -UNDEBUG)
target_include_directories(cpu-paths-test PRIVATE shadps4)
# A compute queue's counter that went back: what counts as lost (tests/test_label_guard.cpp).
add_executable(label-guard-test EXCLUDE_FROM_ALL ../tests/test_label_guard.cpp)
target_include_directories(label-guard-test PRIVATE shim)
target_compile_options(label-guard-test PRIVATE -UNDEBUG)

# A refused GPU allocation: the retries and their timing (tests/test_vram_retry.cpp).
add_executable(vram-retry-test EXCLUDE_FROM_ALL ../tests/test_vram_retry.cpp)
target_compile_options(vram-retry-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(vram-retry-test PRIVATE shadps4)
add_executable(settings-test EXCLUDE_FROM_ALL ../tests/test_settings.cpp shim/bbport_settings.cpp)
target_compile_options(settings-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(settings-test PRIVATE .. shim)

add_executable(cloth-time-test EXCLUDE_FROM_ALL ../tests/test_cloth_time.cpp)
target_compile_options(cloth-time-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(cloth-time-test PRIVATE shim)

# The game-code hooks' trampoline, run on an x86-64 host against fake game functions (tests/test_guest_code_hooks.cpp).
# ninja -C out/gpu guest-code-hooks-test.
add_executable(guest-code-hooks-test EXCLUDE_FROM_ALL ../tests/test_guest_code_hooks.cpp shim/bbport_guest_code_hooks.cpp)
target_compile_options(guest-code-hooks-test PRIVATE -UNDEBUG -Wall -Wextra -Werror)
target_include_directories(guest-code-hooks-test PRIVATE ../src shim)
target_link_libraries(guest-code-hooks-test PRIVATE Zydis::Zydis)

add_executable(scene-resolution-test EXCLUDE_FROM_ALL ../tests/test_scene_resolution.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(scene-resolution-test PRIVATE shim shadps4 third_party/gcn/include)
# The test's Vulkan-Hpp inline methods have a different set of platform extensions
# from vk_platform.cpp. Keep them local and use an explicit dispatcher in the test.
target_compile_options(scene-resolution-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_scene_resolution.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(scene-resolution-test PRIVATE bbgpu)
add_executable(taa-shader-test EXCLUDE_FROM_ALL ../tests/test_taa_shader.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(taa-shader-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(taa-shader-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_taa_shader.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(taa-shader-test PRIVATE bbgpu)
add_dependencies(taa-shader-test host_shaders)

add_executable(camera-motion-test EXCLUDE_FROM_ALL ../tests/test_camera_motion.cpp ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(camera-motion-test PRIVATE shim shadps4 ${SHADER_INCLUDE} third_party/gcn/include)
target_compile_options(camera-motion-test PRIVATE -UNDEBUG -fPIC)
target_link_libraries(camera-motion-test PRIVATE bbgpu)
add_dependencies(camera-motion-test host_shaders)

add_executable(translation-memory-test EXCLUDE_FROM_ALL ../tests/test_translation_memory.cpp
    ../tests/test_gpu_runtime_stubs.cpp)
target_include_directories(translation-memory-test PRIVATE shim shadps4 third_party/gcn/include)
target_compile_options(translation-memory-test PRIVATE -UNDEBUG -fPIC)
set_source_files_properties(../tests/test_translation_memory.cpp PROPERTIES
    COMPILE_OPTIONS "-fvisibility=hidden;-fvisibility-inlines-hidden")
target_link_libraries(translation-memory-test PRIVATE bbgpu)

# bbport: FSR 4 benchmark outside the game (tools/fsr4_bench.cpp): ninja -C out/gpu fsr4-bench.
add_executable(upscaler-support-test EXCLUDE_FROM_ALL ../tests/test_upscaler_support.cpp
    shim/bbport_settings.cpp)
target_include_directories(upscaler-support-test PRIVATE shim)
target_compile_options(upscaler-support-test PRIVATE -UNDEBUG)

add_executable(fsr4-bench EXCLUDE_FROM_ALL tools/fsr4_bench.cpp
    shadps4/video_core/renderer_vulkan/fsr411/fsr411.cpp)
target_include_directories(fsr4-bench PRIVATE shadps4/video_core/renderer_vulkan/fsr411)
target_link_libraries(fsr4-bench PRIVATE ffx-vulkan::fsr4-v07-vulkan ffx-vulkan::fsr4-v07-assets Vulkan::Vulkan)


# bbport online module (gpu/bbnet20, libbbnet20.so): shadPS4's network and NP libraries with the shadNet
# client, and The Hunter's Dream backend. Built when its libraries are there; BB_NET=OFF leaves it out.
# Without it the port plays offline. On Android (tools/android/build_bionic_deps.sh) its dependencies
# (OpenSSL, protobuf, miniupnpc, zlib) are static libraries in the Bionic prefix; a protoc of the same
# protobuf version runs on the build host (BB_HOST_PROTOC). Off by default elsewhere: only the Android build
# loads it.
option(BB_NET "Build the online module (shadNet)" ${ANDROID})
if (BB_NET)
    if (ANDROID)
        set(OPENSSL_USE_STATIC_LIBS ON)
        set(ZLIB_USE_STATIC_LIBS ON)
        set(BB_HOST_PROTOC "" CACHE FILEPATH "protoc of the protobuf version in the Android prefix")
    endif()
    find_package(Protobuf CONFIG QUIET)
    find_package(nlohmann_json CONFIG QUIET)
    find_package(OpenSSL QUIET)
    find_package(ZLIB QUIET)
    find_path(MINIUPNPC_INCLUDE miniupnpc.h PATH_SUFFIXES miniupnpc)
    find_library(MINIUPNPC_LIBRARY NAMES miniupnpc)
    if (ANDROID AND BB_HOST_PROTOC AND NOT TARGET protobuf::protoc)
        add_executable(protobuf::protoc IMPORTED)
        set_target_properties(protobuf::protoc PROPERTIES IMPORTED_LOCATION "${BB_HOST_PROTOC}")
    endif()
    if (Protobuf_FOUND AND TARGET protobuf::protoc AND nlohmann_json_FOUND AND OpenSSL_FOUND AND ZLIB_FOUND AND
        MINIUPNPC_INCLUDE AND MINIUPNPC_LIBRARY)
        add_subdirectory(bbnet20)
        message(STATUS "Online module: on (libbbnet20.so)")
    else()
        set(missing "")
        foreach(dep Protobuf nlohmann_json OpenSSL ZLIB)
            if (NOT ${dep}_FOUND)
                list(APPEND missing ${dep})
            endif()
        endforeach()
        if (NOT TARGET protobuf::protoc)
            list(APPEND missing protoc)
        endif()
        if (NOT MINIUPNPC_INCLUDE OR NOT MINIUPNPC_LIBRARY)
            list(APPEND missing miniupnpc)
        endif()
        list(JOIN missing ", " missing)
        message(STATUS "Online module: off (missing: ${missing})")
    endif()
endif()
