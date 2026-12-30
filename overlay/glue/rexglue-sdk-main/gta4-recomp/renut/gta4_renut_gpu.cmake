# GTA IV (TU8) Renut renderer wiring for the lra18 tree.
# Based on Theft4-NX sync-clean tools/renut-gta4/renut_gpu.cmake (GPL-3.0), retargeted to
# this tree: thirdparty/renut, the Switch D3D hook addresses +0x714A0 (TU8), and lra18 SDK.

get_filename_component(GTA4_RENUT_DIR "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
get_filename_component(GTA4_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
set(GTA4_RENUT_ROOT "${GTA4_ROOT}/thirdparty/renut")
# Host tools built from source by scripts/setup.sh:
#   ${GTA4_HOST_TOOLS_DIR}/spirv-cross and ${GTA4_HOST_TOOLS_DIR}/uam.
# DXC comes from the pinned tools/XenosRecomp submodule.
set(GTA4_HOST_TOOLS_DIR "${GTA4_ROOT}/.host-tools" CACHE PATH
    "Directory holding the host spirv-cross and uam tools")
set(GTA4_RENUT_SWITCH_SHADERS_DIR "${GTA4_RENUT_DIR}/../renut_shaders" CACHE PATH
    "shader_cache_switch.cpp and deko3d_glsl_switch.cpp for GTA IV (Renut)")

if(NOT REXGLUE_PLATFORM_SWITCH)
    message(FATAL_ERROR "gta4_renut_gpu: Switch only in this tree")
endif()

set(RENUT_DXC_BIN_ROOT "${GTA4_ROOT}/tools/XenosRecomp/thirdparty/dxc-bin" CACHE PATH "" FORCE)
set(BANJO_RENUT_EARLY_ALPHA OFF CACHE BOOL "" FORCE)
set(BANJO_DEKO3D_HOST_SHADERS ON CACHE BOOL "" FORCE)
set(BANJO_DEKO3D_TOOLS_DIR "${GTA4_RENUT_DIR}/deko3d_tools")
set(BANJO_DEKO3D_SPIRV_CROSS "${GTA4_HOST_TOOLS_DIR}/spirv-cross" CACHE FILEPATH "" FORCE)
set(BANJO_DEKO3D_UAM "${GTA4_HOST_TOOLS_DIR}/uam" CACHE FILEPATH "" FORCE)
set(RENUT_DXC "${GTA4_HOST_TOOLS_DIR}/dxc" CACHE FILEPATH "" FORCE)
foreach(_gta4_tool BANJO_DEKO3D_SPIRV_CROSS BANJO_DEKO3D_UAM RENUT_DXC)
    if(NOT EXISTS "${${_gta4_tool}}")
        message(FATAL_ERROR "gta4_renut_gpu: missing ${${_gta4_tool}}; run scripts/setup.sh")
    endif()
endforeach()
set(THEFT4_RENUT_SHADER_CACHE_CPP "${GTA4_RENUT_SWITCH_SHADERS_DIR}/shader_cache_switch.cpp")
set(THEFT4_RENUT_GLSL_CPP "${GTA4_RENUT_SWITCH_SHADERS_DIR}/deko3d_glsl_switch.cpp")
foreach(_gta4_input THEFT4_RENUT_SHADER_CACHE_CPP THEFT4_RENUT_GLSL_CPP)
    if(NOT EXISTS "${${_gta4_input}}")
        message(FATAL_ERROR "gta4_renut_gpu: missing ${${_gta4_input}}: generate the Renut Switch shader cache first")
    endif()
endforeach()
set(RENUT_SHADER_DUMP_DIR "${GTA4_RENUT_SWITCH_SHADERS_DIR}")
set(RENUT_ASSETS_DIR "${GTA4_RENUT_SWITCH_SHADERS_DIR}")
function(banjo_renut_shader_cache_override TARGET)
    target_sources(${TARGET} PRIVATE "${THEFT4_RENUT_SHADER_CACHE_CPP}")
    set_source_files_properties("${THEFT4_RENUT_SHADER_CACHE_CPP}" PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
endfunction()

if(TARGET o1heap AND NOT TARGET rex::o1heap)
    add_library(rex::o1heap ALIAS o1heap)
endif()
if(NOT Python3_EXECUTABLE)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
endif()
if(NOT PYTHON_EXECUTABLE)
    set(PYTHON_EXECUTABLE "${Python3_EXECUTABLE}")
endif()

# Switch deko3d-only configuration for the vendored plume backend.
set(PLUME_PLATFORM_SWITCH ON CACHE BOOL "" FORCE)
set(PLUME_SWITCH_DEVKITPRO "${DEVKITPRO}" CACHE PATH "" FORCE)
set(PLUME_SWITCH_NO_NVK ON CACHE BOOL "" FORCE)
set(PLUME_DEKO3D ON CACHE BOOL "" FORCE)
set(PLUME_SWITCH_NVK_ROOT "${DEVKITPRO}/portlibs/switch" CACHE PATH "" FORCE)
set(PLUME_SWITCH_NVK_LIBRARY "${DEVKITPRO}/portlibs/switch/lib/libvulkan.a" CACHE FILEPATH "" FORCE)

include("${GTA4_RENUT_ROOT}/renut_engine/gpu/gpu.cmake")

function(gta4_renut_gpu TARGET GENERATED_DIR)
    set(engine "${GTA4_RENUT_ROOT}/renut_engine")
    add_library(gta4_renut_gpu OBJECT
        "${engine}/gpu/banjo_renut_select.cpp"
        "${engine}/gpu/banjo_renut_tuning.cpp"
        "${engine}/gpu/banjo_renut_checks.cpp"
        "${engine}/gpu/banjo_renut_record.cpp"
        "${engine}/display_sync.cpp"
        "${engine}/perf/frame_stats.cpp"
        "${engine}/sa2_compat/frame_latency.cpp"
        "${engine}/sa2_compat/sa2_compat.cpp"
        "${engine}/gpu/sa2_renut_pacing.cpp"
        "${GTA4_RENUT_DIR}/gta4_renut_compat.cpp"
        "${GTA4_RENUT_DIR}/gta4_live_agent.cpp")
    target_include_directories(gta4_renut_gpu PRIVATE
        "${GTA4_RENUT_ROOT}"
        "${GTA4_RENUT_DIR}"
        "${GTA4_RENUT_DIR}/compat"
        "${engine}/sa2_compat"
        "${GENERATED_DIR}"
        "${GTA4_ROOT}/glue/rexglue-sdk-main/src/core")
    if(DEFINED REXGLUE_ENTRYPOINT_INCLUDE_DIR)
        target_include_directories(gta4_renut_gpu PRIVATE "${REXGLUE_ENTRYPOINT_INCLUDE_DIR}")
    endif()
    target_link_libraries(gta4_renut_gpu PRIVATE rex::runtime)
    if(TARGET rexui)
        target_link_libraries(gta4_renut_gpu PRIVATE rexui)
    endif()
    target_sources(gta4_renut_gpu PRIVATE
        "${engine}/gpu/banjo_renut_deko3d.cpp"
        "${engine}/gpu/backend/lsfg_deko3d_bridge.cpp"
        "${THEFT4_RENUT_GLSL_CPP}")
    if(TARGET lsfg_deko3d)
        target_link_libraries(gta4_renut_gpu PRIVATE lsfg_deko3d)
    endif()
    set_source_files_properties("${THEFT4_RENUT_GLSL_CPP}" PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
    if(COMMAND rexglue_apply_target_settings)
        rexglue_apply_target_settings(gta4_renut_gpu)
    endif()
    renut_gpu_setup(gta4_renut_gpu)
    target_compile_definitions(gta4_renut_gpu PRIVATE
        SA2_RENUT_RENDERER=1 THEFT4_RENUT=1 THEFT4_RENUT_ENGINE=1)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(gta4_renut_gpu PRIVATE -ffp-contract=off -fno-strict-aliasing)
    endif()
    set_property(SOURCE "${engine}/gpu/banjo_renut_select.cpp" "${RENUT_GPU_DIR}/backend/backend.cpp"
                 TARGET_DIRECTORY gta4_renut_gpu APPEND PROPERTY COMPILE_DEFINITIONS SA2_SWITCH_NO_NVK=1)
    target_compile_options(gta4_renut_gpu PRIVATE -g1)
    target_compile_features(gta4_renut_gpu PRIVATE cxx_std_23)
    target_compile_definitions(gta4_renut_gpu PRIVATE REX_PLATFORM_SWITCH=1)
    target_link_libraries(${TARGET} PRIVATE gta4_renut_gpu)
    set_property(SOURCE "${GTA4_RENUT_DIR}/../src/gta4_app.cpp" APPEND PROPERTY INCLUDE_DIRECTORIES "${GTA4_RENUT_ROOT}")
endfunction()
