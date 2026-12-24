#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace gta4::deko3d {

struct SpirvRewriteInfo {
  // Bit 0: vertex constant bank (binding 0), bit 1: pixel constant bank
  // (binding 1), bit 2: shared constant bank (binding 2), bit 3: texture
  // size UBO (binding 3).
  uint8_t ubo_bank_mask = 0;
  // Bytes of each constant bank the shader reads (shader-side prefix).
  std::array<uint32_t, 3> bank_used_bytes{};
  uint32_t size_ubo_bytes = 0;

  // Guest texture stage -> compact binding slot within its kind. 0xFF when
  // the stage is not used. Texture units in Deko3D are consecutive:
  // 2D array occupies units [0, tex_2d_count), cube array starts at
  // tex_2d_count.
  std::array<uint8_t, 26> stage_2d_slot{};
  std::array<uint8_t, 26> stage_cube_unit{};
  std::array<uint8_t, 26> stage_2d_unit{};
  uint8_t tex_2d_count = 0;
  uint8_t tex_cube_count = 0;
  uint8_t tex_unit_count = 0;
  bool uses_texture_size_2d = false;
};

// Rewrites a XenosRecomp SPIR-V module (PhysicalStorageBuffer constant bank
// loads + runtime descriptor arrays) into logical SPIR-V with uniform
// buffers and combined sampled-image arrays for Deko3D.
bool RewriteSpirvForDeko3D(std::span<const uint32_t> in, std::vector<uint32_t>& out,
                           SpirvRewriteInfo& info, std::string* error);

}  // namespace gta4::deko3d
