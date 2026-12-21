# GPU library: video core + shader recompiler + Gnm/VideoOut
# drivers, adapted to the native_probe runtime through shims in shim/.
cmake_minimum_required(VERSION 3.24)
project(dcgpu LANGUAGES C CXX)
option(DC_DIAGNOSTICS "Build capture, profiling and trace support" OFF)
set(DC_STREAMLINE_SDK "$ENV{DC_STREAMLINE_SDK}" CACHE PATH
    "Optional NVIDIA Streamline SDK for MFG Unlocker on RTX 20/30")
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
# Frame pointers keep the loader's thread dumps (watchdog, SIGUSR2 sampling) walkable.
add_compile_options(-fno-omit-frame-pointer)
# Apple's libc++ keeps std::jthread and std::stop_token behind this flag.
if (APPLE)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fexperimental-library>)
    # Room for package.sh to rewrite library names and rpaths.
    add_link_options(-fexperimental-library -Wl,-headerpad_max_install_names)
endif()

# link-time optimization (DC_LTO, default on) and profile-guided optimization
# (DC_PGO: off, generate = instrumented build writing into DC_PGO_DIR, use = build with that
# profile). Covers dcgpu and the static libraries linked into it. No -march: the same build
# runs on the Steam Deck.
option(DC_LTO "Link-time optimization of dcgpu" ON)
set(DC_PGO "off" CACHE STRING "Profile-guided optimization: off, generate, use")
set(DC_PGO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../pgo" CACHE PATH "Profile directory")
if (DC_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT dc_ipo_ok OUTPUT dc_ipo_error)
    if (dc_ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(WARNING "LTO unavailable: ${dc_ipo_error}")
    endif()
endif()
if (DC_PGO STREQUAL "generate")
    # Atomic counters: the GPU, recording, preparation and copy threads run the same code.
    add_compile_options(-fprofile-generate=${DC_PGO_DIR} -fprofile-update=atomic)
    add_link_options(-fprofile-generate=${DC_PGO_DIR})
    add_compile_definitions(DC_PGO_GENERATE)
elseif (DC_PGO STREQUAL "use" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Clang: code without recorded counts is optimized normally, and functions changed since the profile
    # (or built differently for it, dcgpu_init) are compiled without it.
    add_compile_options(-fprofile-use=${DC_PGO_DIR} -Wno-profile-instr-missing
                        -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled
                        -Wno-error=backend-plugin)
elseif (DC_PGO STREQUAL "use")
    # GCC (Linux, .gcda files): partial training keeps unprofiled code optimized normally; counters from
    # concurrent threads can be slightly inconsistent (correction).
    add_compile_options(-fprofile-use=${DC_PGO_DIR} -fprofile-partial-training
                        -fprofile-correction -Wno-missing-profile -Wno-coverage-mismatch)
endif()

find_package(Vulkan REQUIRED)
find_package(fmt REQUIRED)
find_package(Boost REQUIRED)
# Windows: MSYS2 has no magic_enum/miniz packages; the submodules are used instead.
find_package(magic_enum QUIET)
if (NOT magic_enum_FOUND)
    add_library(magic_enum INTERFACE)
    add_library(magic_enum::magic_enum ALIAS magic_enum)
    target_include_directories(magic_enum INTERFACE third_party/magic_enum/include
                                                    third_party/magic_enum/include/magic_enum)
endif()
find_package(tsl-robin-map REQUIRED)
find_package(VulkanMemoryAllocator CONFIG QUIET)
if (NOT VulkanMemoryAllocator_FOUND)
    # MSYS2 ships the header (include/vma/vk_mem_alloc.h) without a CMake package.
    find_path(VMA_INCLUDE_DIR vk_mem_alloc.h PATH_SUFFIXES vma REQUIRED)
    add_library(VulkanMemoryAllocator INTERFACE)
    add_library(GPUOpen::VulkanMemoryAllocator ALIAS VulkanMemoryAllocator)
    target_include_directories(VulkanMemoryAllocator INTERFACE ${VMA_INCLUDE_DIR})
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(XXHASH REQUIRED IMPORTED_TARGET libxxhash)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
if (NOT WIN32 AND NOT APPLE)
    pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
endif()
find_package(miniz QUIET)
if (NOT miniz_FOUND)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    add_subdirectory(third_party/miniz EXCLUDE_FROM_ALL)
    unset(CMAKE_POLICY_VERSION_MINIMUM)
    add_library(miniz::miniz ALIAS miniz)
endif()
find_package(Zydis REQUIRED)
find_program(GLSLANG_COMPILER NAMES glslang glslangValidator REQUIRED)

set(SIRIT_USE_SYSTEM_SPIRV_HEADERS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/sirit EXCLUDE_FROM_ALL)

# FSR 3.1 temporal upscaling / frame generation, native Vulkan (MIT, FireBurn/FSR-Vulkan).
set(FFX_VK_PORTABLE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FFX_VK_PORTABLE_BUILD_PROBE OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/fsr-vulkan EXCLUDE_FROM_ALL)

# Host shaders -> headers (same scheme as the original host_shaders/CMakeLists.txt).
set(SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/renderer/video_core/host_shaders)
set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/video_core/host_shaders)
# A fingerprint of the sources that decide what the shader cache holds: a cache another build wrote
# is rebuilt, never loaded. Line ends do not count, so a CRLF checkout gives the same value.
file(GLOB_RECURSE SHADER_BUILD_SOURCES CONFIGURE_DEPENDS
    renderer/shader_recompiler/*
    renderer/video_core/amdgpu/regs*.h renderer/video_core/amdgpu/pixel_format.h
    renderer/video_core/amdgpu/resource.h
    renderer/video_core/renderer_vulkan/vk_pipeline_serialization.*
    renderer/common/serdes.h)
list(SORT SHADER_BUILD_SOURCES)
set(SHADER_BUILD_HASHES "")
foreach(source IN LISTS SHADER_BUILD_SOURCES)
    file(READ "${source}" content)
    string(REPLACE "\r" "" content "${content}")
    file(RELATIVE_PATH name "${CMAKE_CURRENT_SOURCE_DIR}" "${source}")
    string(SHA256 hash "${name}\n${content}")
    string(APPEND SHADER_BUILD_HASHES "${hash}\n")
endforeach()
string(SHA256 SHADER_BUILD "${SHADER_BUILD_HASHES}")
string(SUBSTRING "${SHADER_BUILD}" 0 16 SHADER_BUILD)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${SHADER_BUILD_SOURCES})
file(CONFIGURE OUTPUT "${SHADER_INCLUDE}/video_core/shader_build.h"
    CONTENT "#pragma once\n#define DC_SHADER_BUILD \"@SHADER_BUILD@\"\n" @ONLY)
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
add_host_shader(ms_depth_to_color.frag ms_depth_to_color_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_msaa_frag SRC_MSAA=1)
add_host_shader(fault_buffer_process.comp fault_buffer_process_comp)
add_host_shader(fs_tri.vert fs_tri_vert)
add_host_shader(fsr.comp fsr_easu_comp SAMPLE_EASU=1)
add_host_shader(fsr.comp fsr_rcas_comp SAMPLE_RCAS=1)
# Frame generation (vk_frame_generation.cpp): its depth input and the UI over generated frames.
add_host_shader(frame_gen_inputs.comp frame_gen_inputs_comp)
add_host_shader(frame_gen_ui.comp frame_gen_ui_comp)
add_host_shader(frame_gen_flow_down.comp frame_gen_flow_down_comp)
add_host_shader(frame_gen_obj_cost.comp frame_gen_obj_cost_comp)
add_host_shader(frame_gen_flow_final.comp frame_gen_flow_final_comp)
add_host_shader(frame_gen_obj_pick.comp frame_gen_obj_pick_comp)
add_host_shader(post_process.frag post_process_frag)
add_host_shader(hdr_output.frag hdr_output_frag)
add_host_shader(hdr_exposure.comp hdr_exposure_comp)
add_host_shader(camera_motion.comp camera_motion_comp)
add_host_shader(drive_motion.comp drive_motion_comp)
add_host_shader(dc_motion.comp dc_motion_comp)
add_host_shader(drive_aa_copy.comp drive_aa_copy_comp)
# VR (vr.cpp): the game's picture for the headset.
add_host_shader(vr_copy.comp vr_copy_comp)
add_host_shader(vr_hud.comp vr_hud_comp)
add_host_shader(vr_window.comp vr_window_comp)
add_host_shader(vr_reproject.comp vr_reproject_comp)
add_host_shader(vr_resample.comp vr_resample_comp)
add_host_shader(vr_smaa.comp vr_smaa_edges_comp SMAA_PASS=0)
add_host_shader(vr_smaa.comp vr_smaa_weights_comp SMAA_PASS=1)
add_host_shader(vr_smaa.comp vr_smaa_blend_comp SMAA_PASS=2)
add_host_shader(vr_glow.comp vr_glow_comp)
add_host_shader(taa_sharpen.comp drive_aa_sharpen_comp HALF_INPUT=1)
add_host_shader(taa_sharpen.comp drive_aa_sharpen_hdr11_comp HALF_INPUT=1 HDR11_OUTPUT=1)
add_host_shader(upscale_merge.comp upscale_merge_comp)
add_host_shader(upscale_reactive.comp upscale_reactive_comp)
add_host_shader(neural_prepare.comp neural_prepare_comp)
add_host_shader(neural_resolve.comp neural_resolve_comp)
add_host_shader(neural_ui.comp neural_ui_comp)
add_host_shader(taa.comp taa_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_comp)
add_host_shader(taa_sharpen.comp taa_sharpen_ldr_comp LDR_OUTPUT=1)
add_host_shader(buffer_multi_copy.comp buffer_multi_copy_comp)
add_host_shader(depth_resample.frag depth_resample_frag)
add_host_shader(depth_resample.frag depth_stencil_resample_frag HAS_STENCIL=1)
add_host_shader(depth_resample.frag depth_stencil_bits_frag STENCIL_BITS=1)
add_host_shader(camera_motion.comp camera_motion_debug_comp DEBUG_OVERLAY=1)
add_host_shader(cube_lod_check.comp cube_lod_check_comp)
add_host_shader(cube_lod_check.comp cube_lod_check_cube_comp CUBE=1)
foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS})

file(GLOB_RECURSE VIDEO_CORE CONFIGURE_DEPENDS renderer/video_core/*.cpp)
file(GLOB_RECURSE RECOMPILER CONFIGURE_DEPENDS renderer/shader_recompiler/*.cpp)
list(FILTER VIDEO_CORE EXCLUDE REGEX "renderdoc\\.cpp$")
set(COMMON
    renderer/common/decoder.cpp renderer/common/error.cpp
    renderer/common/io_file.cpp renderer/common/native_clock.cpp renderer/common/number_utils.cpp
    renderer/common/path_util.cpp renderer/common/rdtsc.cpp renderer/common/spin_lock.cpp renderer/common/recursive_lock.cpp
    renderer/common/string_util.cpp renderer/common/thread.cpp renderer/common/signal_context.cpp
    shim/common/logging/log.cpp)
file(GLOB AVPLAYER CONFIGURE_DEPENDS renderer/core/libraries/avplayer/*.cpp)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
file(GLOB SHIM_SOURCES CONFIGURE_DEPENDS shim/*.cpp shim/*/*.cpp)
# Windows: a DLL cannot leave the runtime_* symbols for DriveClubGame.exe to resolve, so the
# library is static there and linked into the executable.
if (WIN32)
    set(DCGPU_KIND STATIC)
else()
    set(DCGPU_KIND SHARED)
endif()
add_library(dcgpu ${DCGPU_KIND} ${VIDEO_CORE} ${RECOMPILER} ${COMMON} ${SHIM_SOURCES}
    renderer/core/libraries/gnmdriver/gnmdriver.cpp
    renderer/core/libraries/videoout/driver.cpp renderer/core/libraries/videoout/video_out.cpp
    renderer/core/libraries/kernel/equeue.cpp ${AVPLAYER}
    renderer/core/libraries/videodec/video_utils.cpp
    renderer/core/libraries/videodec/videodec.cpp renderer/core/libraries/videodec/videodec_impl.cpp)
add_dependencies(dcgpu host_shaders)
# PS4 network and PSN libraries with the online client, for private game servers.
# Protobuf: prefer upstream's CMake package; distributions that only ship module-mode files
# (Ubuntu 24.04's libprotobuf-dev 3.21 has no protobuf-config.cmake) use FindProtobuf instead.
find_package(Protobuf CONFIG QUIET)
if (NOT Protobuf_FOUND)
    find_package(Protobuf REQUIRED)
    if (NOT TARGET protobuf::libprotobuf)
        list(GET Protobuf_LIBRARIES 0 DCPROTOBUF_LIBRARY)
        add_library(protobuf::libprotobuf UNKNOWN IMPORTED)
        set_target_properties(protobuf::libprotobuf PROPERTIES
            IMPORTED_LOCATION "${DCPROTOBUF_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${Protobuf_INCLUDE_DIRS}")
    endif()
    if (NOT TARGET protobuf::protoc)
        add_executable(protobuf::protoc IMPORTED)
        set_target_properties(protobuf::protoc PROPERTIES
            IMPORTED_LOCATION "${Protobuf_PROTOC_EXECUTABLE}")
    endif()
endif()
set(SHADNET_PROTO_OUT "${CMAKE_CURRENT_BINARY_DIR}/shadnet_proto_gen")
file(MAKE_DIRECTORY "${SHADNET_PROTO_OUT}")
add_custom_command(
    OUTPUT "${SHADNET_PROTO_OUT}/shadnet.pb.cc" "${SHADNET_PROTO_OUT}/shadnet.pb.h"
    COMMAND protobuf::protoc "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/renderer/shadnet"
            "--cpp_out=${SHADNET_PROTO_OUT}" "${CMAKE_CURRENT_SOURCE_DIR}/renderer/shadnet/shadnet.proto"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/renderer/shadnet/shadnet.proto")
file(GLOB_RECURSE DCNET_SOURCES CONFIGURE_DEPENDS renderer/core/libraries/network/*.cpp
    renderer/core/libraries/np/*.cpp renderer/shadnet/*.cpp)
# Trophies and the system dialogs stay in the C runtime; their original versions need the
# emulator's UI layers.
list(FILTER DCNET_SOURCES EXCLUDE REGEX
    "np_trophy|trophy_ui|np_sns_facebook_dialog|np_profile_dialog/|np_commerce/")
find_package(nlohmann_json CONFIG REQUIRED)
add_library(dcnet STATIC ${DCNET_SOURCES} "${SHADNET_PROTO_OUT}/shadnet.pb.cc" dcnet/dcnet_glue.cpp)
target_include_directories(dcnet PRIVATE shim renderer renderer/shadnet "${SHADNET_PROTO_OUT}"
    third_party/imgui third_party/httplib)
target_link_libraries(dcnet PRIVATE nlohmann_json::nlohmann_json)
# HTTPS (the community game server only speaks TLS) and gzip replies in cpp-httplib.
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
target_compile_definitions(dcnet PRIVATE CPPHTTPLIB_OPENSSL_SUPPORT CPPHTTPLIB_ZLIB_SUPPORT)
target_link_libraries(dcnet PRIVATE OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB)
# libScePngDec (dcnet/png_dec.cpp): the game decodes downloaded pictures (avatars) with it.
find_package(PNG REQUIRED)
target_sources(dcnet PRIVATE dcnet/png_dec.cpp renderer/core/libraries/libpng/pngenc.cpp)
target_link_libraries(dcnet PRIVATE PNG::PNG)
if (WIN32)
    target_sources(dcnet PRIVATE third_party/wepoll/wepoll.c)
    target_include_directories(dcnet PRIVATE third_party/wepoll)
elseif (APPLE)
    # epoll over kqueue, as on the other hosts (packaging/macos/fetch-deps.sh).
    find_package(epoll-shim REQUIRED)
    target_link_libraries(dcnet PRIVATE epoll-shim::epoll-shim)
    target_compile_options(dcnet PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-include ${CMAKE_CURRENT_SOURCE_DIR}/shim/dc_macos_compat.h>)
endif()
# UPnP port mapping (net_upnp.h). Windows links the static MSYS2 package; Linux the shared one.
find_path(MINIUPNPC_INCLUDE miniupnpc.h PATH_SUFFIXES miniupnpc REQUIRED)
find_library(MINIUPNPC_LIBRARY NAMES libminiupnpc.a miniupnpc REQUIRED)
target_include_directories(dcnet PRIVATE "${MINIUPNPC_INCLUDE}")
if (WIN32)
    target_compile_definitions(dcnet PRIVATE MINIUPNP_STATICLIB)
endif()
target_link_libraries(dcnet PRIVATE "${MINIUPNPC_LIBRARY}")
target_compile_definitions(dcnet PRIVATE BOOST_ASIO_STANDALONE NDEBUG DC_DIAGNOSTICS=$<BOOL:${DC_DIAGNOSTICS}>)
target_compile_options(dcnet PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
target_link_libraries(dcnet PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    protobuf::libprotobuf)
if (WIN32)
    target_compile_definitions(dcnet PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(dcnet PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-include ${CMAKE_CURRENT_SOURCE_DIR}/shim/dc_win_compat.h>)
    target_link_libraries(dcnet PUBLIC ws2_32 iphlpapi bcrypt crypt32)
endif()
target_link_libraries(dcgpu PUBLIC dcnet)
# In-game settings menu: Dear ImGui (third_party/imgui, MIT) with its Vulkan backend, and an
# embedded Cyrillic font (third_party/fonts).
target_sources(dcgpu PRIVATE third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(dcgpu PRIVATE third_party/imgui third_party/imgui/backends)
# VR (vr.cpp): the OpenXR headers (Apache-2.0 OR MIT); the loader is a DLL found at run time.
target_include_directories(dcgpu PRIVATE third_party/openxr/include)
target_compile_definitions(dcgpu PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES
    DC_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf"
    DC_EXIT_BODY_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../launcher/assets/fonts/001futura-webfont.ttf"
    DC_EXIT_HEADING_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../launcher/assets/fonts/004russian-webfont.ttf")
set_source_files_properties(shim/overlay.cpp PROPERTIES
    OBJECT_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts/DejaVuSans.ttf)
target_include_directories(dcgpu PRIVATE shim renderer ${SHADER_INCLUDE} third_party/gcn/include third_party/half/include third_party/ffx-api)
target_compile_definitions(dcgpu PRIVATE BOOST_ASIO_STANDALONE NDEBUG)
target_compile_definitions(dcgpu PRIVATE DC_DIAGNOSTICS=$<BOOL:${DC_DIAGNOSTICS}>)
target_compile_options(dcgpu PRIVATE -Wno-deprecated-declarations -Wno-missing-field-initializers)
# Runtime symbols (runtime_memory_*, runtime_process_*) resolve against DriveClubGame.
if (NOT WIN32 AND NOT APPLE) # macOS: -undefined dynamic_lookup, below
    target_link_options(dcgpu PRIVATE -Wl,--allow-shlib-undefined)
endif()
target_link_libraries(dcgpu PRIVATE ffx-vulkan::portable ffx-vulkan::fsr4-v07-vulkan
    ffx-vulkan::fsr3-vk-framegeneration-3.1.6)
target_link_libraries(dcgpu PUBLIC Vulkan::Headers fmt::fmt Boost::headers magic_enum::magic_enum
    tsl::robin_map GPUOpen::VulkanMemoryAllocator PkgConfig::XXHASH PkgConfig::SDL3 PkgConfig::FFMPEG miniz::miniz Zydis::Zydis sirit)
if (WIN32)
    # Guest code is entered with the System V ABI; NOMINMAX/WIN32_LEAN_AND_MEAN keep
    # <windows.h> out of the way of std::min/max and the Vulkan/SDL headers.
    target_compile_definitions(dcgpu PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(dcgpu PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/shim/dc_win_compat.h)
    target_link_libraries(dcgpu PUBLIC Vulkan::Vulkan ws2_32 bcrypt ntdll synchronization winmm)
    if (DC_STREAMLINE_SDK)
        if (NOT EXISTS "${DC_STREAMLINE_SDK}/include/sl_dlss_g.h")
            message(FATAL_ERROR "DC_STREAMLINE_SDK must point to an unpacked NVIDIA Streamline SDK")
        endif()
        # The Streamline 2.14.16 PCL header needs its C++20 compatibility path.
        set_source_files_properties(renderer/video_core/renderer_vulkan/vk_streamline_fg.cpp
            PROPERTIES INCLUDE_DIRECTORIES "${DC_STREAMLINE_SDK}/include"
                       COMPILE_DEFINITIONS DC_STREAMLINE_FG
                       COMPILE_OPTIONS -std=gnu++20)
    endif()
elseif (APPLE)
    target_compile_options(dcgpu PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-include ${CMAKE_CURRENT_SOURCE_DIR}/shim/dc_macos_compat.h>)
    # macOS: the Khronos loader over MoltenVK. The runtime's exports (runtime_*) are resolved
    # from the executable at load time, as an ELF shared library does on Linux.
    target_link_libraries(dcgpu PUBLIC Vulkan::Vulkan)
    target_link_options(dcgpu PRIVATE -undefined dynamic_lookup)
else()
    # The Vulkan loader is the host's; recording it as a dependency keeps libdcgpu loadable
    # when the executable is linked with --as-needed.
    target_link_libraries(dcgpu PUBLIC PkgConfig::X11 Vulkan::Vulkan)
endif()

# The SRT walker's x86-64 code generator (Xbyak, vendored). Other hosts (aarch64) interpret the walker
# instead (shader_recompiler/ir/passes/flatten_extended_userdata_pass.cpp).
if (WIN32 OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" OR CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
    target_include_directories(dcgpu PRIVATE third_party/xbyak)
endif()

# Windows: dcgpu is a static library there, so the loader and the HLE runtime are
# linked here, where CMake knows its dependencies (build.sh builds them with ninja).
if (WIN32)
    enable_language(RC)
    file(GLOB DC_RUNTIME CONFIGURE_DEPENDS ../src/runtime*.c)
    file(GLOB DC_ATRAC9 CONFIGURE_DEPENDS ../third_party/LibAtrac9/C/src/*.c)
    add_library(atrac9 STATIC ${DC_ATRAC9})
    target_compile_options(atrac9 PRIVATE -w -O3 -fno-math-errno -fno-trapping-math)
    set_target_properties(atrac9 PROPERTIES C_STANDARD 99)
    add_executable(DriveClubGame ../src/probe.c ${DC_RUNTIME} ../src/compat_win.c ../src/vulkan_smoke.c
        ../packaging/windows/DriveClubGame.rc)
    set_target_properties(DriveClubGame PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
    target_compile_definitions(DriveClubGame PRIVATE DC_DIAGNOSTICS=$<BOOL:${DC_DIAGNOSTICS}>)
    target_compile_options(DriveClubGame PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror>)
    target_include_directories(DriveClubGame PRIVATE .. ../src)
    target_link_libraries(DriveClubGame PRIVATE dcgpu atrac9 onecore bcrypt ws2_32 -pthread)
    # The PS4 range (64 GiB - 1 TiB) must stay free: no high-entropy ASLR for heaps and stacks.
    # The guest main thread runs on the process stack: 16 MiB, committed (no stack probes).
    target_link_options(DriveClubGame PRIVATE -Wl,--disable-high-entropy-va "SHELL:-Xlinker --stack -Xlinker 16777216,16777216")
endif()

option(DC_BUILD_DIAGNOSTIC_TESTS "Build the diagnostics gate regression test" OFF)
if (DC_BUILD_DIAGNOSTIC_TESTS)
    add_executable(dc_diagnostics_gate_test ../tools/diagnostics_gate_test.cpp
        renderer/video_core/renderer_vulkan/vk_frame_capture.cpp)
    target_include_directories(dc_diagnostics_gate_test PRIVATE shim renderer)
    target_compile_options(dc_diagnostics_gate_test PRIVATE -UNDEBUG)
    target_compile_definitions(dc_diagnostics_gate_test PRIVATE DC_DIAGNOSTICS=$<BOOL:${DC_DIAGNOSTICS}>)
    target_link_libraries(dc_diagnostics_gate_test PRIVATE Vulkan::Headers fmt::fmt)
    add_executable(dc_quarantine_test ../tools/quarantine_test.cpp)
    target_compile_options(dc_quarantine_test PRIVATE -UNDEBUG)
    target_compile_definitions(dc_quarantine_test PRIVATE DC_DIAGNOSTICS=$<BOOL:${DC_DIAGNOSTICS}>)
endif()
