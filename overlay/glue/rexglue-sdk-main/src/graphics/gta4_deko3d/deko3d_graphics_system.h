#pragma once
/**
 * @file    gta4-deko3d/graphics/deko3d_graphics_system.h
 * @brief   Native Deko3D implementation of rex::system::IGraphicsSystem for GTA IV Switch.
 */

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include <deko3d.h>
#include <plume_deko3d.h>
#include <rex/graphics/gta4_native/title_commands.h>
#include <rex/system/interfaces/graphics.h>
#include <rex/ui/graphics_provider.h>
#include <rex/ui/presenter.h>

#include "shaders/deko3d_shader_translator.h"

namespace rex::graphics::gta4_deko3d {

// Metadata copied out from a translated shader for the runtime.
struct Deko3DStageShaderMeta {
  uint8_t ubo_bank_mask = 0;
  std::array<uint32_t, 3> bank_used_bytes{};
  uint32_t size_ubo_bytes = 0;
  uint8_t tex_2d_count = 0;
  uint8_t tex_cube_count = 0;
  uint8_t tex_unit_count = 0;
  std::array<uint8_t, 26> stage_tex_2d{};
  std::array<uint8_t, 26> stage_tex_cube{};
  bool uses_texture_size_2d = false;
  uint8_t color_output_mask = 0;
  std::vector<gta4::deko3d::ShaderVertexInput> vertex_inputs;
};

struct Deko3DBoundShaderInfo {
  Deko3DStageShaderMeta vertex;
  Deko3DStageShaderMeta fragment;
  uint64_t code_epoch = 0;
};

// Interface implemented by gta4-deko3d/shaders/ for compiling & binding
// Xenos shaders and pipelines onto DkCmdBuf.
class IDeko3DShaderBackend {
 public:
  virtual ~IDeko3DShaderBackend() = default;
  virtual bool Initialize(DkDevice device, const std::filesystem::path& cache_root) = 0;
  virtual void Shutdown() = 0;
  virtual void RegisterShader(uint64_t hash, gta4_native::ShaderStage stage,
                              const void* bytecode, size_t bytecode_size) = 0;
  // Returns true only when the shader pair is compiled, bound and a draw can
  // follow. False means the pair is still compiling (queued) or failed.
  // specialization_value is the pixel alpha-test specialization constant.
  virtual bool BindShadersAndState(DkCmdBuf cmd, uint64_t vs_hash, uint64_t ps_hash,
                                   uint32_t specialization_value,
                                   Deko3DBoundShaderInfo* out_info) = 0;
  virtual uint64_t ShaderCodeEpoch() const = 0;

  // One-time stock shader cache build (runs on the compiler thread while the
  // wait screen is visible; progress is polled through the atomics).
  virtual void StartStockPrebuild() = 0;
  virtual uint32_t StockPrebuildTotal() const = 0;
  virtual uint32_t StockPrebuildDone() const = 0;
  virtual uint32_t StockPrebuildFailed() const = 0;
  virtual bool StockPrebuildActive() const = 0;
};

class Deko3DGraphicsSystem final : public system::IGraphicsSystem {
 public:
  Deko3DGraphicsSystem();
  ~Deko3DGraphicsSystem() override;

  X_STATUS SetupPresentation(ui::WindowedAppContext* app_context) override;
  X_STATUS SetupGuestGpu(runtime::FunctionDispatcher* function_dispatcher,
                         system::KernelState* kernel_state) override;

  bool has_presentation() const override;
  ui::GraphicsProvider* provider() const override;
  ui::Presenter* presenter() const override;

  uint32_t GetTitleCommandAbi(uint32_t title_id) const override;
  bool SubmitTitleCommand(uint32_t title_id, uint32_t abi_version, const void* command,
                          size_t command_size) override;
  bool ExecuteTitleCommand(uint32_t title_id, uint32_t abi_version, const void* command,
                           size_t command_size, void* result, size_t result_size) override;

  void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                               bool blocking) override;
  void Shutdown() override;

  void SetShaderBackend(std::unique_ptr<IDeko3DShaderBackend> shader_backend);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rex::graphics::gta4_deko3d
