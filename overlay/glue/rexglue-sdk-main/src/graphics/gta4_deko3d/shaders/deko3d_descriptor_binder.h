#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace gta4::deko3d {

// Matches Tegra X1 / Deko3D 32-byte image & sampler descriptors and
// 256-byte uniform buffer alignment (DK_UNIFORM_BUF_ALIGNMENT).
struct alignas(32) Deko3DRawDescriptor {
  std::array<uint32_t, 8> words{};
};
static_assert(sizeof(Deko3DRawDescriptor) == 32);

struct Deko3DBufferRange {
  uint64_t gpu_address = 0;
  uint32_t size = 0;
};

// Tracks bound image/sampler descriptor tables and UBO/SSBO bindings per draw,
// eliminating redundant Deko3D descriptor writes and buffer binds.
class Deko3DDescriptorBinder {
 public:
  static constexpr uint32_t kMaxImageSlots = 1024;
  static constexpr uint32_t kMaxSamplerSlots = 256;
  static constexpr uint32_t kMaxUniformSlots = 8;
  static constexpr uint32_t kMaxStorageSlots = 4;
  static constexpr uint32_t kUniformAlignment = 256;

  Deko3DDescriptorBinder();

  void SetImageDescriptor(uint32_t slot, const Deko3DRawDescriptor& desc);
  void SetSamplerDescriptor(uint32_t slot, const Deko3DRawDescriptor& desc);

  bool BindUniformBuffer(uint32_t stage_index, uint32_t slot,
                         uint64_t gpu_address, uint32_t size);
  bool BindStorageBuffer(uint32_t stage_index, uint32_t slot,
                         uint64_t gpu_address, uint32_t size);

  void ResetFrameBindings();

  bool ConsumeDirtyImages(std::vector<uint32_t>& out_dirty_slots);
  bool ConsumeDirtySamplers(std::vector<uint32_t>& out_dirty_slots);

  const Deko3DRawDescriptor& ImageDescriptor(uint32_t slot) const;
  const Deko3DRawDescriptor& SamplerDescriptor(uint32_t slot) const;

 private:
  std::vector<Deko3DRawDescriptor> images_;
  std::vector<Deko3DRawDescriptor> samplers_;
  std::vector<uint32_t> dirty_image_slots_;
  std::vector<uint32_t> dirty_sampler_slots_;

  std::array<std::array<Deko3DBufferRange, kMaxUniformSlots>, 3> bound_ubos_{};
  std::array<std::array<Deko3DBufferRange, kMaxStorageSlots>, 3> bound_ssbos_{};
};

}  // namespace gta4::deko3d
