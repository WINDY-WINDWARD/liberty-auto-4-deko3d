#include "deko3d_pipeline_cache.h"

#include <cstring>

namespace gta4::deko3d {
namespace {

uint64_t Fnv1aMix(uint64_t h, const void* data, size_t size) noexcept {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    h ^= bytes[i];
    h *= 1099511628211ull;
  }
  return h;
}

}  // namespace

uint64_t Deko3DPipelineKey::Hash() const noexcept {
  uint64_t h = 14695981039346656037ull;
  h = Fnv1aMix(h, &vertex_shader_hash, sizeof(vertex_shader_hash));
  h = Fnv1aMix(h, &fragment_shader_hash, sizeof(fragment_shader_hash));
  h = Fnv1aMix(h, &specialization_mask, sizeof(specialization_mask));
  h = Fnv1aMix(h, &topology, sizeof(topology));
  h = Fnv1aMix(h, &primitive_restart, sizeof(primitive_restart));
  h = Fnv1aMix(h, &cull_mode, sizeof(cull_mode));
  h = Fnv1aMix(h, &front_ccw, sizeof(front_ccw));
  h = Fnv1aMix(h, &depth_clamp, sizeof(depth_clamp));
  h = Fnv1aMix(h, &depth_bias_enable, sizeof(depth_bias_enable));
  h = Fnv1aMix(h, &depth_test_enable, sizeof(depth_test_enable));
  h = Fnv1aMix(h, &depth_write_enable, sizeof(depth_write_enable));
  h = Fnv1aMix(h, &depth_compare_op, sizeof(depth_compare_op));
  h = Fnv1aMix(h, &stencil_test_enable, sizeof(stencil_test_enable));
  h = Fnv1aMix(h, &sample_count, sizeof(sample_count));
  h = Fnv1aMix(h, &color_count, sizeof(color_count));
  if (color_count > 0 && color_count <= 4) {
    h = Fnv1aMix(h, color_formats.data(), color_count * sizeof(uint32_t));
    h = Fnv1aMix(h, blend_attachments.data(),
                 color_count * sizeof(PipelineBlendAttachment));
  }
  h = Fnv1aMix(h, &depth_format, sizeof(depth_format));
  h = Fnv1aMix(h, &binding_count, sizeof(binding_count));
  if (binding_count > 0 && binding_count <= 32) {
    h = Fnv1aMix(h, bindings.data(),
                 binding_count * sizeof(PipelineVertexBinding));
  }
  h = Fnv1aMix(h, &attribute_count, sizeof(attribute_count));
  if (attribute_count > 0 && attribute_count <= 32) {
    h = Fnv1aMix(h, attributes.data(),
                 attribute_count * sizeof(PipelineVertexAttribute));
  }
  return h;
}

bool Deko3DPipelineKey::operator==(const Deko3DPipelineKey& other) const noexcept {
  if (vertex_shader_hash != other.vertex_shader_hash ||
      fragment_shader_hash != other.fragment_shader_hash ||
      specialization_mask != other.specialization_mask ||
      topology != other.topology ||
      primitive_restart != other.primitive_restart ||
      cull_mode != other.cull_mode ||
      front_ccw != other.front_ccw ||
      depth_clamp != other.depth_clamp ||
      depth_bias_enable != other.depth_bias_enable ||
      depth_test_enable != other.depth_test_enable ||
      depth_write_enable != other.depth_write_enable ||
      depth_compare_op != other.depth_compare_op ||
      stencil_test_enable != other.stencil_test_enable ||
      sample_count != other.sample_count ||
      color_count != other.color_count ||
      depth_format != other.depth_format ||
      binding_count != other.binding_count ||
      attribute_count != other.attribute_count) {
    return false;
  }
  if (color_count > 0 &&
      (std::memcmp(color_formats.data(), other.color_formats.data(),
                   color_count * sizeof(uint32_t)) != 0 ||
       std::memcmp(blend_attachments.data(), other.blend_attachments.data(),
                   color_count * sizeof(PipelineBlendAttachment)) != 0)) {
    return false;
  }
  if (binding_count > 0 &&
      std::memcmp(bindings.data(), other.bindings.data(),
                  binding_count * sizeof(PipelineVertexBinding)) != 0) {
    return false;
  }
  if (attribute_count > 0 &&
      std::memcmp(attributes.data(), other.attributes.data(),
                  attribute_count * sizeof(PipelineVertexAttribute)) != 0) {
    return false;
  }
  return true;
}

Deko3DPipelineCache::Deko3DPipelineCache(CreateFn create_fn,
                                         DestroyFn destroy_fn,
                                         void* user_data)
    : create_fn_(create_fn), destroy_fn_(destroy_fn), user_data_(user_data) {}

Deko3DPipelineCache::~Deko3DPipelineCache() {
  Clear();
}

Deko3DCompiledPipeline Deko3DPipelineCache::GetOrCreate(const Deko3DPipelineKey& key) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = cache_.find(key);
    if (it != cache_.end()) {
      return it->second;
    }
  }

  void* created = create_fn_ ? create_fn_(key, user_data_) : nullptr;
  Deko3DCompiledPipeline entry{key.Hash(), created, false};

  std::lock_guard<std::mutex> lock(mutex_);
  auto [it, inserted] = cache_.emplace(key, entry);
  if (!inserted) {
    if (created && destroy_fn_) {
      destroy_fn_(created, user_data_);
    }
    return it->second;
  }
  return entry;
}

void Deko3DPipelineCache::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (destroy_fn_) {
    for (auto& [key, entry] : cache_) {
      (void)key;
      if (entry.plume_pipeline) {
        destroy_fn_(entry.plume_pipeline, user_data_);
      }
    }
  }
  cache_.clear();
}

size_t Deko3DPipelineCache::Size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return cache_.size();
}

}  // namespace gta4::deko3d
