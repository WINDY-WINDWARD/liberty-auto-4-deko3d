#pragma once
/**
 * @file    gta4-deko3d/graphics/deko3d_shader_backend.h
 * @brief   Concrete IDeko3DShaderBackend bridging gta4-deko3d/graphics to gta4-deko3d/shaders.
 */

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "deko3d_graphics_system.h"
#include "../shaders/deko3d_descriptor_binder.h"
#include "../shaders/deko3d_pipeline_cache.h"
#include "../shaders/deko3d_shader_translator.h"

namespace rex::graphics::gta4_deko3d {

class Deko3DShaderBackend final : public IDeko3DShaderBackend {
 public:
  Deko3DShaderBackend();
  ~Deko3DShaderBackend() override;

  bool Initialize(DkDevice device, const std::filesystem::path& cache_root) override;
  void Shutdown() override;

  void RegisterShader(uint64_t hash, gta4_native::ShaderStage stage,
                      const void* bytecode, size_t bytecode_size) override;

  bool BindShadersAndState(DkCmdBuf cmd, uint64_t vs_hash, uint64_t ps_hash,
                           uint32_t specialization_value,
                           Deko3DBoundShaderInfo* out_info) override;
  uint64_t ShaderCodeEpoch() const override {
    return code_epoch_.load(std::memory_order_acquire);
  }
  void StartStockPrebuild() override;
  uint32_t StockPrebuildTotal() const override {
    return prebuild_total_.load(std::memory_order_relaxed);
  }
  uint32_t StockPrebuildDone() const override {
    return prebuild_done_.load(std::memory_order_relaxed);
  }
  uint32_t StockPrebuildFailed() const override {
    return prebuild_failed_.load(std::memory_order_relaxed);
  }
  bool StockPrebuildActive() const override {
    return prebuild_active_.load(std::memory_order_acquire);
  }

  ::gta4::deko3d::Deko3DDescriptorBinder& descriptor_binder() { return descriptor_binder_; }

 private:
  // One shader pair, compiled on the compiler thread and kept for the
  // lifetime of the backend.
  struct CompiledPipeline {
    ~CompiledPipeline();
    DkShader vertex{};
    DkShader fragment{};
    std::vector<DkMemBlock> code_blocks;
    Deko3DStageShaderMeta vertex_meta;
    Deko3DStageShaderMeta fragment_meta;
  };

  struct PrecompileJob {
    uint64_t hash = 0;
    bool fragment = false;
    uint32_t specialization = 0;
  };

  static void* CreatePipelineThunk(const ::gta4::deko3d::Deko3DPipelineKey& key, void* user_data);
  static void DestroyPipelineThunk(void* pipeline, void* user_data);

  bool LoadShaderCache();
  bool DecodeCachedSpirv(uint64_t hash, gta4_native::ShaderStage stage,
                         std::vector<uint32_t>& out_spirv);
  CompiledPipeline* CreatePipeline(const ::gta4::deko3d::Deko3DPipelineKey& key);
  // Thread-safe fast path: builds a pipeline from DKSH files already in the
  // disk cache without invoking uam (used after stock prebuild).
  CompiledPipeline* TryCreatePipelineFromDisk(const ::gta4::deko3d::Deko3DPipelineKey& key);
  std::unique_ptr<CompiledPipeline> BuildPipelineObjects(
      const ::gta4::deko3d::Deko3DPipelineKey& key,
      const ::gta4::deko3d::TranslatedShader& vs,
      const ::gta4::deko3d::TranslatedShader& ps, bool null_fragment,
      const std::vector<uint8_t>& vs_dksh, const std::vector<uint8_t>& ps_dksh);
  void RunStockPrebuild();
  // Compiler-thread only: returns the DKSH for one shader variant, using the
  // in-memory cache, disk cache, or uam compileFast in that order.
  bool EnsureStageDksh(const ::gta4::deko3d::TranslatedShader& shader,
                       uint32_t specialization, std::vector<uint8_t>& out_dksh,
                       std::string& out_log);
  void RunPrecompile(const PrecompileJob& job);

  // uam is single-threaded and needs a stack of about 8 MB, so all GLSL
  // compilation happens on one dedicated thread.
  void StartCompilerThread();
  void StopCompilerThread();
  void CompilerLoop();
  static void* CompilerThreadEntry(void* arg);

  DkDevice device_ = nullptr;
  ::gta4::deko3d::Deko3DShaderTranslator translator_;
  std::unique_ptr<::gta4::deko3d::DkshDiskCache> dksh_cache_;
  // Compiled DKSH keyed by GLSL hash, reused across pipelines in one process
  // (compiler thread only).
  std::unordered_map<uint64_t, std::vector<uint8_t>> dksh_memory_cache_;
  std::unique_ptr<::gta4::deko3d::Deko3DPipelineCache> pipeline_cache_;
  ::gta4::deko3d::Deko3DDescriptorBinder descriptor_binder_;

  std::mutex shaders_mutex_;
  std::unordered_map<uint64_t, ::gta4::deko3d::TranslatedShader> shaders_;
  std::unordered_set<uint64_t> failed_shaders_;

  // Decompressed SPIR-V cache (see LibertyRecompLib/shader/shader_cache.h).
  std::vector<uint8_t> shader_cache_data_;
  bool shader_cache_attempted_ = false;

  // Compiler thread state: jobs in, finished pipelines out.
  pthread_t compiler_thread_{};
  bool compiler_thread_started_ = false;
  bool compiler_stop_ = false;
  std::mutex compiler_mutex_;
  std::condition_variable compiler_cv_;
  std::deque<::gta4::deko3d::Deko3DPipelineKey> compiler_jobs_;
  std::deque<PrecompileJob> precompile_jobs_;
  std::unordered_map<uint64_t, std::shared_ptr<CompiledPipeline>> compiled_;
  std::unordered_map<uint64_t, bool> compiler_pending_;
  std::unordered_set<uint64_t> compiler_failed_;
  std::atomic<uint64_t> code_epoch_{1};
  std::atomic<bool> prebuild_requested_{false};
  std::atomic<bool> prebuild_active_{false};
  std::atomic<uint32_t> prebuild_total_{0};
  std::atomic<uint32_t> prebuild_done_{0};
  std::atomic<uint32_t> prebuild_failed_{0};
  bool stock_prebuild_running_ = false;
};

}  // namespace rex::graphics::gta4_deko3d
