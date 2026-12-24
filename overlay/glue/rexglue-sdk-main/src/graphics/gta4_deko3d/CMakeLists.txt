add_library(gta4_deko3d_graphics STATIC
  deko3d_ring_manager.cpp
  deko3d_ring_manager.h
  deko3d_uam.h
  deko3d_graphics_system.cpp
  deko3d_graphics_system.h
  deko3d_shader_backend.cpp
  deko3d_shader_backend.h
)

target_compile_features(gta4_deko3d_graphics PUBLIC cxx_std_20)
target_include_directories(gta4_deko3d_graphics PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# shader_cache.h (the embedded SPIR-V cache) and smolv.h, decoded by the
# shader backend.
target_include_directories(gta4_deko3d_graphics PRIVATE
  "${CMAKE_SOURCE_DIR}/LibertyRecompLib/shader"
  "${CMAKE_SOURCE_DIR}/tools/XenosRecomp/thirdparty/smol-v/source"
  "${CMAKE_SOURCE_DIR}/thirdparty/spirv-headers/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../../thirdparty/spirv-headers/include"
)
target_link_libraries(gta4_deko3d_graphics PUBLIC
  gta4_deko3d_shaders
  plume
  rexui
  rexcore
  rexruntime
  $<TARGET_NAME_IF_EXISTS:uamlib>
)
