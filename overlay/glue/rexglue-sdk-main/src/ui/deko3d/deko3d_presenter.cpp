/**
 * @file    gta4-deko3d/ui/deko3d_presenter.cpp
 * @brief   Native Deko3D implementation of rex::ui::Presenter for GTA IV Switch.
 */

#include <rex/ui/deko3d/deko3d_presenter.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/cvar.h>
#if REX_PLATFORM_SWITCH
#include <rex/ui/surface_switch.h>
#include <switch.h>
#endif

#include <rex/ui/deko3d/lsfg_deko3d_bridge.h>
#include <rex/ui/deko3d/deko3d_queue_lock.h>

namespace rex::ui::deko3d {

// Diagnostic switch: with it off the presenter neither acquires nor presents,
// which isolates the guest command ring from the presentation path.
REXCVAR_DEFINE_BOOL(gta4_deko3d_presenter_paint, true, "GTA IV/Graphics",
                    "Runs the Deko3D presenter's paint and present.");

std::unique_ptr<Deko3DPresenter> Deko3DPresenter::Create(
    HostGpuLossCallback host_gpu_loss_callback, plume::Deko3DDevice* device) {
  auto presenter = std::unique_ptr<Deko3DPresenter>(
      new Deko3DPresenter(std::move(host_gpu_loss_callback), device));
  if (!presenter->InitializeSurfaceIndependent()) {
    return nullptr;
  }
  return presenter;
}

Deko3DPresenter::Deko3DPresenter(HostGpuLossCallback host_gpu_loss_callback,
                               plume::Deko3DDevice* device)
    : Presenter(std::move(host_gpu_loss_callback)), device_(device) {}

Deko3DPresenter::~Deko3DPresenter() {
  lsfg_bridge::Drain();
  if (device_ && device_->queue) {
    dkQueueWaitIdle(device_->queue);
  }
  ReleaseWaitScreenResources();
  swap_chain_.reset();
  command_queue_.reset();
  lsfg_target_.texture.reset();
  for (auto& slot : guest_output_slots_) {
    slot.texture.reset();
  }
  if (cmd_) {
    dkCmdBufDestroy(cmd_);
    cmd_ = nullptr;
  }
  if (cmd_mem_) {
    dkMemBlockDestroy(cmd_mem_);
    cmd_mem_ = nullptr;
  }
}

bool Deko3DPresenter::InitializeSurfaceIndependent() {
  if (!device_ || !device_->dk || !device_->queue) {
    return false;
  }
  if (!InitializeCommonSurfaceIndependent()) {
    return false;
  }
  DkMemBlockMaker mbm;
  dkMemBlockMakerDefaults(&mbm, device_->dk, kCommandSlices * kCommandSliceBytes);
  mbm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
  cmd_mem_ = dkMemBlockCreate(&mbm);
  if (!cmd_mem_) {
    return false;
  }
  DkCmdBufMaker cbm;
  dkCmdBufMakerDefaults(&cbm, device_->dk);
  cmd_ = dkCmdBufCreate(&cbm);
  return cmd_ != nullptr;
}

Surface::TypeFlags Deko3DPresenter::GetSupportedSurfaceTypes() const {
#if REX_PLATFORM_SWITCH
  return Surface::kTypeFlag_ViNWindow;
#else
  return 0;
#endif
}

Presenter::SurfacePaintConnectResult
Deko3DPresenter::ConnectOrReconnectPaintingToSurfaceFromUIThread(
    Surface& new_surface, uint32_t new_surface_width, uint32_t new_surface_height,
    bool /*was_paintable*/, bool& is_vsync_implicit_out) {
  is_vsync_implicit_out = true;
#if REX_PLATFORM_SWITCH
  if (new_surface.GetType() != Surface::kTypeIndex_ViNWindow) {
    return SurfacePaintConnectResult::kFailureSurfaceUnusable;
  }
  if (!new_surface_width || !new_surface_height) {
    return SurfacePaintConnectResult::kFailure;
  }
  auto& vi_surface = static_cast<ViNWindowSurface&>(new_surface);
  lsfg_bridge::Drain();
  if (device_->queue) {
    dkQueueWaitIdle(device_->queue);
  }
  swap_chain_.reset();
  command_queue_.reset();
  lsfg_target_.texture.reset();
  lsfg_target_.width = 0;
  lsfg_target_.height = 0;

  plume::RenderSwapChainDesc desc(vi_surface.window(), plume::RenderFormat::B8G8R8A8_UNORM, 3);
  auto raw_queue = device_->createCommandQueue(plume::RenderCommandListType::DIRECT);
  if (!raw_queue) {
    return SurfacePaintConnectResult::kFailure;
  }
  command_queue_.reset(static_cast<plume::Deko3DCommandQueue*>(raw_queue.release()));
  swap_chain_ = std::make_unique<plume::Deko3DSwapChain>(command_queue_.get(), desc);
  if (!swap_chain_ || swap_chain_->isEmpty()) {
    swap_chain_.reset();
    return SurfacePaintConnectResult::kFailure;
  }
  return SurfacePaintConnectResult::kSuccess;
#else
  (void)new_surface;
  (void)new_surface_width;
  (void)new_surface_height;
  return SurfacePaintConnectResult::kFailureSurfaceUnusable;
#endif
}

void Deko3DPresenter::DisconnectPaintingFromSurfaceFromUIThreadImpl() {
  lsfg_bridge::Drain();
  if (device_ && device_->queue) {
    dkQueueWaitIdle(device_->queue);
  }
  swap_chain_.reset();
  command_queue_.reset();
  lsfg_target_.texture.reset();
  lsfg_target_.width = 0;
  lsfg_target_.height = 0;
}

bool Deko3DPresenter::EnsureGuestOutputSlot(uint32_t mailbox_index, uint32_t width,
                                            uint32_t height) {
  if (mailbox_index >= kGuestOutputMailboxSize || !width || !height) {
    return false;
  }
  GuestOutputSlot& slot = guest_output_slots_[mailbox_index];
  if (slot.texture && slot.width == width && slot.height == height) {
    return true;
  }
  if (device_->queue) {
    dkQueueWaitIdle(device_->queue);
  }
  slot.texture.reset();
  plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(
      width, height, 1, plume::RenderFormat::B8G8R8A8_UNORM);
  desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  auto tex = device_->createTexture(desc);
  if (!tex) {
    return false;
  }
  slot.texture.reset(static_cast<plume::Deko3DTexture*>(tex.release()));
  slot.width = width;
  slot.height = height;
  slot.ever_written = false;
  return true;
}

bool Deko3DPresenter::EnsureOffscreenTarget(uint32_t width, uint32_t height) {
  if (!width || !height) {
    return false;
  }
  if (lsfg_target_.texture && lsfg_target_.width == width && lsfg_target_.height == height) {
    return true;
  }
  lsfg_target_.texture.reset();
  plume::RenderTextureDesc desc = plume::RenderTextureDesc::Texture2D(
      width, height, 1, plume::RenderFormat::B8G8R8A8_UNORM);
  desc.flags |= plume::RenderTextureFlag::RENDER_TARGET;
  auto tex = device_->createTexture(desc);
  if (!tex) {
    return false;
  }
  lsfg_target_.texture.reset(static_cast<plume::Deko3DTexture*>(tex.release()));
  lsfg_target_.width = width;
  lsfg_target_.height = height;
  return true;
}

bool Deko3DPresenter::RefreshGuestOutputImpl(
    uint32_t mailbox_index, uint32_t frontbuffer_width, uint32_t frontbuffer_height,
    std::function<bool(GuestOutputRefreshContext& context)> refresher,
    bool& is_8bpc_out_ref) {
  if (!EnsureGuestOutputSlot(mailbox_index, frontbuffer_width, frontbuffer_height)) {
    return false;
  }
  GuestOutputSlot& slot = guest_output_slots_[mailbox_index];
  Deko3DGuestOutputRefreshContext context(is_8bpc_out_ref, slot.texture.get(),
                                          frontbuffer_width, frontbuffer_height,
                                          slot.ever_written);
  if (!refresher(context)) {
    return false;
  }
  slot.ever_written = true;
  return true;
}

void Deko3DPresenter::RecordBlitToTarget(DkCmdBuf cmd, const DkImage& src, uint32_t src_w,
                                         uint32_t src_h, const DkImage& dst, uint32_t dst_w,
                                         uint32_t dst_h, const GuestOutputPaintFlow& flow) {
  if (!flow.effect_count) {
    DkImageView dv;
    dkImageViewDefaults(&dv, &dst);
    const DkImageView* dv_ptr = &dv;
    dkCmdBufBindRenderTargets(cmd, &dv_ptr, 1, nullptr);
    const DkScissor all{0, 0, dst_w, dst_h};
    dkCmdBufSetScissors(cmd, 0, &all, 1);
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
    return;
  }
  // Clear letterbox borders if the guest aspect ratio doesn't fill the host target.
  if (flow.letterbox_clear_rectangle_count > 0) {
    DkImageView dv;
    dkImageViewDefaults(&dv, &dst);
    const DkImageView* dv_ptr = &dv;
    dkCmdBufBindRenderTargets(cmd, &dv_ptr, 1, nullptr);
    for (size_t i = 0; i < flow.letterbox_clear_rectangle_count; ++i) {
      const auto& r = flow.letterbox_clear_rectangles[i];
      const DkScissor s{r.x, r.y, r.width, r.height};
      dkCmdBufSetScissors(cmd, 0, &s, 1);
      dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
    }
    dkCmdBufBindRenderTargets(cmd, nullptr, 0, nullptr);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
  }
  const auto& final_size = flow.effect_output_sizes[flow.effect_count - 1];
  DkImageView sv, dv;
  dkImageViewDefaults(&sv, &src);
  dkImageViewDefaults(&dv, &dst);
  const DkImageRect sr{0, 0, 0, src_w, src_h, 1};
  const DkImageRect dr{uint32_t(std::max<int32_t>(0, flow.output_x)),
                       uint32_t(std::max<int32_t>(0, flow.output_y)),
                       0,
                       std::min(final_size.first, dst_w),
                       std::min(final_size.second, dst_h),
                       1};
  const uint32_t flags = (sr.width == dr.width && sr.height == dr.height)
                             ? 0u
                             : uint32_t(DkBlitFlag_FilterLinear);
  dkCmdBufBlitImage(cmd, &sv, &sr, &dv, &dr, flags, 0);
}

Presenter::PaintResult Deko3DPresenter::PaintAndPresentImpl(bool execute_ui_drawers) {
  if (!swap_chain_ || swap_chain_->isEmpty()) {
    return PaintResult::kNotPresented;
  }
  if (swap_chain_->needsResize()) {
    lsfg_bridge::Drain();
    swap_chain_->resize();
  }

  uint32_t mailbox_index = UINT32_MAX;
  GuestOutputProperties properties;
  GuestOutputPaintConfig paint_config;
  auto consumer_lock = ConsumeGuestOutput(mailbox_index, &properties, &paint_config);

  const uint32_t out_w = swap_chain_->getWidth();
  const uint32_t out_h = swap_chain_->getHeight();
  const GuestOutputPaintFlow flow =
      GetGuestOutputPaintFlow(properties, out_w, out_h, out_w, out_h, paint_config);
  static std::atomic<uint64_t> debug_paint_count{0};
  const uint64_t debug_paint_index =
      debug_paint_count.fetch_add(1, std::memory_order_relaxed) + 1;
  const bool debug_log = debug_paint_index <= 4 || debug_paint_index % 300 == 0;

  const uint32_t slice = slice_++ % kCommandSlices;
  if (fence_used_[slice]) {
    dkFenceWait(&fences_[slice], -1);
  }
  dkCmdBufClear(cmd_);
  dkCmdBufAddMemory(cmd_, cmd_mem_, slice * kCommandSliceBytes, kCommandSliceBytes);

  const bool has_guest = mailbox_index != UINT32_MAX &&
                         guest_output_slots_[mailbox_index].texture != nullptr;
  const bool use_lsfg = has_guest && lsfg_bridge::Planned(swap_chain_->getTextureCount()) != 0;
  if (debug_log) {
    std::fprintf(stderr,
                 "[gta4-deko3d] presenter paint #%llu out=%ux%u mailbox=%u guest=%d active=%d "
                 "effects=%u first=%u final=%ux%u outxy=%d,%d lb=%u lsfg=%d\n",
                 static_cast<unsigned long long>(debug_paint_index), out_w, out_h,
                 mailbox_index == UINT32_MAX ? 999u : mailbox_index, has_guest ? 1 : 0,
                 properties.IsActive() ? 1 : 0, uint32_t(flow.effect_count),
                 flow.effect_count ? uint32_t(flow.effects[0]) : 99u,
                 flow.effect_count ? flow.effect_output_sizes[flow.effect_count - 1].first : 0u,
                 flow.effect_count ? flow.effect_output_sizes[flow.effect_count - 1].second : 0u,
                 flow.output_x, flow.output_y, uint32_t(flow.letterbox_clear_rectangle_count),
                 use_lsfg ? 1 : 0);
  }

  if (use_lsfg) {
    if (!EnsureOffscreenTarget(out_w, out_h)) {
      return PaintResult::kNotPresented;
    }
    const DkImage& dst_img = lsfg_target_.texture->image;
    const GuestOutputSlot& src_slot = guest_output_slots_[mailbox_index];
    dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image);
    RecordBlitToTarget(cmd_, src_slot.texture->image, src_slot.width, src_slot.height,
                       dst_img, out_w, out_h, flow);
    if (execute_ui_drawers) {
      DkImageView ui_view;
      dkImageViewDefaults(&ui_view, &dst_img);
      const DkImageView* ui_ptr = &ui_view;
      dkCmdBufBindRenderTargets(cmd_, &ui_ptr, 1, nullptr);
      Deko3DUIDrawContext ui_ctx(*this, out_w, out_h, cmd_, &ui_view, ++submission_index_);
      ExecuteUIDrawersFromUIThread(ui_ctx);
      dkCmdBufBindRenderTargets(cmd_, nullptr, 0, nullptr);
    }
    dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    const DkCmdList list = dkCmdBufFinishList(cmd_);
    {
      std::lock_guard queue_lock(QueueLock());
      dkQueueSubmitCommands(device_->queue, list);
      dkQueueSignalFence(device_->queue, &fences_[slice], false);
      fence_used_[slice] = true;
      dkQueueFlush(device_->queue);
    }

    lsfg_bridge::SubmitFrame(swap_chain_.get(), dst_img);
    if (properties.IsActive()) {
      AcceptPacedPublication(properties.provenance.publication_serial);
    }
    return PaintResult::kPresented;
  }

  if (lsfg_bridge::Active()) {
    lsfg_bridge::Drain();
  }

  uint32_t image_index = 0;
  bool acquired = false;
  {
    std::lock_guard queue_lock(QueueLock());
    acquired = swap_chain_->acquireTexture(nullptr, &image_index);
  }
  if (!acquired) {
    if (debug_log) {
      std::fprintf(stderr, "[gta4-deko3d] presenter paint #%llu acquire failed\n",
                   static_cast<unsigned long long>(debug_paint_index));
    }
    return PaintResult::kNotPresentedRetry;
  }
  const DkImage& back_img = swap_chain_->textures[image_index]->image;
  dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image);
  if (has_guest) {
    const GuestOutputSlot& src_slot = guest_output_slots_[mailbox_index];
    RecordBlitToTarget(cmd_, src_slot.texture->image, src_slot.width, src_slot.height,
                       back_img, out_w, out_h, flow);
  } else {
    DkImageView dv;
    dkImageViewDefaults(&dv, &back_img);
    const DkImageView* dv_ptr = &dv;
    dkCmdBufBindRenderTargets(cmd_, &dv_ptr, 1, nullptr);
    const DkScissor all{0, 0, out_w, out_h};
    dkCmdBufSetScissors(cmd_, 0, &all, 1);
    dkCmdBufClearColorFloat(cmd_, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 1.0f);
    dkCmdBufBindRenderTargets(cmd_, nullptr, 0, nullptr);
  }
  if (execute_ui_drawers) {
    DkImageView ui_view;
    dkImageViewDefaults(&ui_view, &back_img);
    const DkImageView* ui_ptr = &ui_view;
    dkCmdBufBindRenderTargets(cmd_, &ui_ptr, 1, nullptr);
    Deko3DUIDrawContext ui_ctx(*this, out_w, out_h, cmd_, &ui_view, ++submission_index_);
    ExecuteUIDrawersFromUIThread(ui_ctx);
    dkCmdBufBindRenderTargets(cmd_, nullptr, 0, nullptr);
  }
  dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
  const DkCmdList list = dkCmdBufFinishList(cmd_);
  {
    std::lock_guard queue_lock(QueueLock());
    dkQueueSubmitCommands(device_->queue, list);
    dkQueueSignalFence(device_->queue, &fences_[slice], true);
    fence_used_[slice] = true;
    dkQueueFlush(device_->queue);
    dkQueuePresentImage(device_->queue, swap_chain_->swapchain, int(image_index));
  }

  if (properties.IsActive()) {
    AcceptPacedPublication(properties.provenance.publication_serial);
  }
  return PaintResult::kPresented;
}

void Deko3DPresenter::ReleaseWaitScreenResources() {
  if (wait_image_mem_) {
    dkMemBlockDestroy(wait_image_mem_);
    wait_image_mem_ = nullptr;
  }
  wait_image_ = DkImage{};
  wait_image_width_ = 0;
  wait_image_height_ = 0;
  if (wait_staging_mem_) {
    dkMemBlockDestroy(wait_staging_mem_);
    wait_staging_mem_ = nullptr;
  }
  wait_staging_capacity_ = 0;
}

bool Deko3DPresenter::PresentWaitScreen(const uint8_t* bgra, uint32_t width, uint32_t height) {
  if (!device_ || !device_->dk || !device_->queue || !bgra || !width || !height) return false;
  if (!swap_chain_ || swap_chain_->isEmpty()) return false;
  if (swap_chain_->needsResize()) swap_chain_->resize();
  const uint32_t out_w = swap_chain_->getWidth();
  const uint32_t out_h = swap_chain_->getHeight();
  if (!out_w || !out_h) return false;

  if (!wait_image_mem_ || wait_image_width_ != width || wait_image_height_ != height) {
    if (wait_image_mem_) {
      dkMemBlockDestroy(wait_image_mem_);
      wait_image_mem_ = nullptr;
    }
    DkImageLayoutMaker layout_maker;
    dkImageLayoutMakerDefaults(&layout_maker, device_->dk);
    layout_maker.type = DkImageType_2D;
    layout_maker.format = DkImageFormat_BGRA8_Unorm;
    layout_maker.dimensions[0] = width;
    layout_maker.dimensions[1] = height;
    layout_maker.dimensions[2] = 0;
    layout_maker.mipLevels = 1;
    layout_maker.flags =
        DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine | DkImageFlags_UsageLoadStore;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &layout_maker);
    const uint64_t image_size =
        (dkImageLayoutGetSize(&layout) + DK_MEMBLOCK_ALIGNMENT - 1) / DK_MEMBLOCK_ALIGNMENT *
        DK_MEMBLOCK_ALIGNMENT;
    DkMemBlockMaker image_maker;
    dkMemBlockMakerDefaults(&image_maker, device_->dk, uint32_t(image_size));
    image_maker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
    wait_image_mem_ = dkMemBlockCreate(&image_maker);
    if (!wait_image_mem_) return false;
    dkImageInitialize(&wait_image_, &layout, wait_image_mem_, 0);
    wait_image_width_ = width;
    wait_image_height_ = height;
  }

  const uint32_t bytes = width * height * 4;
  if (!wait_staging_mem_ || wait_staging_capacity_ < bytes) {
    if (wait_staging_mem_) {
      dkMemBlockDestroy(wait_staging_mem_);
      wait_staging_mem_ = nullptr;
    }
    const uint32_t capacity =
        (bytes + DK_MEMBLOCK_ALIGNMENT - 1) / DK_MEMBLOCK_ALIGNMENT * DK_MEMBLOCK_ALIGNMENT;
    DkMemBlockMaker staging_maker;
    dkMemBlockMakerDefaults(&staging_maker, device_->dk, capacity);
    staging_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    wait_staging_mem_ = dkMemBlockCreate(&staging_maker);
    if (!wait_staging_mem_) return false;
    wait_staging_capacity_ = capacity;
  }
  std::memcpy(dkMemBlockGetCpuAddr(wait_staging_mem_), bgra, bytes);

  const uint32_t slice = slice_++ % kCommandSlices;
  if (fence_used_[slice]) {
    dkFenceWait(&fences_[slice], -1);
  }
  dkCmdBufClear(cmd_);
  dkCmdBufAddMemory(cmd_, cmd_mem_, slice * kCommandSliceBytes, kCommandSliceBytes);

  uint32_t image_index = 0;
  bool acquired = false;
  {
    std::lock_guard queue_lock(QueueLock());
    acquired = swap_chain_->acquireTexture(nullptr, &image_index);
  }
  if (!acquired) return false;
  const DkImage& back_img = swap_chain_->textures[image_index]->image;
  DkImageView src_view;
  dkImageViewDefaults(&src_view, &wait_image_);
  DkCopyBuf copy{};
  copy.addr = dkMemBlockGetGpuAddr(wait_staging_mem_);
  copy.rowLength = width * 4;
  copy.imageHeight = bytes;
  DkImageRect rect{0, 0, 0, width, height, 1};
  dkCmdBufCopyBufferToImage(cmd_, &copy, &src_view, &rect, 0);
  dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image);

  DkImageView dst_view;
  dkImageViewDefaults(&dst_view, &back_img);
  DkImageRect src_rect{0, 0, 0, width, height, 1};
  DkImageRect dst_rect{0, 0, 0, out_w, out_h, 1};
  const uint32_t blit_flags =
      (width == out_w && height == out_h) ? 0u : uint32_t(DkBlitFlag_FilterLinear);
  dkCmdBufBlitImage(cmd_, &src_view, &src_rect, &dst_view, &dst_rect, blit_flags, 0);
  dkCmdBufBarrier(cmd_, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
  const DkCmdList list = dkCmdBufFinishList(cmd_);
  {
    std::lock_guard queue_lock(QueueLock());
    dkQueueSubmitCommands(device_->queue, list);
    dkQueueSignalFence(device_->queue, &fences_[slice], true);
    fence_used_[slice] = true;
    dkQueueFlush(device_->queue);
    dkQueuePresentImage(device_->queue, swap_chain_->swapchain, int(image_index));
  }
  return true;
}

bool Deko3DPresenter::CaptureGuestOutput(RawImage& image_out) {
  std::lock_guard<std::mutex> cap_lock(capture_mutex_);
  uint32_t mailbox_index = UINT32_MAX;
  GuestOutputProperties properties;
  auto consumer_lock = ConsumeGuestOutput(mailbox_index, &properties, nullptr);
  if (mailbox_index == UINT32_MAX || !guest_output_slots_[mailbox_index].texture) {
    return false;
  }
  const GuestOutputSlot& slot = guest_output_slots_[mailbox_index];
  const uint32_t w = slot.width;
  const uint32_t h = slot.height;
  const size_t bytes = size_t(w) * h * 4u;

  DkMemBlockMaker mbm;
  dkMemBlockMakerDefaults(&mbm, device_->dk, uint32_t((bytes + 0xFFFu) & ~0xFFFu));
  mbm.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
  DkMemBlock readback = dkMemBlockCreate(&mbm);
  if (!readback) {
    return false;
  }

  DkCmdBufMaker cbm;
  dkCmdBufMakerDefaults(&cbm, device_->dk);
  DkCmdBuf cap_cmd = dkCmdBufCreate(&cbm);
  DkMemBlock cap_mem = nullptr;
  {
    DkMemBlockMaker cm;
    dkMemBlockMakerDefaults(&cm, device_->dk, 4096);
    cm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    cap_mem = dkMemBlockCreate(&cm);
  }
  if (!cap_cmd || !cap_mem) {
    if (cap_cmd) dkCmdBufDestroy(cap_cmd);
    if (cap_mem) dkMemBlockDestroy(cap_mem);
    dkMemBlockDestroy(readback);
    return false;
  }

  dkCmdBufAddMemory(cap_cmd, cap_mem, 0, 4096);
  DkImageView sv;
  dkImageViewDefaults(&sv, &slot.texture->image);
  const DkImageRect rect{0, 0, 0, w, h, 1};
  const DkCopyBuf dst{dkMemBlockGetGpuAddr(readback), w * 4u, uint32_t(bytes)};
  dkCmdBufCopyImageToBuffer(cap_cmd, &sv, &rect, &dst, 0);
  dkCmdBufBarrier(cap_cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
  const DkCmdList list = dkCmdBufFinishList(cap_cmd);
  DkFence done{};
  dkQueueSubmitCommands(device_->queue, list);
  dkQueueSignalFence(device_->queue, &done, true);
  dkQueueFlush(device_->queue);
  dkFenceWait(&done, -1);

  armDCacheFlush(dkMemBlockGetCpuAddr(readback), bytes);
  const auto* src_bytes = static_cast<const uint8_t*>(dkMemBlockGetCpuAddr(readback));
  image_out.width = w;
  image_out.height = h;
  image_out.stride = size_t(w) * 4u;
  image_out.data.resize(bytes);
  // Convert BGRA8 -> RGBA8 for RawImage.
  for (size_t i = 0; i < bytes; i += 4) {
    image_out.data[i + 0] = src_bytes[i + 2];
    image_out.data[i + 1] = src_bytes[i + 1];
    image_out.data[i + 2] = src_bytes[i + 0];
    image_out.data[i + 3] = 0xFF;
  }

  dkCmdBufDestroy(cap_cmd);
  dkMemBlockDestroy(cap_mem);
  dkMemBlockDestroy(readback);
  return true;
}

}  // namespace rex::ui::deko3d
