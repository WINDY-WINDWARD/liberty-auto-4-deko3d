#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace gta4::deko3d {

enum class ShaderStage : uint8_t {
  kVertex = 0,
  kFragment = 1,
  kCompute = 2,
};

struct ShaderVertexInput {
  uint32_t location = 0;
  uint8_t numeric_type = 0;  // 0 = float, 1 = signed int, 2 = unsigned int
  uint8_t component_count = 0;
};

struct TranslatedShader {
  ShaderStage stage = ShaderStage::kVertex;
  uint64_t spirv_hash = 0;
  std::string glsl_source;
  std::vector<uint32_t> spec_constant_ids;
  // Packed plume::Deko3DShaderBlob ("BDK3") header + GLSL (+ optional DKSH).
  std::vector<uint8_t> bdk3_blob;
  uint32_t ubo_mask = 0;
  uint32_t ssbo_mask = 0;
  uint32_t sampled_image_mask = 0;
  uint32_t sampler_mask = 0;
  bool reads_vertex_id = false;
  bool reads_frag_coord = false;
  bool writes_clip_distance = false;

  // Deko3D constant/descriptor metadata produced by spirv_rewrite.
  uint8_t ubo_bank_mask = 0;
  std::array<uint32_t, 3> bank_used_bytes{};
  uint32_t size_ubo_bytes = 0;
  uint8_t tex_2d_count = 0;
  uint8_t tex_cube_count = 0;
  uint8_t tex_unit_count = 0;
  std::array<uint8_t, 26> stage_tex_2d{};
  std::array<uint8_t, 26> stage_tex_cube{};
  bool uses_texture_size_2d = false;
  // Fragment color output locations present in the GLSL (bits 0..3).
  uint8_t color_output_mask = 0;
  // Vertex shader inputs in GLSL declaration order (uam attribute index order).
  std::vector<ShaderVertexInput> vertex_inputs;
};

struct ShaderTranslationOptions {
  bool emit_uam_preamble = true;
  bool remap_legacy_sets = true;
  bool enable_fp16_math = false;
};

// Translates a Vulkan/gta4_native SPIR-V module into Deko3D-compatible GLSL
// and packs a plume::Deko3DShaderBlob ("BDK3") container for uam compilation.
class Deko3DShaderTranslator {
 public:
  Deko3DShaderTranslator() = default;

  bool TranslateSpirv(ShaderStage stage,
                      std::span<const uint32_t> spirv_words,
                      const ShaderTranslationOptions& options,
                      TranslatedShader& out_shader,
                      std::string* out_error = nullptr);

  // Prepends specialization constant #defines (SPIRV_CROSS_CONSTANT_ID_<id>)
  // to produce the exact GLSL variant text hashed for DKSH caching.
  static std::string BuildVariantGlsl(
      const TranslatedShader& shader,
      std::span<const std::pair<uint32_t, uint32_t>> spec_values);

  static uint64_t HashBytes(std::span<const uint8_t> bytes) noexcept;
  static uint64_t HashString(const std::string& text) noexcept;
};

// Persistent SD-card DKSH cache compatible with plume::SetDeko3DShaderCache.
class DkshDiskCache {
 public:
  explicit DkshDiskCache(std::filesystem::path cache_dir);

  bool Contains(uint64_t source_hash) const;
  bool Lookup(uint64_t source_hash, std::vector<uint8_t>& out_dksh) const;
  void Store(uint64_t source_hash, const std::vector<uint8_t>& dksh);

  size_t HitCount() const noexcept { return hits_; }
  size_t MissCount() const noexcept { return misses_; }

 private:
  std::filesystem::path PathForHash(uint64_t source_hash) const;

  std::filesystem::path cache_dir_;
  mutable std::mutex mutex_;
  mutable size_t hits_ = 0;
  mutable size_t misses_ = 0;
};

}  // namespace gta4::deko3d
