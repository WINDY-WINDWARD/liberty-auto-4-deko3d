cmake_minimum_required(VERSION 3.24)

add_library(gta4_deko3d_shaders STATIC
    deko3d_shader_translator.cpp
    deko3d_shader_translator.h
    spirv_rewrite.cpp
    spirv_rewrite.h
    deko3d_pipeline_cache.cpp
    deko3d_pipeline_cache.h
    deko3d_descriptor_binder.cpp
    deko3d_descriptor_binder.h
    # SMOL-V: the shader cache stores compressed SPIR-V (same decoder as the
    # Vulkan renderer).
    "${CMAKE_SOURCE_DIR}/tools/XenosRecomp/thirdparty/smol-v/source/smolv.cpp"
)

target_include_directories(gta4_deko3d_shaders PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
# shader_cache.h (the embedded SPIR-V cache) and smolv.h.
target_include_directories(gta4_deko3d_shaders PRIVATE
    "${CMAKE_SOURCE_DIR}/LibertyRecompLib/shader"
    "${CMAKE_SOURCE_DIR}/tools/XenosRecomp/thirdparty/smol-v/source"
)

target_compile_features(gta4_deko3d_shaders PUBLIC cxx_std_20)

# SPIRV-Cross: SPIR-V -> GLSL. Only the GLSL backend is needed (the DKSH
# compiler, uam, takes GLSL). The library lives in MoltenVK's submodule
# directory only because that is where the tree keeps its copy.
set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_CLI OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_MSL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_CPP OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_REFLECT OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_C_API OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_UTIL OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../../../thirdparty/MoltenVK/SPIRV-Cross"
                 "${CMAKE_CURRENT_BINARY_DIR}/spirv-cross")
if(TARGET spirv-cross-glsl)
    target_link_libraries(gta4_deko3d_shaders PRIVATE spirv-cross-glsl)
    target_compile_definitions(gta4_deko3d_shaders PRIVATE GTA4_DEKO3D_HAS_SPIRV_CROSS=1)
endif()
# ZSTD_decompress for the embedded SPIR-V cache.
target_link_libraries(gta4_deko3d_shaders PRIVATE $<TARGET_NAME_IF_EXISTS:zstd>)
