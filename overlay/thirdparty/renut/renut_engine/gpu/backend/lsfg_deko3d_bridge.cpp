/**
 * @file    renut_engine/gpu/backend/lsfg_deko3d_bridge.cpp
 * @brief   LSFG-Deko3D frame-generation bridge for GTA IV Switch.
 *
 * Adapted from gtav-nx renut_engine/gpu/backend/lsfg_present.cpp for
 * rex::ui::deko3d::Deko3DPresenter and /switch/gta4nx/lsfg shader caches.
 */

#include "renut_engine/gpu/backend/lsfg_deko3d_bridge.h"

#include "lsfg_order.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <deko3d.h>
#include <lsfg/backend/binding.hpp>
#include <lsfg/backend/cache_load.hpp>
#include <lsfg/backend/layout.hpp>
#include <lsfg/backend/schedule.hpp>
#include <lsfg/common/cache_format.hpp>
#include <lsfg/common/dksh.hpp>
#include <lsfg/common/error.hpp>
#include <lsfg/common/image_graph.hpp>
#include <plume_deko3d.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>

#if REX_PLATFORM_SWITCH
#include <switch.h>
#endif

REXCVAR_DEFINE_INT32(deko3d_lsfg_mode, 0, "GTA4/Deko3D",
                     "LSFG-Deko3D frame generation (x2): 0 off, 1 target 30->60, 2 25->50, 3 20->40.")
    .range(0, 3);
REXCVAR_DEFINE_BOOL(deko3d_lsfg_performance, true, "GTA4/Deko3D",
                    "Use LSFG light (performance) network.");
REXCVAR_DEFINE_INT32(deko3d_lsfg_flow, 4, "GTA4/Deko3D",
                     "LSFG optical flow scale divisor (1, 2 or 4).")
    .range(1, 4);
REXCVAR_DEFINE_STRING(deko3d_lsfg_folder, "sdmc:/config/lsfg", "GTA4/Deko3D",
                      "Shared LSFG shader cache root (<folder>/Cache/Deko3D/{Performance,Quality}); "
                      "falls back to sdmc:/switch/gta4nx/lsfg/Cache.");
REXCVAR_DEFINE_INT32(deko3d_lsfg_max_height, 540, "GTA4/Deko3D",
                     "Maximum internal height for LSFG optical flow/generation (quarter flow needs >= 500).")
    .range(360, 1080);
REXCVAR_DEFINE_INT32(deko3d_lsfg_boot_mode, 1, "GTA4/Deko3D",
                     "Boot LSFG mode before perf_menu.ini overrides it (0 = off, 1-3 = modes).")
    .range(0, 3);

namespace renut::gpu::lsfg_bridge {
namespace {

namespace backend = ::lsfg::backend;
namespace graph = ::lsfg::graph;

constexpr uint32_t kDescriptorSize = sizeof(DkImageDescriptor);
constexpr uint64_t kMemoryBudget = 128ull * 1024 * 1024;
constexpr uint32_t kMaxGens = 2;
constexpr uint32_t kSlices = 4;
constexpr uint32_t kSliceSize = 256u * 1024u;
constexpr double kRefreshNs = 1e9 / 60.0;

uint32_t AlignUp(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }

DkImageFormat FormatOf(graph::Format format) {
  switch (format) {
    case graph::Format::rgba8:
      return DkImageFormat_RGBA8_Unorm;
    case graph::Format::r8:
      return DkImageFormat_R8_Unorm;
    case graph::Format::rgba16f:
      return DkImageFormat_RGBA16_Float;
  }
  return DkImageFormat_None;
}

void DescribeSampler(uint32_t index, DkSampler* sampler) {
  dkSamplerDefaults(sampler);
  sampler->minFilter = DkFilter_Linear;
  sampler->magFilter = DkFilter_Linear;
  sampler->mipFilter = DkMipFilter_Linear;
  const bool edge = index == uint32_t(graph::Sampler::edge) ||
                    index == backend::introduced_sampler;
  for (DkWrapMode& mode : sampler->wrapMode) {
    mode = edge ? DkWrapMode_ClampToEdge : DkWrapMode_ClampToBorder;
  }
  if (index == uint32_t(graph::Sampler::border_white)) {
    for (auto& channel : sampler->borderColor) {
      channel.value_f = 1.0f;
    }
  }
}

uint64_t NowNs() {
#if REX_PLATFORM_SWITCH
  return armTicksToNs(armGetSystemTick());
#else
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
#endif
}

struct Block {
  DkMemBlock block = nullptr;
  DkMemBlockMaker maker{};

  Block(DkDevice dev, uint32_t size, uint32_t flags) {
    dkMemBlockMakerDefaults(&maker, dev, AlignUp(std::max(size, 4096u), 4096u));
    maker.flags = flags;
    block = dkMemBlockCreate(&maker);
    if (!block) throw std::runtime_error("dkMemBlockCreate failed");
  }
  ~Block() {
    if (block) dkMemBlockDestroy(block);
  }
  Block(const Block&) = delete;
  Block& operator=(const Block&) = delete;

  DkGpuAddr gpu() const { return dkMemBlockGetGpuAddr(block); }
  void* cpu() const { return dkMemBlockGetCpuAddr(block); }
};

struct OwnImage {
  std::unique_ptr<Block> mem;
  DkImage image{};
  uint32_t w = 0, h = 0;

  OwnImage(DkDevice dev, uint32_t width, uint32_t height,
           DkImageFormat fmt = DkImageFormat_RGBA8_Unorm)
      : w(width), h(height) {
    DkImageLayoutMaker m;
    dkImageLayoutMakerDefaults(&m, dev);
    m.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine |
              (fmt == DkImageFormat_RGBA8_Unorm ? uint32_t(DkImageFlags_UsageLoadStore) : 0u);
    m.format = fmt;
    m.dimensions[0] = width;
    m.dimensions[1] = height;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &m);
    mem = std::make_unique<Block>(
        dev, uint32_t(dkImageLayoutGetSize(&layout)),
        DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit);
    dkImageInitialize(&image, &layout, mem->block, 0);
  }
};

class FrameGen {
 public:
  FrameGen(DkDevice dev, uint32_t width, uint32_t height, uint32_t flow_div,
           bool performance, uint32_t gens)
      : device_(dev), w_(width), h_(height) {
    config_.performance = performance;
    config_.generated_frames = std::clamp(gens, 1u, graph::max_generated_frames);
    config_.flow_numerator = 1;
    config_.flow_denominator = flow_div >= 3 ? 4u : flow_div >= 2 ? 2u : 1u;

    const char* mode = performance ? "/Performance" : "/Quality";
    const std::string shared = REXCVAR_GET(deko3d_lsfg_folder);
    ::lsfg::ErrorCode load_res{};
    bool read = false;
    if (!shared.empty()) {
      const std::string dir = shared + "/Cache/Deko3D" + mode;
      load_res = ::lsfg::cache::read(dir.c_str(), cache_);
      read = ::lsfg::succeeded(load_res);
    }
    if (!read) {
      const std::string dir = std::string("sdmc:/switch/gta4nx/lsfg/Cache/Deko3D") + mode;
      load_res = ::lsfg::cache::read(dir.c_str(), cache_);
      read = ::lsfg::succeeded(load_res);
    }
    if (!read) {
      throw std::runtime_error("LSFG shader cache not found");
    }
    if (!::lsfg::succeeded(graph::build(config_, cache_.graph))) {
      throw std::runtime_error("LSFG graph::build failed");
    }
    ::lsfg::cache::describe(cache_.header, cache_.graph);
    if (!::lsfg::succeeded(backend::schedule(cache_.graph, schedule_)) || schedule_.cycle == 0) {
      throw std::runtime_error("LSFG backend::schedule failed");
    }
    const backend::Request req{
        .config = config_,
        .precision = ::lsfg::cache::Precision::high,
        .output = {width, height},
        .memory_budget_bytes = kMemoryBudget,
    };
    backend::Rejection why;
    if (!backend::accept(cache_, req, plan_, why)) {
      throw std::runtime_error(std::string("LSFG rejected: ") + std::string(why.reason));
    }
    if (!::lsfg::succeeded(backend::describe(cache_.graph, layout_))) {
      throw std::runtime_error("LSFG descriptor layout failed");
    }

    // Load DKSH shaders into one code block.
    backend::Arena code_arena;
    std::vector<uint32_t> code_offsets(cache_.passes.size(), 0);
    for (size_t i = 0; i < cache_.passes.size(); ++i) {
      ::lsfg::dksh::FileHeader hdr;
      std::memcpy(&hdr, cache_.passes[i].dksh.data(), sizeof(hdr));
      code_offsets[i] = code_arena.place(hdr.code_size, 256);
    }
    (void)code_arena.place(DK_SHADER_CODE_UNUSABLE_SIZE, 1);
    code_ = std::make_unique<Block>(
        dev, uint32_t(code_arena.block_size()),
        DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
    auto* code_cpu = static_cast<uint8_t*>(code_->cpu());
    shaders_.resize(cache_.passes.size());
    for (size_t i = 0; i < cache_.passes.size(); ++i) {
      ::lsfg::dksh::FileHeader hdr;
      std::memcpy(&hdr, cache_.passes[i].dksh.data(), sizeof(hdr));
      std::memcpy(code_cpu + code_offsets[i], cache_.passes[i].dksh.data() + hdr.control_size,
                  hdr.code_size);
      DkShaderMaker sm;
      dkShaderMakerDefaults(&sm, code_->block, code_offsets[i]);
      sm.control = cache_.passes[i].dksh.data();
      dkShaderInitialize(&shaders_[i], &sm);
      if (!dkShaderIsValid(&shaders_[i])) {
        throw std::runtime_error("LSFG shader failed to load");
      }
    }

    // Allocate intermediate & history/generated images.
    const size_t img_count = plan_.images.size();
    images_.resize(img_count);
    chain_.assign(img_count, nullptr);
    std::vector<DkImageLayout> layouts(img_count);
    std::vector<uint32_t> img_offsets(img_count, 0);
    std::vector<bool> owned(img_count, false);
    backend::Arena img_arena;
    for (uint32_t i = 0; i < img_count; ++i) {
      const auto& img = plan_.images[i];
      if (img.role == graph::ImageRole::history || img.role == graph::ImageRole::generated) {
        auto made = std::make_unique<OwnImage>(dev, img.extent.width, img.extent.height);
        chain_[i] = &made->image;
        if (img.role == graph::ImageRole::history) {
          history_[i] = std::move(made);
        } else {
          generated_.push_back(std::move(made));
        }
        continue;
      }
      DkImageFormat format = FormatOf(static_cast<graph::Format>(img.format));
      if (format == DkImageFormat_None) {
        throw std::runtime_error("LSFG image has an unsupported format");
      }
      DkImageLayoutMaker lm;
      dkImageLayoutMakerDefaults(&lm, dev);
      lm.flags = DkImageFlags_UsageLoadStore |
                 (img.extent.height <= 8 ? DkImageFlags_CustomTileSize : 0u);
      lm.tileSize = DkTileSize_OneGob;
      lm.format = format;
      lm.dimensions[0] = img.extent.width;
      lm.dimensions[1] = img.extent.height;
      dkImageLayoutInitialize(&layouts[i], &lm);
      img_offsets[i] = img_arena.place(dkImageLayoutGetSize(&layouts[i]),
                                       dkImageLayoutGetAlignment(&layouts[i]));
      owned[i] = true;
    }
    image_memory_ = std::make_unique<Block>(
        dev, uint32_t(img_arena.block_size()),
        DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit);
    for (uint32_t i = 0; i < img_count; ++i) {
      if (owned[i]) {
        dkImageInitialize(&images_[i], &layouts[i], image_memory_->block, img_offsets[i]);
        chain_[i] = &images_[i];
      }
    }

    image_descriptors_ = layout_.image_descriptors;
    image_set_ = std::make_unique<Block>(
        dev, image_descriptors_ * kDescriptorSize,
        DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    sampler_set_ = std::make_unique<Block>(
        dev, backend::sampler_descriptor_count * kDescriptorSize,
        DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);

    auto* img_tbl = static_cast<uint8_t*>(image_set_->cpu());
    for (uint32_t i = 0; i < layout_.images.size(); ++i) {
      if (i >= chain_.size() || !chain_[i]) continue;
      DkImageView view;
      dkImageViewDefaults(&view, chain_[i]);
      const auto& entry = layout_.images[i];
      if (entry.sampled != backend::no_descriptor) {
        dkImageDescriptorInitialize(
            reinterpret_cast<DkImageDescriptor*>(img_tbl + entry.sampled * kDescriptorSize),
            &view, false, false);
      }
      if (entry.storage != backend::no_descriptor) {
        dkImageDescriptorInitialize(
            reinterpret_cast<DkImageDescriptor*>(img_tbl + entry.storage * kDescriptorSize),
            &view, true, false);
      }
    }
    auto* smp_tbl = static_cast<uint8_t*>(sampler_set_->cpu());
    for (uint32_t i = 0; i < backend::sampler_descriptor_count; ++i) {
      DkSampler smp;
      DescribeSampler(i, &smp);
      dkSamplerDescriptorInitialize(
          reinterpret_cast<DkSamplerDescriptor*>(smp_tbl + i * kDescriptorSize), &smp);
    }
    if (plan_.uniform_buffers) {
      uniforms_ = std::make_unique<Block>(
          dev, plan_.uniform_buffers * backend::uniform_buffer_stride,
          DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
      auto* u = static_cast<uint8_t*>(uniforms_->cpu());
      for (uint32_t i = 0; i < plan_.uniform_buffers; ++i) {
        const graph::ConstantBuffer cb = graph::constant_buffer(i, config_);
        std::memcpy(u + i * backend::uniform_buffer_stride, &cb, sizeof(cb));
      }
    }
    // Check every dispatch binding before the first frame.  A dispatch that
    // cannot bind must fail the setup, not leave a hole in the chain.
    for (uint32_t d = 0; d < cache_.graph.dispatches.size(); ++d) {
      for (uint32_t phase = 0; phase < cache_.graph.dispatches[d].variant_count; ++phase) {
        backend::DispatchBinding binding;
        if (!::lsfg::succeeded(backend::bind(cache_, plan_, layout_, d, phase, binding))) {
          throw std::runtime_error("LSFG dispatch cannot be bound");
        }
      }
    }
    hazards_.assign(cache_.graph.images.size(), 0);
    // Every dispatch's binding per phase, made once: a frame only emits commands.
    bindings_.assign(schedule_.cycle, {});
    for (uint32_t phase = 0; phase < schedule_.cycle; ++phase) {
      bindings_[phase].resize(cache_.graph.dispatches.size());
      for (uint32_t d = 0; d < cache_.graph.dispatches.size(); ++d) {
        backend::DispatchBinding& binding = bindings_[phase][d];
        if (!::lsfg::succeeded(backend::bind(cache_, plan_, layout_, d, phase, binding))) {
          throw std::runtime_error("LSFG dispatch cannot be bound");
        }
      }
    }
    // The phase's dispatches in waves, with fewer waits; kept only when the
    // same result is proven and the waits are no more than the graph's order.
    waves_.assign(schedule_.cycle, {});
    bool waves_ok = true;
    uint32_t waits_plain = 0, waits_waves = 0;
    for (uint32_t phase = 0; phase < schedule_.cycle; ++phase) {
      std::vector<lsfg_order::Step> plain;
      if (!lsfg_order::Waves(cache_.graph, phase, waves_[phase]) ||
          !lsfg_order::SameResult(cache_.graph, phase, waves_[phase]) ||
          !lsfg_order::GraphOrder(cache_.graph, phase, plain) ||
          lsfg_order::Waits(waves_[phase]) > lsfg_order::Waits(plain)) {
        waves_ok = false;
        break;
      }
      waits_plain = std::max(waits_plain, lsfg_order::Waits(plain));
      waits_waves = std::max(waits_waves, lsfg_order::Waits(waves_[phase]));
    }
    if (!waves_ok) waves_.clear();
    REXLOG_INFO("[lsfg-deko3d] ready {}x{} {} flow 1/{}: {} dispatches (waits {} plain, {} waves)",
                w_, h_, performance ? "performance" : "quality",
                config_.flow_denominator, cache_.graph.dispatches.size(),
                waits_plain, waves_ok ? waits_waves : 0u);
  }

  const DkImage& Input() const { return history_[phase_ % graph::history_image_count]->image; }
  const DkImage& Generated(uint32_t i) const { return generated_.at(i)->image; }
  uint32_t GeneratedCount() const { return uint32_t(generated_.size()); }
  uint32_t width() const { return w_; }
  uint32_t height() const { return h_; }
  uint32_t flow() const { return config_.flow_denominator; }
  bool performance() const { return config_.performance; }
  void Reset() { frames_since_reset_ = 0; }
  bool Ready() const { return frames_since_reset_ > schedule_.warmup_frames; }

  bool RecordInput(DkCmdBuf cmd) {
    dkCmdBufBindImageDescriptorSet(cmd, image_set_->gpu(), image_descriptors_);
    dkCmdBufBindSamplerDescriptorSet(cmd, sampler_set_->gpu(), backend::sampler_descriptor_count);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    for (const uint32_t image : hazard_images_) hazards_[image] = 0;
    hazard_images_.clear();
    if (!waves_.empty() && phase_ < waves_.size() && phase_ < bindings_.size()) {
      for (const lsfg_order::Step& step : waves_[phase_]) {
        if (step.dispatch >= bindings_[phase_].size()) continue;
        if (step.wait) {
          dkCmdBufBarrier(cmd, DkBarrier_Primitives,
                          step.invalidate ? uint32_t(DkInvalidateFlags_Image) : 0u);
        }
        EmitBinding(cmd, bindings_[phase_][step.dispatch]);
      }
    } else {
      for (uint32_t d = 0; d < cache_.graph.dispatches.size(); ++d) {
        backend::DispatchBinding binding;
        if (!::lsfg::succeeded(backend::bind(cache_, plan_, layout_, d, phase_, binding))) {
          continue;
        }
        bool wait = false;
        uint32_t invalidate = 0;
        for (uint32_t i = 0; i < binding.texture_count; ++i) {
          if (hazards_[binding.textures[i].image] & kHazardWritten) {
            wait = true;
            invalidate |= DkInvalidateFlags_Image;
          }
        }
        for (uint32_t i = 0; i < binding.storage_count; ++i) {
          if (hazards_[binding.storages[i].image] != 0) wait = true;
        }
        if (wait) {
          dkCmdBufBarrier(cmd, DkBarrier_Primitives, invalidate);
          for (const uint32_t image : hazard_images_) hazards_[image] = 0;
          hazard_images_.clear();
        }
        for (uint32_t i = 0; i < binding.texture_count; ++i) {
          const uint32_t img = binding.textures[i].image;
          if (hazards_[img] == 0) hazard_images_.push_back(img);
          hazards_[img] |= kHazardRead;
        }
        for (uint32_t i = 0; i < binding.storage_count; ++i) {
          const uint32_t img = binding.storages[i].image;
          if (hazards_[img] == 0) hazard_images_.push_back(img);
          hazards_[img] |= kHazardWritten;
        }
        EmitBinding(cmd, binding);
      }
    }
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
    phase_ = (phase_ + 1) % schedule_.cycle;
    ++frames_since_reset_;
    return Ready();
  }

 private:
  void EmitBinding(DkCmdBuf cmd, const backend::DispatchBinding& binding) {
    const DkShader* sh = &shaders_[binding.pass];
    dkCmdBufBindShaders(cmd, DkStageFlag_Compute, &sh, 1);
    std::array<DkResHandle, backend::max_texture_slots> textures{};
    uint32_t texture_slots = 0;
    for (uint32_t i = 0; i < binding.texture_count; ++i) {
      const auto& t = binding.textures[i];
      textures[t.slot] = dkMakeTextureHandle(t.descriptor, t.sampler);
      texture_slots = std::max(texture_slots, t.slot + 1);
    }
    if (texture_slots) {
      dkCmdBufBindTextures(cmd, DkStage_Compute, 0, textures.data(), texture_slots);
    }
    std::array<DkResHandle, backend::max_storage_slots> storages{};
    uint32_t storage_slots = 0;
    for (uint32_t i = 0; i < binding.storage_count; ++i) {
      const auto& st = binding.storages[i];
      storages[st.slot] = dkMakeImageHandle(st.descriptor);
      storage_slots = std::max(storage_slots, st.slot + 1);
    }
    if (storage_slots) {
      dkCmdBufBindImages(cmd, DkStage_Compute, 0, storages.data(), storage_slots);
    }
    if (binding.uniform_slot != backend::no_slot && uniforms_) {
      dkCmdBufBindUniformBuffer(
          cmd, DkStage_Compute, binding.uniform_slot,
          uniforms_->gpu() + binding.uniform_buffer * backend::uniform_buffer_stride,
          backend::uniform_buffer_stride);
    }
    dkCmdBufDispatchCompute(cmd, binding.groups_x, binding.groups_y, 1);
  }

  static constexpr uint8_t kHazardRead = 1;
  static constexpr uint8_t kHazardWritten = 2;
  DkDevice device_;
  uint32_t w_, h_;
  graph::Config config_;
  ::lsfg::cache::Loaded cache_;
  backend::Schedule schedule_;
  backend::Plan plan_;
  backend::DescriptorLayout layout_;
  std::unique_ptr<Block> code_, image_memory_, image_set_, sampler_set_, uniforms_;
  std::vector<DkShader> shaders_;
  std::vector<DkImage> images_;
  std::vector<const DkImage*> chain_;
  std::array<std::unique_ptr<OwnImage>, 2> history_;
  std::vector<std::unique_ptr<OwnImage>> generated_;
  std::vector<uint8_t> hazards_;
  std::vector<uint32_t> hazard_images_;
  std::vector<std::vector<backend::DispatchBinding>> bindings_;
  std::vector<std::vector<lsfg_order::Step>> waves_;
  uint32_t image_descriptors_ = 0;
  uint32_t phase_ = 0;
  uint32_t frames_since_reset_ = 0;
};

struct Job {
  uint32_t k = 0;
  uint32_t gens = 0;
  uint32_t gen_w = 0, gen_h = 0;
  int interval_gen = 1;
  double step_ns = 1e9 / 60.0;
};

struct State {
  DkDevice device = nullptr;
  DkQueue queue = nullptr;
  DkCmdBuf cmd = nullptr;
  std::unique_ptr<Block> commands;
  DkFence fences[kSlices]{};
  bool fence_used[kSlices]{};
  uint32_t slice = 0;

  std::unique_ptr<FrameGen> gen;
  uint32_t failed_key = 0;
  uint64_t last_ns = 0;
  double real_ema_ns = 0;

  std::unique_ptr<OwnImage> disp_real[2], disp_gen[2][kMaxGens];
  DkImageFormat disp_format = DkImageFormat_None;
  uint32_t disp_gw = 0, disp_gh = 0;
  DkFence ready[2]{};
  DkFence done[2]{};
  bool done_used[2]{};
  uint32_t next_k = 0;

  plume::Deko3DSwapChain* swap = nullptr;
  DkQueue present_queue = nullptr;
  DkCmdBuf present_cmd = nullptr;
  std::unique_ptr<Block> present_commands;
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Job> jobs;
  bool busy[2]{};
  bool active = false;
  int interval_now = 1;
  std::atomic<uint64_t> presented{0};
  std::atomic<uint64_t> shown_acquires{0};
#if REX_PLATFORM_SWITCH
  Thread present_thread{};
#else
  std::thread present_thread;
#endif
};

State g_state;
std::atomic<int> g_runtime_mode{0};
std::mutex g_mode_mutex;
bool g_mode_cfg_init = false;

void Blit(DkCmdBuf cmd, const DkImage& src, uint32_t sw, uint32_t sh,
          const DkImage& dst, uint32_t dw, uint32_t dh) {
  DkImageView sv, dv;
  dkImageViewDefaults(&sv, &src);
  dkImageViewDefaults(&dv, &dst);
  const DkImageRect sr{0, 0, 0, sw, sh, 1}, dr{0, 0, 0, dw, dh, 1};
  dkCmdBufBlitImage(cmd, &sv, &sr, &dv, &dr,
                    (sw == dw && sh == dh) ? 0u : uint32_t(DkBlitFlag_FilterLinear), 0);
}

void PresentWorker() {
  State& st = g_state;
  for (;;) {
    Job job;
    {
      std::unique_lock lock(st.mutex);
      st.cv.wait(lock, [&] { return !st.jobs.empty(); });
      job = st.jobs.front();
    }
    plume::Deko3DSwapChain* swap = st.swap;
    const uint32_t k = job.k;
    const uint32_t w = swap->width, h = swap->height;
    dkCmdBufClear(st.present_cmd);
    dkCmdBufAddMemory(st.present_cmd, st.present_commands->block, k * 64 * 1024, 64 * 1024);
    dkQueueWaitFence(st.present_queue, &st.ready[k]);

    const auto show = [&](const DkImage& from, uint32_t fw, uint32_t fh, int interval, bool generated) {
      const int target = dkQueueAcquireImage(st.present_queue, swap->swapchain);
      st.shown_acquires.fetch_add(1, std::memory_order_relaxed);
      dkCmdBufBarrier(st.present_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
      Blit(st.present_cmd, from, fw, fh, swap->textures[uint32_t(target)]->image, w, h);
      dkCmdBufBarrier(st.present_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
      const DkCmdList list = dkCmdBufFinishList(st.present_cmd);
      dkQueueSubmitCommands(st.present_queue, list);
      if (interval != st.interval_now) {
        dkSwapchainSetSwapInterval(swap->swapchain, uint32_t(interval));
        st.interval_now = interval;
      }
      dkQueuePresentImage(st.present_queue, swap->swapchain, target);
      st.presented.fetch_add(1, std::memory_order_relaxed);

      static uint64_t last = 0, start = 0;
      static uint32_t gens = 0, reals = 0;
      static double sum_gen = 0.0, sum_real = 0.0, worst = 0.0;
      const uint64_t t = NowNs();
      if (last) {
        const double ms = double(t - last) / 1e6;
        (generated ? sum_gen : sum_real) += ms;
        worst = std::max(worst, ms);
      }
      (generated ? gens : reals) += 1;
      last = t;
      if (!start) start = t;
      if (t - start >= 10000000000ull) {
        const double sec = double(t - start) / 1e9;
        REXLOG_INFO("[lsfg-deko3d] {:.1f} real fps, {:.1f} shown ({} gen, {} real; "
                    "gen {:.1f}ms, real {:.1f}ms, worst {:.1f}ms)",
                    double(reals) / sec, double(gens + reals) / sec, gens, reals,
                    gens ? sum_gen / gens : 0.0, reals ? sum_real / reals : 0.0, worst);
        start = t;
        gens = reals = 0;
        sum_gen = sum_real = worst = 0.0;
      }
    };

    for (uint32_t g = 0; g < job.gens; ++g) {
      show(st.disp_gen[k][g]->image, job.gen_w, job.gen_h, job.interval_gen, true);
      // Each shown frame gets its share of the real frame interval.  Without
      // this wait the generated and real frames go up back to back.
      const uint64_t until = NowNs() + uint64_t(std::max(0.0, job.step_ns - 2e6));
      while (true) {
        const uint64_t now_ns = NowNs();
        if (now_ns >= until)
          break;
        const uint64_t left = until - now_ns;
#if REX_PLATFORM_SWITCH
        svcSleepThread(int64_t(std::min<uint64_t>(left, 1000000)));
#else
        std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<uint64_t>(left, 1000000)));
#endif
      }
    }
    show(st.disp_real[k]->image, w, h, 1, false);

    dkQueueSignalFence(st.present_queue, &st.done[k], false);
    dkQueueFlush(st.present_queue);
    {
      std::lock_guard lock(st.mutex);
      st.done_used[k] = true;
      st.jobs.pop_front();
      st.busy[k] = false;
    }
    st.cv.notify_all();
  }
}

#if REX_PLATFORM_SWITCH
void PresentThreadEntry(void*) {
  PresentWorker();
}
#endif

void EnsurePresentThread(DkDevice dev) {
  State& st = g_state;
  if (st.present_queue) return;
  DkQueueMaker qm;
  dkQueueMakerDefaults(&qm, dev);
  qm.flags = DkQueueFlags_Graphics;
  st.present_queue = dkQueueCreate(&qm);
  DkCmdBufMaker cm;
  dkCmdBufMakerDefaults(&cm, dev);
  st.present_cmd = dkCmdBufCreate(&cm);
  st.present_commands = std::make_unique<Block>(
      dev, 2 * 64 * 1024, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
#if REX_PLATFORM_SWITCH
  // std::thread::detach() is not implemented by the libnx toolchain runtime
  // (pthread_detach fails with ENOSYS), so use a libnx worker thread directly.
  const Result rc = threadCreate(&st.present_thread, PresentThreadEntry, nullptr, nullptr,
                                 64 * 1024, 0x2C, -2);
  if (R_FAILED(rc)) {
    throw std::runtime_error("LSFG present thread create failed");
  }
  threadStart(&st.present_thread);
#else
  st.present_thread = std::thread(PresentWorker);
  st.present_thread.detach();
#endif
}

}  // namespace

int Mode() {
  std::lock_guard<std::mutex> lock(g_mode_mutex);
  if (!g_mode_cfg_init) {
    g_mode_cfg_init = true;
    g_runtime_mode.store(std::clamp(REXCVAR_GET(deko3d_lsfg_boot_mode), 0, 3),
                         std::memory_order_relaxed);
  }
  return g_runtime_mode.load(std::memory_order_relaxed);
}

void SetMode(int mode) {
  std::lock_guard<std::mutex> lock(g_mode_mutex);
  g_runtime_mode.store(std::clamp(mode, 0, 3), std::memory_order_relaxed);
  g_mode_cfg_init = true;
}

uint32_t Planned(uint32_t swap_images) {
  return (Mode() > 0 && swap_images >= 2) ? 1u : 0u;
}

bool Active() {
  std::lock_guard lock(g_state.mutex);
  return g_state.active;
}

uint64_t PresentedCount() {
  return g_state.presented.load(std::memory_order_relaxed);
}

uint64_t ShownAcquireCount() {
  return g_state.shown_acquires.load(std::memory_order_relaxed);
}

void Drain() {
  State& st = g_state;
  {
    std::unique_lock lock(st.mutex);
    st.cv.wait(lock, [&] { return st.jobs.empty() && !st.busy[0] && !st.busy[1]; });
    st.active = false;
  }
  if (st.present_queue) {
    dkQueueWaitIdle(st.present_queue);
    if (st.swap && st.swap->swapchain && st.interval_now != 1) {
      dkSwapchainSetSwapInterval(st.swap->swapchain, 1);
      st.interval_now = 1;
    }
  }
}

void SubmitFrame(plume::Deko3DSwapChain* swap, const DkImage& real) {
  State& st = g_state;
  DkDevice dev = swap->device->dk;
  DkQueue queue = swap->device->queue;
  const uint32_t ow = swap->width, oh = swap->height;
  if (!st.cmd) {
    st.device = dev;
    st.queue = queue;
    DkCmdBufMaker m;
    dkCmdBufMakerDefaults(&m, dev);
    st.cmd = dkCmdBufCreate(&m);
    st.commands = std::make_unique<Block>(
        dev, kSlices * kSliceSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
  }
  EnsurePresentThread(dev);

  const uint32_t k = st.next_k++ % 2;
  {
    std::unique_lock lock(st.mutex);
    st.cv.wait(lock, [&] { return !st.busy[k]; });
    // Reset history on the render thread when LSFG is switched back on.
    const bool was_inactive = !st.active;
    st.swap = swap;
    st.active = true;
    if (was_inactive && st.gen) st.gen->Reset();
  }
  const DkImageFormat format = swap->textures[0]->format;
  uint32_t max_h = uint32_t(REXCVAR_GET(deko3d_lsfg_max_height));
  // At quarter flow (1/4), gh below 500 makes an LSFG image extent round down to zero in backend::accept
  // ("an output extent the chain rounds away to nothing"), which drops LSFG to real frames only.
  // evaluate() extents are monotonic in output height, and gh = 500 passes for both chains, so >= 500 always fits.
  if (max_h < 500u)
    max_h = 500u;
  uint32_t gw = ow, gh = oh;
  if (gh > max_h) {
    gw = (ow * max_h / oh) & ~1u;
    gh = max_h;
  }
  const bool need_disp_resize =
      !st.disp_real[k] || st.disp_real[k]->w != ow || st.disp_real[k]->h != oh ||
      st.disp_format != format || st.disp_gw != gw || st.disp_gh != gh;
  if (need_disp_resize) {
    // Wait until no present job or GPU command still reads the images to replace.
    {
      std::unique_lock<std::mutex> lock(st.mutex);
      st.cv.wait(lock, [&] { return st.jobs.empty() && !st.busy[0] && !st.busy[1]; });
    }
    if (st.present_queue) dkQueueWaitIdle(st.present_queue);
    if (queue) dkQueueWaitIdle(queue);
    for (uint32_t j = 0; j < 2; ++j) {
      st.disp_real[j] = std::make_unique<OwnImage>(dev, ow, oh, format);
      for (uint32_t g = 0; g < kMaxGens; ++g) {
        st.disp_gen[j][g] = std::make_unique<OwnImage>(dev, gw, gh, format);
      }
    }
    st.disp_format = format;
    st.disp_gw = gw;
    st.disp_gh = gh;
  }
  const bool perf = REXCVAR_GET(deko3d_lsfg_performance);
  const uint32_t flow = uint32_t(REXCVAR_GET(deko3d_lsfg_flow));
  const uint32_t gens_wanted = 1u;
  const uint32_t key = (gw << 18) ^ (gh << 4) ^ (perf ? 2u : 0u) ^ (flow << 24) ^ gens_wanted;
  if (st.gen && (st.gen->width() != gw || st.gen->height() != gh ||
                 st.gen->performance() != perf ||
                 st.gen->flow() != (flow >= 3 ? 4u : flow >= 2 ? 2u : 1u) ||
                 st.gen->GeneratedCount() != gens_wanted)) {
    dkQueueWaitIdle(queue);
    st.gen.reset();
  }
  if (!st.gen && st.failed_key != key) {
    try {
      st.gen = std::make_unique<FrameGen>(dev, gw, gh, flow, perf, gens_wanted);
    } catch (const std::exception& e) {
      st.failed_key = key;
      REXLOG_WARN("[lsfg-deko3d] unavailable: {} (real frames only)", e.what());
    }
  }

  const uint64_t now = NowNs();
  if (st.last_ns) {
    const double raw = double(now - st.last_ns);
    const double d = std::min(100e6, raw);
    if (raw >= 250e6 && st.gen) st.gen->Reset();
    st.real_ema_ns = st.real_ema_ns > 0 ? st.real_ema_ns * 0.85 + d * 0.15 : d;
  }
  st.last_ns = now;

  const uint32_t i = st.slice++ % kSlices;
  if (st.fence_used[i]) dkFenceWait(&st.fences[i], -1);
  dkCmdBufClear(st.cmd);
  dkCmdBufAddMemory(st.cmd, st.commands->block, i * kSliceSize, kSliceSize);
  if (st.done_used[k]) dkQueueWaitFence(queue, &st.done[k]);
  dkCmdBufBarrier(st.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
  Blit(st.cmd, real, ow, oh, st.disp_real[k]->image, ow, oh);

  bool ready = false;
  if (st.gen) {
    Blit(st.cmd, real, ow, oh, st.gen->Input(), gw, gh);
    ready = st.gen->RecordInput(st.cmd);
    if (ready) {
      for (uint32_t g = 0; g < st.gen->GeneratedCount() && g < kMaxGens; ++g) {
        Blit(st.cmd, st.gen->Generated(g), gw, gh, st.disp_gen[k][g]->image, gw, gh);
      }
    }
  }
  if (!st.gen || ready) {
    dkCmdBufBarrier(st.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
  }
  const DkCmdList list = dkCmdBufFinishList(st.cmd);
  dkQueueSubmitCommands(queue, list);
  dkQueueSignalFence(queue, &st.ready[k], true);
  dkQueueSignalFence(queue, &st.fences[i], false);
  st.fence_used[i] = true;
  dkQueueFlush(queue);

  Job job;
  job.k = k;
  job.gens = ready ? st.gen->GeneratedCount() : 0u;
  job.gen_w = gw;
  job.gen_h = gh;
  const double real_ns = st.real_ema_ns > 0 ? st.real_ema_ns : (1e9 / 30.0);
  job.step_ns = real_ns / double(job.gens + 1);
  job.interval_gen = std::clamp(int(job.step_ns / kRefreshNs), 1, 4);
  {
    std::lock_guard lock(st.mutex);
    st.busy[k] = true;
    st.jobs.push_back(job);
  }
  st.cv.notify_all();
}

}  // namespace renut::gpu::lsfg_bridge
