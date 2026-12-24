/**
 * @file    gta4-deko3d/graphics/deko3d_shader_backend.cpp
 * @brief   Concrete IDeko3DShaderBackend bridging gta4-deko3d/graphics to gta4-deko3d/shaders.
 */

#include "deko3d_shader_backend.h"

#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <malloc.h>
#include <span>
#include <string>

#include <rex/logging.h>

#include <deko3d.hpp>
#include <smolv.h>
#include <uam_api.h>
#include <zstd.h>

#include "deko3d_uam.h"
#include "../gta4_native/native_color_output_spirv.h"

// The embedded SPIR-V cache and its entry table, shared with the Vulkan
// renderer (LibertyRecompLib/shader/shader_cache.cpp).
#include <shader_cache.h>

namespace rex::graphics::gta4_deko3d {

namespace {

// uam is single-threaded and recurses deeply: 8 MB of stack on the Switch.
constexpr size_t kCompilerStackBytes = 8 * 1024 * 1024;

bool g_uam_initialized = false;
}  // namespace

std::mutex& UamCompileMutex() {
  static std::mutex mutex;
  return mutex;
}

void EnsureUamInitializedLocked() {
  if (!g_uam_initialized) {
    uam::init(true);
    g_uam_initialized = true;
  }
}

namespace {
struct UamCompileJob {
  bool vertex = false;
  const std::string* glsl = nullptr;
  std::vector<uint8_t>* dksh = nullptr;
  std::string* log = nullptr;
  bool ok = false;
};

void* UamCompileThreadEntry(void* arg) {
  auto* job = static_cast<UamCompileJob*>(arg);
  uam::Result result =
      uam::compile(job->vertex ? uam::Stage::Vertex : uam::Stage::Fragment, job->glsl->c_str());
  job->ok = result.ok;
  *job->dksh = std::move(result.dksh);
  *job->log = std::move(result.log);
  return nullptr;
}
}  // namespace

bool CompileUamShader(bool vertex_stage, const std::string& glsl,
                      std::vector<uint8_t>& out_dksh, std::string& out_log) {
  std::lock_guard lock(UamCompileMutex());
  EnsureUamInitializedLocked();
  UamCompileJob job;
  job.vertex = vertex_stage;
  job.glsl = &glsl;
  job.dksh = &out_dksh;
  job.log = &out_log;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, kCompilerStackBytes);
  pthread_t thread{};
  const bool started =
      pthread_create(&thread, &attr, &UamCompileThreadEntry, &job) == 0;
  pthread_attr_destroy(&attr);
  if (!started) {
    out_log = "uam compile thread could not start";
    return false;
  }
  pthread_join(thread, nullptr);
  return job.ok;
}

namespace {

// Shader code blocks: DKSH blobs are bump-allocated from blocks of this size.
constexpr uint32_t kCodeBlockSize = 4 * 1024 * 1024;

::gta4::deko3d::ShaderStage ToTranslatorStage(gta4_native::ShaderStage stage) {
  return stage == gta4_native::ShaderStage::kVertex
             ? ::gta4::deko3d::ShaderStage::kVertex
             : ::gta4::deko3d::ShaderStage::kFragment;
}

uam::Stage ToUamStage(::gta4::deko3d::ShaderStage stage) {
  return stage == ::gta4::deko3d::ShaderStage::kVertex ? uam::Stage::Vertex
                                                       : uam::Stage::Fragment;
}

}  // namespace

Deko3DShaderBackend::Deko3DShaderBackend() = default;

Deko3DShaderBackend::~Deko3DShaderBackend() { Shutdown(); }

bool Deko3DShaderBackend::Initialize(DkDevice device, const std::filesystem::path& cache_root) {
  if (!device) return false;
  device_ = device;
  {
    std::lock_guard lock(UamCompileMutex());
    EnsureUamInitializedLocked();
  }
  if (!cache_root.empty()) {
    dksh_cache_ = std::make_unique<::gta4::deko3d::DkshDiskCache>(cache_root / "deko3d_dksh");
  }
  if (!pipeline_cache_) {
    pipeline_cache_ = std::make_unique<::gta4::deko3d::Deko3DPipelineCache>(
        &Deko3DShaderBackend::CreatePipelineThunk, &Deko3DShaderBackend::DestroyPipelineThunk,
        this);
  }
  StartCompilerThread();
  return true;
}

void Deko3DShaderBackend::Shutdown() {
  StopCompilerThread();
  if (pipeline_cache_) {
    pipeline_cache_->Clear();
    pipeline_cache_.reset();
  }
  dksh_cache_.reset();
  dksh_memory_cache_.clear();
  {
    std::lock_guard lock(compiler_mutex_);
    compiled_.clear();
    compiler_pending_.clear();
    compiler_failed_.clear();
    compiler_jobs_.clear();
    precompile_jobs_.clear();
  }
  prebuild_requested_.store(false, std::memory_order_relaxed);
  prebuild_active_.store(false, std::memory_order_relaxed);
  prebuild_done_.store(0, std::memory_order_relaxed);
  prebuild_failed_.store(0, std::memory_order_relaxed);
  {
    std::lock_guard lock(shaders_mutex_);
    shaders_.clear();
    failed_shaders_.clear();
  }
  shader_cache_data_.clear();
  shader_cache_attempted_ = false;
  device_ = nullptr;
}

/*
 * The SPIR-V cache the Vulkan renderer uses (zstd-compressed SMOL-V in
 * LibertyRecompLib/shader/shader_cache.cpp). Decompressed once, lazily.
 */
bool Deko3DShaderBackend::LoadShaderCache() {
  if (!shader_cache_data_.empty()) return true;
  if (shader_cache_attempted_) return false;
  shader_cache_attempted_ = true;
  if (!g_spirvCacheCompressedSize || !g_spirvCacheDecompressedSize) {
    REXLOG_ERROR("[gta4-deko3d] SPIR-V shader cache is empty");
    return false;
  }
  shader_cache_data_.resize(g_spirvCacheDecompressedSize);
  const size_t decompressed =
      ZSTD_decompress(shader_cache_data_.data(), shader_cache_data_.size(),
                      g_compressedSpirvCache, g_spirvCacheCompressedSize);
  if (ZSTD_isError(decompressed) || decompressed != g_spirvCacheDecompressedSize) {
    REXLOG_ERROR("[gta4-deko3d] failed to decompress the SPIR-V shader cache");
    shader_cache_data_.clear();
    return false;
  }
  REXLOG_INFO("[gta4-deko3d] loaded {} cached shaders ({} SPIR-V bytes)",
              g_shaderCacheEntryCount, shader_cache_data_.size());
  return true;
}

bool Deko3DShaderBackend::DecodeCachedSpirv(uint64_t hash, gta4_native::ShaderStage stage,
                                           std::vector<uint32_t>& out_spirv) {
  (void)stage;
  if (!LoadShaderCache()) return false;
  const ShaderCacheEntry* begin = g_shaderCacheEntries;
  const ShaderCacheEntry* end = begin + g_shaderCacheEntryCount;
  const ShaderCacheEntry* entry =
      std::lower_bound(begin, end, hash,
                       [](const ShaderCacheEntry& candidate, uint64_t candidate_hash) {
                         return candidate.hash < candidate_hash;
                       });
  if (entry == end || entry->hash != hash) {
    return false;
  }
  const uint32_t offset = entry->spirvOffset;
  const uint32_t size = entry->spirvSize;
  if (!size || offset > shader_cache_data_.size() || size > shader_cache_data_.size() - offset) {
    return false;
  }
  const uint8_t* smolv_data = shader_cache_data_.data() + offset;
  const size_t decoded_size = smolv::GetDecodedBufferSize(smolv_data, size);
  if (!decoded_size || decoded_size % sizeof(uint32_t)) {
    return false;
  }
  out_spirv.resize(decoded_size / sizeof(uint32_t));
  return smolv::Decode(smolv_data, size, out_spirv.data(), decoded_size);
}

void Deko3DShaderBackend::RegisterShader(uint64_t hash, gta4_native::ShaderStage stage,
                                         const void* bytecode, size_t bytecode_size) {
  {
    std::lock_guard lock(shaders_mutex_);
    if (shaders_.find(hash) != shaders_.end() || failed_shaders_.find(hash) != failed_shaders_.end()) {
      return;
    }
  }
  std::vector<uint32_t> spirv;
  if (bytecode && bytecode_size >= 4 * sizeof(uint32_t)) {
    const auto* words = static_cast<const uint32_t*>(bytecode);
    spirv.assign(words, words + bytecode_size / sizeof(uint32_t));
  } else if (!DecodeCachedSpirv(hash, stage, spirv)) {
    static std::atomic<uint32_t> missing_logs{0};
    const uint32_t count = missing_logs.fetch_add(1, std::memory_order_relaxed);
    if (count < 8 || !(count % 64)) {
      REXLOG_WARN("[gta4-deko3d] no SPIR-V found for shader {:016X} (count={})", hash, count + 1);
    }
    std::lock_guard lock(shaders_mutex_);
    failed_shaders_.insert(hash);
    return;
  }

  // Native adds the shared-constant color output epilogue to every stock
  // pixel shader at registration. Apply the same transform before the Deko3D
  // rewrite so the translated shader consumes SharedConstants.color_output.
  if (stage == gta4_native::ShaderStage::kPixel) {
    std::string epilogue_error;
    auto transformed = gta4_native::AddNativeColorOutputEpilogue(spirv, &epilogue_error);
    if (!transformed) {
      REXLOG_ERROR("[gta4-deko3d] shader {:016X} color output epilogue rejected: {}", hash,
                   epilogue_error);
      std::lock_guard lock(shaders_mutex_);
      failed_shaders_.insert(hash);
      return;
    }
    spirv = std::move(*transformed);
  }

  ::gta4::deko3d::TranslatedShader translated;
  ::gta4::deko3d::ShaderTranslationOptions opts{};
  std::string err;
  if (!translator_.TranslateSpirv(ToTranslatorStage(stage), spirv, opts, translated, &err)) {
    REXLOG_WARN("[gta4-deko3d] shader {:016X} translation failed: {}", hash, err);
    std::lock_guard lock(shaders_mutex_);
    failed_shaders_.insert(hash);
    return;
  }
  translated.spirv_hash = hash;

  const bool fragment = stage == gta4_native::ShaderStage::kPixel;
  {
    std::lock_guard lock(shaders_mutex_);
    shaders_[hash] = std::move(translated);
  }

  // Build the DKSH cache entry for this shader eagerly in the background as a
  // fallback when the one-time stock prebuild did not run (no cache root).
  if (compiler_thread_started_) {
    std::lock_guard lock(compiler_mutex_);
    precompile_jobs_.push_back(PrecompileJob{hash, fragment, 0});
    compiler_cv_.notify_one();
  }
}

void* Deko3DShaderBackend::CreatePipelineThunk(const ::gta4::deko3d::Deko3DPipelineKey& key,
                                               void* user_data) {
  return static_cast<Deko3DShaderBackend*>(user_data)->CreatePipeline(key);
}

void Deko3DShaderBackend::DestroyPipelineThunk(void* pipeline, void* /*user_data*/) {
  delete static_cast<CompiledPipeline*>(pipeline);
}

/*
 * The deko3d variant used here is stateless (no pipeline objects): this
 * compiles the two shaders of the key to DKSH and records them as DkShader
 * objects. BindShadersAndState binds them together with the per-draw state.
 *
 * Runs on the compiler thread only (uam is not thread-safe and needs the big
 * stack).
 */
namespace {
const char* kNullFragmentGlsl = R"GLSL(#version 460
layout(location = 0) out vec4 out_color0;
layout(location = 1) out vec4 out_color1;
layout(location = 2) out vec4 out_color2;
layout(location = 3) out vec4 out_color3;
void main() {
  out_color0 = vec4(0.0);
  out_color1 = vec4(0.0);
  out_color2 = vec4(0.0);
  out_color3 = vec4(0.0);
}
)GLSL";

void FillStageMeta(const ::gta4::deko3d::TranslatedShader& shader, Deko3DStageShaderMeta& out) {
  out.ubo_bank_mask = shader.ubo_bank_mask;
  out.bank_used_bytes = shader.bank_used_bytes;
  out.size_ubo_bytes = shader.size_ubo_bytes;
  out.tex_2d_count = shader.tex_2d_count;
  out.tex_cube_count = shader.tex_cube_count;
  out.tex_unit_count = shader.tex_unit_count;
  out.stage_tex_2d = shader.stage_tex_2d;
  out.stage_tex_cube = shader.stage_tex_cube;
  out.uses_texture_size_2d = shader.uses_texture_size_2d;
  out.color_output_mask = shader.color_output_mask;
  out.vertex_inputs = shader.vertex_inputs;
}
}  // namespace

Deko3DShaderBackend::CompiledPipeline::~CompiledPipeline() {
  for (DkMemBlock block : code_blocks) {
    if (block) dkMemBlockDestroy(block);
  }
  code_blocks.clear();
}

bool Deko3DShaderBackend::EnsureStageDksh(const ::gta4::deko3d::TranslatedShader& shader,
                                          uint32_t specialization, std::vector<uint8_t>& out_dksh,
                                          std::string& out_log) {
  (void)specialization;
  const std::string glsl =
      ::gta4::deko3d::Deko3DShaderTranslator::BuildVariantGlsl(shader, {});
  const uint64_t hash = ::gta4::deko3d::Deko3DShaderTranslator::HashString(glsl);
  if (auto mem_it = dksh_memory_cache_.find(hash); mem_it != dksh_memory_cache_.end()) {
    out_dksh = mem_it->second;
    return true;
  }
  if (dksh_cache_ && dksh_cache_->Lookup(hash, out_dksh)) {
    if (!stock_prebuild_running_ && dksh_memory_cache_.size() < 256) {
      dksh_memory_cache_.emplace(hash, out_dksh);
    }
    return true;
  }
  const auto compile_start = std::chrono::steady_clock::now();
  uam::Result result;
  {
    std::lock_guard lock(UamCompileMutex());
    EnsureUamInitializedLocked();
    // Single-pass compile: the draw path waits for pipelines it needs, so keep
    // each miss short (about a quarter of the full CompileBest time).
    result = uam::compileFast(ToUamStage(shader.stage), glsl.c_str());
  }
  const auto compile_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - compile_start)
                              .count();
  static std::atomic<uint32_t> compiled_logs{0};
  const uint32_t index = compiled_logs.fetch_add(1, std::memory_order_relaxed) + 1;
  if (!result.ok) {
    out_log = result.log;
    static std::atomic<uint32_t> failure_dumps{0};
    const uint32_t dump_index = failure_dumps.fetch_add(1, std::memory_order_relaxed) + 1;
    if (dump_index <= 8) {
      char base[64];
      std::snprintf(base, sizeof(base), "/switch/gta4nx/fail_%016llx",
                    static_cast<unsigned long long>(shader.spirv_hash));
      std::string glsl_path = std::string(base) + ".glsl";
      if (FILE* gf = std::fopen(glsl_path.c_str(), "wb")) {
        std::fwrite(glsl.data(), 1, glsl.size(), gf);
        std::fclose(gf);
      }
      std::string log_path = std::string(base) + ".log";
      if (FILE* lf = std::fopen(log_path.c_str(), "wb")) {
        std::fprintf(lf, "stage=%d hash=%016llx spec=%u\n%s\n",
                     int(ToUamStage(shader.stage)),
                     static_cast<unsigned long long>(shader.spirv_hash), specialization,
                     result.log.c_str());
        std::fclose(lf);
      }
    }
    std::fprintf(stderr,
                 "[gta4-deko3d] uam compile FAILED #%u stage=%d hash=%016llx ms=%lld log=%s\n",
                 index, int(ToUamStage(shader.stage)),
                 static_cast<unsigned long long>(shader.spirv_hash), compile_ms,
                 result.log.substr(0, 200).c_str());
    return false;
  }
  out_dksh = std::move(result.dksh);
  if (dksh_cache_) {
    dksh_cache_->Store(hash, out_dksh);
  }
  if (!stock_prebuild_running_ && dksh_memory_cache_.size() < 256) {
    dksh_memory_cache_.emplace(hash, out_dksh);
  }
  if (index <= 8 || !(index % 32)) {
    std::fprintf(stderr,
                 "[gta4-deko3d] shader compiled #%u stage=%d hash=%016llx spec=%u ms=%lld\n",
                 index, int(ToUamStage(shader.stage)),
                 static_cast<unsigned long long>(shader.spirv_hash), specialization, compile_ms);
  }
  return true;
}

void Deko3DShaderBackend::RunPrecompile(const PrecompileJob& job) {
  ::gta4::deko3d::TranslatedShader shader;
  {
    std::lock_guard lock(shaders_mutex_);
    const auto it = shaders_.find(job.hash);
    if (it == shaders_.end()) return;
    shader = it->second;
  }
  if (shader.glsl_source.empty()) return;
  std::vector<uint8_t> dksh;
  std::string log;
  EnsureStageDksh(shader, job.specialization, dksh, log);
}

std::unique_ptr<Deko3DShaderBackend::CompiledPipeline>
Deko3DShaderBackend::BuildPipelineObjects(const ::gta4::deko3d::Deko3DPipelineKey& key,
                                         const ::gta4::deko3d::TranslatedShader& vs,
                                         const ::gta4::deko3d::TranslatedShader& ps,
                                         bool null_fragment,
                                         const std::vector<uint8_t>& vs_dksh,
                                         const std::vector<uint8_t>& ps_dksh) {
  auto pipeline = std::make_unique<CompiledPipeline>();
  auto make_shader = [this, &pipeline](const std::vector<uint8_t>& dksh, DkShader* out) -> bool {
    const uint32_t size = uint32_t(dksh.size());
    if (!size) return false;
    const uint32_t aligned =
        (size + DK_SHADER_CODE_UNUSABLE_SIZE + DK_MEMBLOCK_ALIGNMENT - 1) /
        DK_MEMBLOCK_ALIGNMENT * DK_MEMBLOCK_ALIGNMENT;
    DkMemBlockMaker block_maker;
    dkMemBlockMakerDefaults(&block_maker, device_, aligned);
    block_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached |
                        DkMemBlockFlags_Code;
    DkMemBlock block = dkMemBlockCreate(&block_maker);
    if (!block) return false;
    std::memcpy(dkMemBlockGetCpuAddr(block), dksh.data(), size);
    DkShaderMaker shader_maker;
    dkShaderMakerDefaults(&shader_maker, block, 0);
    dkShaderInitialize(out, &shader_maker);
    if (!dkShaderIsValid(out)) {
      dkMemBlockDestroy(block);
      return false;
    }
    pipeline->code_blocks.push_back(block);
    return true;
  };
  if (!make_shader(vs_dksh, &pipeline->vertex) ||
      !make_shader(ps_dksh, &pipeline->fragment)) {
    return nullptr;
  }
  FillStageMeta(vs, pipeline->vertex_meta);
  if (null_fragment) {
    pipeline->fragment_meta = {};
    pipeline->fragment_meta.stage_tex_2d.fill(0xFF);
    pipeline->fragment_meta.stage_tex_cube.fill(0xFF);
    pipeline->fragment_meta.color_output_mask = 0x0F;
  } else {
    FillStageMeta(ps, pipeline->fragment_meta);
  }
  code_epoch_.fetch_add(1, std::memory_order_release);
  return pipeline;
}

Deko3DShaderBackend::CompiledPipeline* Deko3DShaderBackend::CreatePipeline(
    const ::gta4::deko3d::Deko3DPipelineKey& key) {
  ::gta4::deko3d::TranslatedShader vs;
  ::gta4::deko3d::TranslatedShader ps;
  const bool null_fragment = key.fragment_shader_hash == 0;
  {
    std::lock_guard lock(shaders_mutex_);
    const auto vs_it = shaders_.find(key.vertex_shader_hash);
    if (vs_it == shaders_.end()) return nullptr;
    vs = vs_it->second;
    if (null_fragment) {
      ps.stage = ::gta4::deko3d::ShaderStage::kFragment;
      ps.glsl_source = kNullFragmentGlsl;
    } else {
      const auto ps_it = shaders_.find(key.fragment_shader_hash);
      if (ps_it == shaders_.end()) return nullptr;
      ps = ps_it->second;
    }
  }
  if (vs.glsl_source.empty() || ps.glsl_source.empty()) {
    return nullptr;
  }
  std::vector<uint8_t> vs_dksh;
  std::vector<uint8_t> ps_dksh;
  std::string vs_log;
  std::string ps_log;
  if (!EnsureStageDksh(vs, 0, vs_dksh, vs_log)) {
    REXLOG_WARN("[gta4-deko3d] uam vertex compile failed {:016X}: {}", key.vertex_shader_hash,
                vs_log);
    return nullptr;
  }
  if (!EnsureStageDksh(ps, 0, ps_dksh, ps_log)) {
    REXLOG_WARN("[gta4-deko3d] uam fragment compile failed {:016X}: {}",
                key.fragment_shader_hash, ps_log);
    return nullptr;
  }
  auto pipeline = BuildPipelineObjects(key, vs, ps, null_fragment, vs_dksh, ps_dksh);
  return pipeline.release();
}

Deko3DShaderBackend::CompiledPipeline* Deko3DShaderBackend::TryCreatePipelineFromDisk(
    const ::gta4::deko3d::Deko3DPipelineKey& key) {
  if (!dksh_cache_) return nullptr;
  ::gta4::deko3d::TranslatedShader vs;
  ::gta4::deko3d::TranslatedShader ps;
  const bool null_fragment = key.fragment_shader_hash == 0;
  {
    std::lock_guard lock(shaders_mutex_);
    const auto vs_it = shaders_.find(key.vertex_shader_hash);
    if (vs_it == shaders_.end()) return nullptr;
    vs = vs_it->second;
    if (null_fragment) {
      ps.stage = ::gta4::deko3d::ShaderStage::kFragment;
      ps.glsl_source = kNullFragmentGlsl;
    } else {
      const auto ps_it = shaders_.find(key.fragment_shader_hash);
      if (ps_it == shaders_.end()) return nullptr;
      ps = ps_it->second;
    }
  }
  if (vs.glsl_source.empty() || ps.glsl_source.empty()) return nullptr;
  auto load = [this](const ::gta4::deko3d::TranslatedShader& shader,
                     std::vector<uint8_t>& out) -> bool {
    const std::string glsl = ::gta4::deko3d::Deko3DShaderTranslator::BuildVariantGlsl(shader, {});
    const uint64_t hash = ::gta4::deko3d::Deko3DShaderTranslator::HashString(glsl);
    return dksh_cache_->Lookup(hash, out);
  };
  std::vector<uint8_t> vs_dksh;
  std::vector<uint8_t> ps_dksh;
  if (!load(vs, vs_dksh) || !load(ps, ps_dksh)) return nullptr;
  auto pipeline = BuildPipelineObjects(key, vs, ps, null_fragment, vs_dksh, ps_dksh);
  return pipeline.release();
}

void Deko3DShaderBackend::StartStockPrebuild() {
  if (!compiler_thread_started_) return;
  prebuild_total_.store(uint32_t(g_shaderCacheEntryCount), std::memory_order_relaxed);
  prebuild_done_.store(0, std::memory_order_relaxed);
  prebuild_failed_.store(0, std::memory_order_relaxed);
  prebuild_active_.store(true, std::memory_order_release);
  prebuild_requested_.store(true, std::memory_order_release);
  { std::lock_guard lock(compiler_mutex_); }
  compiler_cv_.notify_one();
}

void Deko3DShaderBackend::RunStockPrebuild() {
  stock_prebuild_running_ = true;
  const uint32_t total = prebuild_total_.load(std::memory_order_relaxed);
  if (!LoadShaderCache()) {
    prebuild_failed_.store(total, std::memory_order_relaxed);
    prebuild_done_.store(total, std::memory_order_relaxed);
    stock_prebuild_running_ = false;
    prebuild_active_.store(false, std::memory_order_release);
    return;
  }
  {
    ::gta4::deko3d::TranslatedShader ps;
    ps.stage = ::gta4::deko3d::ShaderStage::kFragment;
    ps.glsl_source = kNullFragmentGlsl;
    std::vector<uint8_t> blob;
    std::string log;
    EnsureStageDksh(ps, 0, blob, log);
  }
  for (size_t i = 0; i < g_shaderCacheEntryCount; ++i) {
    const uint64_t hash = g_shaderCacheEntries[i].hash;
    std::vector<uint32_t> spirv;
    if (!DecodeCachedSpirv(hash, gta4_native::ShaderStage::kVertex, spirv)) {
      prebuild_failed_.fetch_add(1, std::memory_order_relaxed);
      prebuild_done_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    uint32_t execution_model = UINT32_MAX;
    for (size_t w = 5; w < spirv.size();) {
      const uint32_t count = spirv[w] >> 16;
      const uint16_t op = uint16_t(spirv[w] & 0xFFFFu);
      if (!count || w + count > spirv.size()) break;
      if (op == 15 && count >= 2) {
        execution_model = spirv[w + 1];
        break;
      }
      w += count;
    }
    if (execution_model != 0 && execution_model != 4) {
      prebuild_failed_.fetch_add(1, std::memory_order_relaxed);
      prebuild_done_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    const bool fragment = execution_model == 4;
    if (fragment) {
      std::string epilogue_error;
      auto transformed = gta4_native::AddNativeColorOutputEpilogue(spirv, &epilogue_error);
      if (!transformed) {
        prebuild_failed_.fetch_add(1, std::memory_order_relaxed);
        prebuild_done_.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      spirv = std::move(*transformed);
    }
    ::gta4::deko3d::TranslatedShader translated;
    ::gta4::deko3d::ShaderTranslationOptions opts{};
    std::string err;
    if (!translator_.TranslateSpirv(
            fragment ? ::gta4::deko3d::ShaderStage::kFragment
                     : ::gta4::deko3d::ShaderStage::kVertex,
            spirv, opts, translated, &err)) {
      prebuild_failed_.fetch_add(1, std::memory_order_relaxed);
      prebuild_done_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    translated.spirv_hash = hash;
    std::vector<uint8_t> blob;
    std::string log;
    if (!EnsureStageDksh(translated, 0, blob, log)) {
      prebuild_failed_.fetch_add(1, std::memory_order_relaxed);
    }
    const uint32_t done = prebuild_done_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!(done % 100)) {
      std::fprintf(stderr, "[gta4-deko3d] stock prebuild %u/%u failed=%u\n", done, total,
                   prebuild_failed_.load(std::memory_order_relaxed));
    }
  }
  dksh_memory_cache_.clear();
  stock_prebuild_running_ = false;
  prebuild_active_.store(false, std::memory_order_release);
}

bool Deko3DShaderBackend::BindShadersAndState(DkCmdBuf cmd, uint64_t vs_hash, uint64_t ps_hash,
                                              uint32_t specialization_value,
                                              Deko3DBoundShaderInfo* out_info) {
  ::gta4::deko3d::Deko3DPipelineKey key{};
  key.vertex_shader_hash = vs_hash;
  key.fragment_shader_hash = ps_hash;
  // Alpha testing is a runtime SharedConstants word now, so every pipeline has
  // a single specialization-independent form.
  key.specialization_mask = 0;
  (void)specialization_value;
  const uint64_t key_hash = key.Hash();

  std::shared_ptr<CompiledPipeline> ready;
  {
    std::lock_guard lock(compiler_mutex_);
    const auto it = compiled_.find(key_hash);
    if (it != compiled_.end()) ready = it->second;
  }
  if (!ready) {
    // The stock prebuild wrote every shader to the disk cache; load the two
    // small DKSH blobs right here so a new pipeline never stalls a frame.
    CompiledPipeline* fresh = TryCreatePipelineFromDisk(key);
    if (fresh) {
      std::shared_ptr<CompiledPipeline> owned(fresh);
      std::lock_guard lock(compiler_mutex_);
      auto [it, inserted] = compiled_.emplace(key_hash, owned);
      ready = inserted ? owned : it->second;
    }
  }
  if (!ready) {
    std::unique_lock lock(compiler_mutex_);
    auto it = compiled_.find(key_hash);
    if (it != compiled_.end()) {
      ready = it->second;
    } else if (!compiler_failed_.contains(key_hash) && compiler_thread_started_ &&
               !compiler_stop_) {
      auto pending_it = compiler_pending_.find(key_hash);
      if (pending_it == compiler_pending_.end() || !pending_it->second) {
        compiler_pending_[key_hash] = true;
        compiler_jobs_.push_back(key);
        compiler_cv_.notify_one();
      }
      compiler_cv_.wait(lock, [this, key_hash]() {
        return compiled_.find(key_hash) != compiled_.end() ||
               compiler_failed_.contains(key_hash) || compiler_stop_;
      });
      auto done = compiled_.find(key_hash);
      if (done != compiled_.end()) ready = done->second;
    }
  }
  if (!ready) return false;
  const DkShader* stages[2] = {&ready->vertex, &ready->fragment};
  dkCmdBufBindShaders(cmd, DkStageFlag_Vertex | DkStageFlag_Fragment, stages, 2);
  if (out_info) {
    out_info->vertex = ready->vertex_meta;
    out_info->fragment = ready->fragment_meta;
    out_info->code_epoch = code_epoch_.load(std::memory_order_acquire);
  }
  return true;
}

// --- compiler thread -------------------------------------------------------

void Deko3DShaderBackend::StartCompilerThread() {
  if (compiler_thread_started_) return;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, kCompilerStackBytes);
  compiler_thread_started_ =
      pthread_create(&compiler_thread_, &attr, &Deko3DShaderBackend::CompilerThreadEntry, this) ==
      0;
  if (!compiler_thread_started_) {
    REXLOG_ERROR("[gta4-deko3d] compiler thread could not start");
  }
  pthread_attr_destroy(&attr);
}

void Deko3DShaderBackend::StopCompilerThread() {
  if (!compiler_thread_started_) return;
  {
    std::lock_guard lock(compiler_mutex_);
    compiler_stop_ = true;
  }
  compiler_cv_.notify_all();
  pthread_join(compiler_thread_, nullptr);
  compiler_thread_started_ = false;
  compiler_stop_ = false;
}

void* Deko3DShaderBackend::CompilerThreadEntry(void* arg) {
  static_cast<Deko3DShaderBackend*>(arg)->CompilerLoop();
  return nullptr;
}

void Deko3DShaderBackend::CompilerLoop() {
  for (;;) {
    ::gta4::deko3d::Deko3DPipelineKey key;
    PrecompileJob precompile;
    bool has_pipeline = false;
    bool run_prebuild = false;
    {
      std::unique_lock lock(compiler_mutex_);
      compiler_cv_.wait(lock, [this] {
        return compiler_stop_ || prebuild_requested_.load(std::memory_order_acquire) ||
               !compiler_jobs_.empty() || !precompile_jobs_.empty();
      });
      if (compiler_stop_) break;
      if (prebuild_requested_.exchange(false, std::memory_order_acq_rel)) {
        run_prebuild = true;
      } else if (!compiler_jobs_.empty()) {
        key = compiler_jobs_.front();
        compiler_jobs_.pop_front();
        has_pipeline = true;
      } else {
        precompile = precompile_jobs_.front();
        precompile_jobs_.pop_front();
      }
    }
    if (run_prebuild) {
      RunStockPrebuild();
      std::lock_guard lock(compiler_mutex_);
      compiler_cv_.notify_all();
      continue;
    }
    if (!has_pipeline) {
      RunPrecompile(precompile);
      continue;
    }
    const auto compile_start = std::chrono::steady_clock::now();
    CompiledPipeline* pipeline = CreatePipeline(key);
    const auto compile_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - compile_start)
                                .count();
    static std::atomic<uint32_t> pipeline_logs{0};
    const uint32_t pipeline_index =
        pipeline_logs.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pipeline && (pipeline_index <= 24 || !(pipeline_index % 32))) {
      REXLOG_INFO("[gta4-deko3d] pipeline ready vs={:016X} ps={:016X} count={}",
                  key.vertex_shader_hash, key.fragment_shader_hash, pipeline_index);
      std::fprintf(stderr,
                   "[gta4-deko3d] pipeline ready #%u vs=%016llx ps=%016llx ms=%lld\n",
                   pipeline_index, static_cast<unsigned long long>(key.vertex_shader_hash),
                   static_cast<unsigned long long>(key.fragment_shader_hash), compile_ms);
    } else if (!pipeline) {
      std::fprintf(stderr,
                   "[gta4-deko3d] pipeline FAILED #%u vs=%016llx ps=%016llx ms=%lld\n",
                   pipeline_index, static_cast<unsigned long long>(key.vertex_shader_hash),
                   static_cast<unsigned long long>(key.fragment_shader_hash), compile_ms);
    }
    {
      std::lock_guard lock(compiler_mutex_);
      compiler_pending_[key.Hash()] = false;
      if (pipeline) {
        compiled_[key.Hash()] = std::shared_ptr<CompiledPipeline>(pipeline);
      } else {
        compiler_failed_.insert(key.Hash());
      }
      compiler_cv_.notify_all();
    }
  }
}
}  // namespace rex::graphics::gta4_deko3d
