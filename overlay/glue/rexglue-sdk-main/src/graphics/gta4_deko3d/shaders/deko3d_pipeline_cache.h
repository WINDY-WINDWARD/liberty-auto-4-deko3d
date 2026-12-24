#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace gta4::deko3d {

// Canonical Deko3D graphics pipeline state key mirroring gta4_native's
// NativePipelineRecipe::Snapshot without Vulkan header dependencies.
struct PipelineBlendAttachment {
  bool blend_enable = false;
  uint8_t src_color_factor = 1;
  uint8_t dst_color_factor = 0;
  uint8_t color_op = 0;
  uint8_t src_alpha_factor = 1;
  uint8_t dst_alpha_factor = 0;
  uint8_t alpha_op = 0;
  uint8_t write_mask = 0xF;
};

struct PipelineVertexBinding {
  uint32_t binding = 0;
  uint32_t stride = 0;
  bool per_instance = false;
};

struct PipelineVertexAttribute {
  uint32_t location = 0;
  uint32_t binding = 0;
  uint32_t format = 0;
  uint32_t offset = 0;
};

struct Deko3DPipelineKey {
  uint64_t vertex_shader_hash = 0;
  uint64_t fragment_shader_hash = 0;
  uint32_t specialization_mask = 0;

  uint8_t topology = 3;  // DkPrimitive_Triangles
  bool primitive_restart = false;
  uint8_t cull_mode = 0;
  bool front_ccw = true;
  bool depth_clamp = false;
  bool depth_bias_enable = false;

  bool depth_test_enable = false;
  bool depth_write_enable = false;
  uint8_t depth_compare_op = 1;  // Less
  bool stencil_test_enable = false;

  uint8_t sample_count = 1;
  uint8_t color_count = 0;
  std::array<uint32_t, 4> color_formats{};
  std::array<PipelineBlendAttachment, 4> blend_attachments{};
  uint32_t depth_format = 0;

  uint8_t binding_count = 0;
  uint8_t attribute_count = 0;
  std::array<PipelineVertexBinding, 32> bindings{};
  std::array<PipelineVertexAttribute, 32> attributes{};

  uint64_t Hash() const noexcept;
  bool operator==(const Deko3DPipelineKey& other) const noexcept;
};

struct Deko3DCompiledPipeline {
  uint64_t key_hash = 0;
  void* plume_pipeline = nullptr;  // plume::RenderPipeline*
  bool provisional = false;        // true while async variant compiles
};

// Thread-safe pipeline lookup and creation cache for Deko3D.
class Deko3DPipelineCache {
 public:
  using CreateFn = void* (*)(const Deko3DPipelineKey& key, void* user_data);
  using DestroyFn = void (*)(void* pipeline, void* user_data);

  Deko3DPipelineCache(CreateFn create_fn, DestroyFn destroy_fn, void* user_data);
  ~Deko3DPipelineCache();

  Deko3DPipelineCache(const Deko3DPipelineCache&) = delete;
  Deko3DPipelineCache& operator=(const Deko3DPipelineCache&) = delete;

  Deko3DCompiledPipeline GetOrCreate(const Deko3DPipelineKey& key);
  void Clear();
  size_t Size() const;

 private:
  struct KeyHasher {
    size_t operator()(const Deko3DPipelineKey& k) const noexcept {
      return static_cast<size_t>(k.Hash());
    }
  };

  CreateFn create_fn_ = nullptr;
  DestroyFn destroy_fn_ = nullptr;
  void* user_data_ = nullptr;

  mutable std::mutex mutex_;
  std::unordered_map<Deko3DPipelineKey, Deko3DCompiledPipeline, KeyHasher> cache_;
};

}  // namespace gta4::deko3d
