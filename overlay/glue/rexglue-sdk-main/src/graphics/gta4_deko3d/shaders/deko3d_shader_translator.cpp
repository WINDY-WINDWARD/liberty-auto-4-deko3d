#include "deko3d_shader_translator.h"
#include "spirv_rewrite.h"

#include <algorithm>
#include <cstring>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

#if defined(GTA4_DEKO3D_HAS_SPIRV_CROSS)
#include <spirv_glsl.hpp>
#endif

namespace gta4::deko3d {
namespace {

constexpr uint32_t kBdk3Magic = 0x334B4442u;  // "BDK3"
constexpr uint32_t kSpirvMagic = 0x07230203u;
constexpr uint16_t kOpDecorate = 71;
constexpr uint32_t kDecorationSpecId = 1;
constexpr uint32_t kDecorationBinding = 33;
constexpr uint32_t kDecorationDescriptorSet = 34;

// Collects non-built-in vertex shader input variables from SPIR-V.
struct ReflectedInput {
  uint32_t location = 0;
  uint8_t numeric_type = 0;  // 0 float, 1 signed, 2 unsigned
  uint8_t component_count = 0;
};

bool ReflectVertexInputs(std::span<const uint32_t> words, std::vector<ReflectedInput>& out) {
  out.clear();
  if (words.size() < 5 || words[0] != kSpirvMagic) return false;
  const uint32_t bound = words[3];
  if (!bound) return false;
  struct TypeInfo {
    uint8_t kind = 0;  // 1 float, 2 int, 3 vector, 4 pointer
    uint8_t signedness = 0;
    uint32_t elem = 0;
    uint32_t count = 1;
  };
  std::vector<TypeInfo> types(bound);
  std::vector<uint32_t> locations(bound, UINT32_MAX);
  std::vector<uint8_t> builtins(bound, 0);
  struct VarInfo { uint32_t type, id; };
  std::vector<VarInfo> vars;
  size_t i = 5;
  while (i < words.size()) {
    const uint32_t cnt = words[i] >> 16;
    const uint16_t op = uint16_t(words[i] & 0xFFFFu);
    if (!cnt || i + cnt > words.size()) return false;
    const uint32_t* w = words.data() + i;
    if (op == 22 && cnt >= 3 && w[1] < bound && w[2] == 32) {
      types[w[1]].kind = 1;
    } else if (op == 21 && cnt >= 4 && w[1] < bound && w[2] == 32) {
      types[w[1]].kind = 2;
      types[w[1]].signedness = w[3] ? 1 : 2;
    } else if (op == 23 && cnt >= 4 && w[1] < bound && w[2] < bound) {
      types[w[1]].kind = 3;
      types[w[1]].elem = w[2];
      types[w[1]].count = w[3];
    } else if (op == 32 && cnt >= 4 && w[1] < bound && w[3] < bound) {
      types[w[1]].kind = 4;
      types[w[1]].elem = w[3];
    } else if (op == 59 && cnt >= 4 && w[1] < bound && w[2] < bound && w[3] == 1) {
      vars.push_back({w[1], w[2]});
    } else if (op == 71 && cnt >= 4 && w[1] < bound) {
      if (w[2] == 30) locations[w[1]] = w[3];       // Location
      else if (w[2] == 11) builtins[w[1]] = 1;      // BuiltIn
    }
    i += cnt;
  }
  for (const VarInfo& v : vars) {
    if (builtins[v.id] || locations[v.id] == UINT32_MAX) continue;
    const TypeInfo& p = types[v.type];
    if (p.kind != 4 || p.elem >= bound) return false;
    const TypeInfo* val = &types[p.elem];
    uint32_t count = 1;
    if (val->kind == 3) {
      count = val->count;
      if (val->elem >= bound) return false;
      val = &types[val->elem];
    }
    uint8_t numeric = 0;
    if (val->kind == 1) numeric = 0;
    else if (val->kind == 2) numeric = val->signedness;
    else return false;
    if (!count || count > 4) return false;
    out.push_back({locations[v.id], numeric, uint8_t(count)});
  }
  return true;
}

void ReflectGlslVertexInputs(const std::string& glsl,
                             const std::vector<ReflectedInput>& reflected,
                             std::vector<ShaderVertexInput>& out) {
  out.clear();
  const char* key = "layout(location = ";
  size_t pos = 0;
  while ((pos = glsl.find(key, pos)) != std::string::npos) {
    pos += std::strlen(key);
    char* end = nullptr;
    const unsigned long loc = std::strtoul(glsl.c_str() + pos, &end, 10);
    if (!end || end == glsl.c_str() + pos) continue;
    pos = size_t(end - glsl.c_str());
    while (pos < glsl.size() && glsl[pos] == ' ') ++pos;
    if (pos >= glsl.size() || glsl[pos] != ')') continue;
    ++pos;
    while (pos < glsl.size() && glsl[pos] == ' ') ++pos;
    static const char* kQualifiers[] = {"centroid ", "sample ", "noperspective ", "flat ", "smooth "};
    bool skipped = true;
    while (skipped) {
      skipped = false;
      for (const char* q : kQualifiers) {
        const size_t ql = std::strlen(q);
        if (glsl.compare(pos, ql, q) == 0) { pos += ql; skipped = true; break; }
      }
    }
    if (glsl.compare(pos, 3, "in ") != 0) continue;
    pos += 3;
    size_t end_tok = pos;
    while (end_tok < glsl.size() && !std::isspace(static_cast<unsigned char>(glsl[end_tok])) &&
           glsl[end_tok] != ';' && glsl[end_tok] != '[')
      ++end_tok;
    const std::string tok = glsl.substr(pos, end_tok - pos);
    uint8_t numeric = 0, comps = 1;
    bool known = false;
    auto set_type = [&](const char* name, uint8_t n, uint8_t c) {
      if (tok == name) { numeric = n; comps = c; known = true; }
    };
    set_type("float", 0, 1);
    set_type("vec2", 0, 2);
    set_type("vec3", 0, 3);
    set_type("vec4", 0, 4);
    set_type("int", 1, 1);
    set_type("ivec2", 1, 2);
    set_type("ivec3", 1, 3);
    set_type("ivec4", 1, 4);
    set_type("uint", 2, 1);
    set_type("uvec2", 2, 2);
    set_type("uvec3", 2, 3);
    set_type("uvec4", 2, 4);
    ShaderVertexInput input;
    input.location = uint32_t(loc);
    input.numeric_type = numeric;
    input.component_count = comps;
    for (const ReflectedInput& r : reflected) {
      if (r.location == loc) {
        input.numeric_type = r.numeric_type;
        input.component_count = r.component_count;
        known = true;
        break;
      }
    }
    if (known) out.push_back(input);
  }
}

#if defined(GTA4_DEKO3D_HAS_SPIRV_CROSS)
struct Bdk3Header {
  uint32_t magic = kBdk3Magic;
  uint32_t stage = 0;
  uint32_t glsl_size = 0;
  uint32_t dksh_size = 0;
};

uint32_t ToDkStage(ShaderStage stage) noexcept {
  switch (stage) {
    case ShaderStage::kVertex:
      return 0;  // DkStage_Vertex
    case ShaderStage::kFragment:
      return 4;  // DkStage_Fragment
    case ShaderStage::kCompute:
      return 5;  // DkStage_Compute
  }
  return 0;
}
#endif

void CollectSpirvMetadata(std::span<const uint32_t> words,
                          TranslatedShader& out) {
  if (words.size() < 5 || words[0] != kSpirvMagic) {
    return;
  }
  std::unordered_map<uint32_t, uint32_t> var_sets;
  std::unordered_map<uint32_t, uint32_t> var_bindings;
  std::vector<uint32_t> spec_ids;

  for (size_t i = 5; i < words.size();) {
    const uint32_t count = words[i] >> 16;
    if (!count || i + count > words.size()) {
      break;
    }
    const uint16_t op = uint16_t(words[i] & 0xFFFFu);
    if (op == kOpDecorate && count >= 4) {
      const uint32_t target = words[i + 1];
      const uint32_t dec = words[i + 2];
      const uint32_t val = words[i + 3];
      if (dec == kDecorationDescriptorSet) {
        var_sets[target] = val;
      } else if (dec == kDecorationBinding) {
        var_bindings[target] = val;
      } else if (dec == kDecorationSpecId) {
        spec_ids.push_back(val);
      }
    }
    i += count;
  }

  for (const auto& [var_id, set] : var_sets) {
    const auto it = var_bindings.find(var_id);
    const uint32_t binding = (it != var_bindings.end()) ? it->second : 0u;
    if (set == 0 && binding == 0) {
      out.sampler_mask |= 1u;
    } else if (set == 0 && binding >= 1 && binding <= 4) {
      out.sampled_image_mask |= (1u << (binding - 1));
    } else if (set == 1) {
      out.ssbo_mask |= (1u << std::min(binding, 31u));
    } else if (set == 2) {
      out.ubo_mask |= (1u << std::min(binding, 31u));
    }
  }

  std::sort(spec_ids.begin(), spec_ids.end());
  spec_ids.erase(std::unique(spec_ids.begin(), spec_ids.end()), spec_ids.end());
  out.spec_constant_ids = std::move(spec_ids);
}

// Every stock pixel shader uses specialization constant 0 for the alpha test
// enable bit and function index. Deko3D would need eight separate DKSH builds
// per shader for the specialization values the draw path selects. Replace the
// constant with the runtime SharedConstants.alpha_test_state word at offset
// 0x25C (uvec4 index 37, component w); every stock pixel shader already binds
// the SharedConstants UBO at binding 2 for the color output epilogue.
bool RewriteAlphaTestSpecConstant(std::string& glsl) {
  const std::string macro = "SPIRV_CROSS_CONSTANT_ID_0;";
  const size_t macro_pos = glsl.find(macro);
  if (macro_pos == std::string::npos) return false;
  size_t line_start = glsl.rfind('\n', macro_pos);
  line_start = (line_start == std::string::npos) ? 0 : line_start + 1;
  const size_t eq = glsl.find('=', line_start);
  if (eq == std::string::npos || eq > macro_pos) return false;
  std::string decl = glsl.substr(line_start, eq - line_start);
  const std::string prefix = "const uint ";
  if (decl.compare(0, prefix.size(), prefix) != 0) return false;
  std::string var = decl.substr(prefix.size());
  while (!var.empty() &&
         (var.back() == ' ' || var.back() == '\t' || var.back() == '\r')) {
    var.pop_back();
  }
  if (var.empty()) return false;
  const size_t ubo = glsl.find("layout(binding = 2, std140) uniform");
  if (ubo == std::string::npos) return false;
  const size_t brace = glsl.find('{', ubo);
  if (brace == std::string::npos) return false;
  const size_t close = glsl.find('}', brace);
  if (close == std::string::npos) return false;
  const std::string block = glsl.substr(brace + 1, close - brace - 1);
  const size_t arr = block.find("uvec4 _m0[");
  if (arr == std::string::npos) return false;
  const unsigned long count = std::strtoul(block.c_str() + arr + 10, nullptr, 10);
  if (count < 38) return false;
  size_t p = close + 1;
  while (p < glsl.size() && (glsl[p] == ' ' || glsl[p] == '\t' || glsl[p] == '\r')) ++p;
  const size_t inst_start = p;
  while (p < glsl.size() &&
         (std::isalnum(static_cast<unsigned char>(glsl[p])) || glsl[p] == '_')) {
    ++p;
  }
  const std::string inst = glsl.substr(inst_start, p - inst_start);
  if (inst.empty()) return false;

  // Replace the specialization constant with a macro that reads the runtime
  // SharedConstants word where the shader body uses it (after the UBO
  // declaration). A UBO load is not a GLSL constant expression, so also turn
  // global constants derived from it into macros.
  const std::string replacement = "#define " + var + " (" + inst + "._m0[37].w)";
  glsl = glsl.substr(0, line_start) + replacement + glsl.substr(macro_pos + macro.size());

  const std::string derived = "const uint ";
  size_t search = line_start + replacement.size();
  for (;;) {
    const size_t pos = glsl.find(derived, search);
    if (pos == std::string::npos) break;
    size_t ls = glsl.rfind('\n', pos);
    ls = (ls == std::string::npos) ? 0 : ls + 1;
    bool at_line_start = true;
    for (size_t k = ls; k < pos; ++k) {
      if (glsl[k] != ' ' && glsl[k] != '\t') {
        at_line_start = false;
        break;
      }
    }
    if (!at_line_start) {
      search = pos + derived.size();
      continue;
    }
    size_t line_end = glsl.find('\n', pos);
    if (line_end == std::string::npos) line_end = glsl.size();
    const std::string line = glsl.substr(pos, line_end - pos);
    const size_t name_begin = derived.size();
    size_t name_end = line.find('=', name_begin);
    if (name_end == std::string::npos) {
      search = line_end;
      continue;
    }
    std::string name = line.substr(name_begin, name_end - name_begin);
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
    if (name.empty() || line.find(var, name_end) == std::string::npos) {
      search = line_end;
      continue;
    }
    std::string body = line.substr(name_end + 1);
    const size_t semi = body.rfind(';');
    if (semi != std::string::npos) body.erase(semi);
    const std::string repl = "#define " + name + " (" + body + ")";
    glsl = glsl.substr(0, pos) + repl + glsl.substr(line_end);
    search = pos + repl.size();
  }
  return true;
}

#if defined(GTA4_DEKO3D_HAS_SPIRV_CROSS)
void PackBdk3Blob(TranslatedShader& shader) {
  Bdk3Header hdr{};
  hdr.magic = kBdk3Magic;
  hdr.stage = ToDkStage(shader.stage);
  hdr.glsl_size = static_cast<uint32_t>(shader.glsl_source.size());
  hdr.dksh_size = 0;

  shader.bdk3_blob.resize(sizeof(Bdk3Header) + shader.glsl_source.size());
  std::memcpy(shader.bdk3_blob.data(), &hdr, sizeof(Bdk3Header));
  if (!shader.glsl_source.empty()) {
    std::memcpy(shader.bdk3_blob.data() + sizeof(Bdk3Header),
                shader.glsl_source.data(), shader.glsl_source.size());
  }
}
#endif

}  // namespace

uint64_t Deko3DShaderTranslator::HashBytes(std::span<const uint8_t> bytes) noexcept {
  uint64_t h = 14695981039346656037ull;
  for (uint8_t b : bytes) {
    h ^= b;
    h *= 1099511628211ull;
  }
  return h;
}

uint64_t Deko3DShaderTranslator::HashString(const std::string& text) noexcept {
  return HashBytes(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

bool Deko3DShaderTranslator::TranslateSpirv(
    ShaderStage stage,
    std::span<const uint32_t> spirv_words,
    const ShaderTranslationOptions& options,
    TranslatedShader& out_shader,
    std::string* out_error) {
  if (spirv_words.size() < 5 || spirv_words[0] != kSpirvMagic) {
    if (out_error) {
      *out_error = "Invalid SPIR-V magic or truncated module";
    }
    return false;
  }

  out_shader = {};
  out_shader.stage = stage;
  out_shader.stage_tex_2d.fill(0xFF);
  out_shader.stage_tex_cube.fill(0xFF);
  out_shader.spirv_hash = HashBytes(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(spirv_words.data()),
      spirv_words.size() * sizeof(uint32_t)));

  std::vector<uint32_t> rewritten_spirv;
  SpirvRewriteInfo rewrite_info;
  if (!RewriteSpirvForDeko3D(spirv_words, rewritten_spirv, rewrite_info, out_error)) {
    return false;
  }
  out_shader.ubo_bank_mask = rewrite_info.ubo_bank_mask;
  out_shader.bank_used_bytes = rewrite_info.bank_used_bytes;
  out_shader.size_ubo_bytes = rewrite_info.size_ubo_bytes;
  out_shader.tex_2d_count = rewrite_info.tex_2d_count;
  out_shader.tex_cube_count = rewrite_info.tex_cube_count;
  out_shader.tex_unit_count = rewrite_info.tex_unit_count;
  out_shader.stage_tex_2d = rewrite_info.stage_2d_unit;
  out_shader.stage_tex_cube = rewrite_info.stage_cube_unit;
  out_shader.uses_texture_size_2d = rewrite_info.uses_texture_size_2d;

  CollectSpirvMetadata(rewritten_spirv, out_shader);

#if defined(GTA4_DEKO3D_HAS_SPIRV_CROSS)
  std::vector<ReflectedInput> reflected_inputs;
  if (stage == ShaderStage::kVertex) {
    ReflectVertexInputs(spirv_words, reflected_inputs);
  }
  try {
    spirv_cross::CompilerGLSL compiler(rewritten_spirv.data(), rewritten_spirv.size());
    spirv_cross::CompilerGLSL::Options glsl_opts;
    glsl_opts.version = 460;
    glsl_opts.es = false;
    glsl_opts.vulkan_semantics = false;
    glsl_opts.enable_420pack_extension = true;
    glsl_opts.emit_push_constant_as_uniform_buffer = true;
    // The title SPIR-V targets Vulkan (clip-space Y points down, matching a
    // positive-height Vulkan viewport). Deko3D's UpperLeft origin mode expects
    // OpenGL/D3D-style Y-up clip space and flips Y in the viewport transform.
    glsl_opts.vertex.flip_vert_y = true;
    compiler.set_common_options(glsl_opts);

    // Deko3D bindings are flat; the rewrite emits final binding numbers
    // (UBOs 0..3, combined sampler arrays 0 / tex_2d_count).
    const auto resources = compiler.get_shader_resources();
    for (const auto& ubo : resources.uniform_buffers) {
      compiler.unset_decoration(ubo.id, spv::DecorationDescriptorSet);
    }
    for (const auto& ssbo : resources.storage_buffers) {
      compiler.unset_decoration(ssbo.id, spv::DecorationDescriptorSet);
    }
    for (const auto& img : resources.separate_images) {
      compiler.unset_decoration(img.id, spv::DecorationDescriptorSet);
    }
    for (const auto& smp : resources.separate_samplers) {
      compiler.unset_decoration(smp.id, spv::DecorationDescriptorSet);
    }
    for (const auto& combined_img : resources.sampled_images) {
      compiler.unset_decoration(combined_img.id, spv::DecorationDescriptorSet);
    }

    std::string glsl = compiler.compile();
    if (options.emit_uam_preamble) {
      std::ostringstream pre;
      pre << "// gta4-deko3d hash=" << std::hex << out_shader.spirv_hash << std::dec << "\n";
      if (options.enable_fp16_math) {
        pre << "#extension GL_NV_gpu_shader5 : enable\n";
      }
      glsl = pre.str() + glsl;
    }

    if (stage == ShaderStage::kFragment && RewriteAlphaTestSpecConstant(glsl)) {
      // Alpha testing is driven by SharedConstants.alpha_test_state now, so the
      // shader has no specialization variants.
      out_shader.spec_constant_ids.clear();
    }
    out_shader.reads_vertex_id = (glsl.find("gl_VertexID") != std::string::npos);
    out_shader.reads_frag_coord = (glsl.find("gl_FragCoord") != std::string::npos);
    out_shader.writes_clip_distance = (glsl.find("gl_ClipDistance") != std::string::npos);
    if (stage == ShaderStage::kVertex) {
      ReflectGlslVertexInputs(glsl, reflected_inputs, out_shader.vertex_inputs);
    }
    if (stage == ShaderStage::kFragment) {
      // The fragment outputs are declared "layout(location = N) out ...".
      const char* key = "layout(location = ";
      size_t pos = 0;
      std::string_view view(glsl);
      while ((pos = view.find(key, pos)) != std::string_view::npos) {
        pos += std::strlen(key);
        uint32_t loc = 0;
        bool digits = false;
        while (pos < view.size() && view[pos] >= '0' && view[pos] <= '9') {
          loc = loc * 10u + uint32_t(view[pos] - '0');
          ++pos;
          digits = true;
        }
        if (!digits) continue;
        while (pos < view.size() && view[pos] == ' ') ++pos;
        if (pos >= view.size() || view[pos] != ')') continue;
        ++pos;
        while (pos < view.size() && view[pos] == ' ') ++pos;
        static const char* kQualifiers[] = {"flat ", "noperspective ", "centroid ", "sample "};
        bool skipped = true;
        while (skipped) {
          skipped = false;
          for (const char* q : kQualifiers) {
            const size_t ql = std::strlen(q);
            if (view.compare(pos, ql, q) == 0) {
              pos += ql;
              skipped = true;
              break;
            }
          }
        }
        if (view.compare(pos, 4, "out ") == 0 && loc < 4) {
          out_shader.color_output_mask |= uint8_t(1u << loc);
        }
      }
    }
    out_shader.glsl_source = std::move(glsl);
    PackBdk3Blob(out_shader);
    return true;
  } catch (const std::exception& e) {
    if (out_error) {
      *out_error = e.what();
    }
    return false;
  }
#else
  (void)options;
  if (out_error) {
    *out_error = "GTA4_DEKO3D_HAS_SPIRV_CROSS is not enabled in this build";
  }
  return false;
#endif
}

std::string Deko3DShaderTranslator::BuildVariantGlsl(
    const TranslatedShader& shader,
    std::span<const std::pair<uint32_t, uint32_t>> spec_values) {
  if (spec_values.empty()) {
    return shader.glsl_source;
  }
  std::ostringstream defines;
  for (const auto& [id, value] : spec_values) {
    defines << "#define SPIRV_CROSS_CONSTANT_ID_" << id << " " << value << "\n";
  }
  // Insert defines immediately after the #version line so uam accepts them.
  const size_t ver_pos = shader.glsl_source.find("#version");
  if (ver_pos == std::string::npos) {
    return defines.str() + shader.glsl_source;
  }
  const size_t eol = shader.glsl_source.find('\n', ver_pos);
  if (eol == std::string::npos) {
    return shader.glsl_source + "\n" + defines.str();
  }
  return shader.glsl_source.substr(0, eol + 1) + defines.str() +
         shader.glsl_source.substr(eol + 1);
}

DkshDiskCache::DkshDiskCache(std::filesystem::path cache_dir)
    : cache_dir_(std::move(cache_dir)) {
  std::error_code ec;
  std::filesystem::create_directories(cache_dir_, ec);
}

std::filesystem::path DkshDiskCache::PathForHash(uint64_t source_hash) const {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%016llx.dksh",
                static_cast<unsigned long long>(source_hash));
  return cache_dir_ / buf;
}

bool DkshDiskCache::Contains(uint64_t source_hash) const {
  std::error_code ec;
  return std::filesystem::exists(PathForHash(source_hash), ec);
}

bool DkshDiskCache::Lookup(uint64_t source_hash,
                           std::vector<uint8_t>& out_dksh) const {
  std::lock_guard lock(mutex_);
  const auto path = PathForHash(source_hash);
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in.is_open()) {
    ++misses_;
    return false;
  }
  const auto size = in.tellg();
  if (size <= 0) {
    ++misses_;
    return false;
  }
  out_dksh.resize(static_cast<size_t>(size));
  in.seekg(0, std::ios::beg);
  if (!in.read(reinterpret_cast<char*>(out_dksh.data()), size)) {
    out_dksh.clear();
    ++misses_;
    return false;
  }
  ++hits_;
  return true;
}

void DkshDiskCache::Store(uint64_t source_hash, const std::vector<uint8_t>& dksh) {
  if (dksh.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const auto path = PathForHash(source_hash);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return;
  }
  out.write(reinterpret_cast<const char*>(dksh.data()),
            static_cast<std::streamsize>(dksh.size()));
}

}  // namespace gta4::deko3d
