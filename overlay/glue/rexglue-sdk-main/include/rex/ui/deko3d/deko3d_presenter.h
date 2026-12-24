#pragma once
/**
 * @file    gta4-deko3d/ui/deko3d_presenter.h
 * @brief   Native Deko3D implementation of rex::ui::Presenter for GTA IV Switch.
 */

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

#include <deko3d.h>
#include <plume_deko3d.h>
#include <rex/ui/presenter.h>
#include <rex/ui/surface.h>

namespace rex::ui::deko3d {

class Deko3DUIDrawContext final : public UIDrawContext {
 public:
  Deko3DUIDrawContext(Presenter& presenter, uint32_t render_target_width,
                      uint32_t render_target_height, DkCmdBuf cmd,
                      const DkImageView* target_view, uint64_t submission_index)
      : UIDrawContext(presenter, render_target_width, render_target_height),
        cmd_(cmd),
        target_view_(target_view),
        submission_index_(submission_index) {}

  DkCmdBuf cmd() const { return cmd_; }
  const DkImageView* target_view() const { return target_view_; }
  uint64_t submission_index() const { return submission_index_; }

 private:
  DkCmdBuf cmd_;
  const DkImageView* target_view_;
  uint64_t submission_index_;
};

class Deko3DGuestOutputRefreshContext final : public Presenter::GuestOutputRefreshContext {
 public:
  Deko3DGuestOutputRefreshContext(bool& is_8bpc_out_ref, plume::Deko3DTexture* texture,
                                    uint32_t width, uint32_t height,
                                    bool ever_written_previously)
      : Presenter::GuestOutputRefreshContext(is_8bpc_out_ref),
        texture_(texture),
        width_(width),
        height_(height),
        ever_written_previously_(ever_written_previously) {}

  plume::Deko3DTexture* texture() const { return texture_; }
  const DkImage& dk_image() const { return texture_->image; }
  uint32_t width() const { return width_; }
  uint32_t height() const { return height_; }
  bool ever_written_previously() const { return ever_written_previously_; }

 private:
  plume::Deko3DTexture* texture_;
  uint32_t width_;
  uint32_t height_;
  bool ever_written_previously_;
};

class Deko3DPresenter final : public Presenter {
 public:
  static std::unique_ptr<Deko3DPresenter> Create(HostGpuLossCallback host_gpu_loss_callback,
                                                 plume::Deko3DDevice* device);

  ~Deko3DPresenter() override;

  plume::Deko3DDevice* device() const { return device_; }

  Surface::TypeFlags GetSupportedSurfaceTypes() const override;
  bool CaptureGuestOutput(RawImage& image_out) override;
  // Presents a complete BGRA8 wait-screen frame directly on the swapchain.
  // Used by the first-launch shader cache build before the guest starts.
  bool PresentWaitScreen(const uint8_t* bgra, uint32_t width, uint32_t height);
  void ReleaseWaitScreenResources();

 protected:
  SurfacePaintConnectResult ConnectOrReconnectPaintingToSurfaceFromUIThread(
      Surface& new_surface, uint32_t new_surface_width, uint32_t new_surface_height,
      bool was_paintable, bool& is_vsync_implicit_out) override;
  void DisconnectPaintingFromSurfaceFromUIThreadImpl() override;

  bool RefreshGuestOutputImpl(
      uint32_t mailbox_index, uint32_t frontbuffer_width, uint32_t frontbuffer_height,
      std::function<bool(GuestOutputRefreshContext& context)> refresher,
      bool& is_8bpc_out_ref) override;

  PaintResult PaintAndPresentImpl(bool execute_ui_drawers) override;

 private:
  static constexpr uint32_t kCommandSlices = 3;
  static constexpr uint32_t kCommandSliceBytes = 128u * 1024u;

  struct GuestOutputSlot {
    std::unique_ptr<plume::Deko3DTexture> texture;
    uint32_t width = 0;
    uint32_t height = 0;
    bool ever_written = false;
  };

  struct OffscreenTarget {
    std::unique_ptr<plume::Deko3DTexture> texture;
    uint32_t width = 0;
    uint32_t height = 0;
  };

  Deko3DPresenter(HostGpuLossCallback host_gpu_loss_callback, plume::Deko3DDevice* device);
  bool InitializeSurfaceIndependent();
  bool EnsureGuestOutputSlot(uint32_t mailbox_index, uint32_t width, uint32_t height);
  bool EnsureOffscreenTarget(uint32_t width, uint32_t height);
  void RecordBlitToTarget(DkCmdBuf cmd, const DkImage& src, uint32_t src_w, uint32_t src_h,
                          const DkImage& dst, uint32_t dst_w, uint32_t dst_h,
                          const GuestOutputPaintFlow& flow);

  plume::Deko3DDevice* device_ = nullptr;
  std::unique_ptr<plume::Deko3DCommandQueue> command_queue_;
  std::unique_ptr<plume::Deko3DSwapChain> swap_chain_;

  std::array<GuestOutputSlot, kGuestOutputMailboxSize> guest_output_slots_;
  OffscreenTarget lsfg_target_;

  DkCmdBuf cmd_ = nullptr;
  DkMemBlock cmd_mem_ = nullptr;
  std::array<DkFence, kCommandSlices> fences_{};
  std::array<bool, kCommandSlices> fence_used_{};
  uint32_t slice_ = 0;
  uint64_t submission_index_ = 0;

  // Wait-screen staging and image (released before guest playback starts).
  DkMemBlock wait_staging_mem_ = nullptr;
  uint32_t wait_staging_capacity_ = 0;
  DkMemBlock wait_image_mem_ = nullptr;
  DkImage wait_image_{};
  uint32_t wait_image_width_ = 0;
  uint32_t wait_image_height_ = 0;

  std::mutex capture_mutex_;
};

}  // namespace rex::ui::deko3d
