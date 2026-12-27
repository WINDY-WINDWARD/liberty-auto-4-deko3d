/**
 * @file    gpu/overlay/app_integration.cpp
 */
#include "renut_engine/gpu/overlay/app_integration.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <thread>
#include <utility>

#include <imgui.h>
#include <rex/runtime.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/windowed_app_context.h>

#include "renut_engine/gpu/backend/lsfg_deko3d_bridge.h"
#include "renut_engine/gpu/backend/native_window.h"
#include "renut_engine/gpu/log.h"
#include "renut_engine/gpu/overlay/overlay_drawer.h"
#include "renut_engine/gpu/overlay/overlay_ui.h"
#include "renut_engine/gpu/backend/video.h"

namespace renut::gpu {

namespace {

// On-screen FPS counter, shown while /switch/gta4nx/fps_overlay.flag exists.
// The rate of presented swap images comes from the LSFG present worker when
// it is active, and the real frame rate comes from Video::PresentCount.
class FpsOverlayDialog : public rex::ui::ImGuiDialog {
public:
  explicit FpsOverlayDialog(rex::ui::ImGuiDrawer *drawer) : ImGuiDialog(drawer) {}

protected:
  void OnDraw(ImGuiIO &io) override {
    if (io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f)
      return;
    const uint64_t real_count = Video::PresentCount();
    const uint64_t shown_count = lsfg_bridge::PresentedCount();
    const bool lsfg_on = lsfg_bridge::Active();
    const auto now = std::chrono::steady_clock::now();
    if (!started_) {
      started_ = true;
      start_ = now;
      last_real_ = real_count;
      last_shown_ = shown_count;
    } else {
      const double dt = std::chrono::duration<double>(now - start_).count();
      if (dt >= 0.4) {
        real_fps_ = double(real_count - last_real_) / dt;
        shown_fps_ = lsfg_on ? double(shown_count - last_shown_) / dt : real_fps_;
        last_real_ = real_count;
        last_shown_ = shown_count;
        start_ = now;
      }
    }
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 20.0f, 20.0f), ImGuiCond_Always,
                            ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    constexpr ImGuiWindowFlags kFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##gta4_fps", nullptr, kFlags)) {
      ImGui::SetWindowFontScale(1.6f);
      if (lsfg_on) {
        ImGui::Text("FPS %.1f", shown_fps_);
        ImGui::Text("real %.1f", real_fps_);
      } else {
        ImGui::Text("FPS %.1f", real_fps_);
      }
    }
    ImGui::End();
  }

private:
  bool started_ = false;
  uint64_t last_real_ = 0, last_shown_ = 0;
  double real_fps_ = 0.0, shown_fps_ = 0.0;
  std::chrono::steady_clock::time_point start_{};
};

void UpdateFpsDialog(rex::ui::ImGuiDrawer *drawer) {
  if (!drawer)
    return;
  static FpsOverlayDialog *dialog = nullptr;
  static bool on = false;
  static std::chrono::steady_clock::time_point next_check{};
  const auto now = std::chrono::steady_clock::now();
  if (next_check.time_since_epoch().count() == 0 || now >= next_check) {
    next_check = now + std::chrono::milliseconds(250);
    FILE *f = std::fopen("sdmc:/switch/gta4nx/fps_overlay.flag", "rb");
    on = f != nullptr;
    if (f)
      std::fclose(f);
  }
  if (on && !dialog) {
    dialog = new FpsOverlayDialog(drawer);
    drawer->AddDialog(dialog);
  } else if (!on && dialog) {
    drawer->RemoveDialog(dialog);
    delete dialog;
    dialog = nullptr;
  }
}

// The SDK's menus (F3, F4, console, achievements), drawn by its ImGuiDrawer
// on the UI thread, which owns their ImGui; OverlayDrawer records the frame
// for Present to draw.
void RecordSdkMenus(rex::ui::ImGuiDrawer *drawer) {
  UpdateFpsDialog(drawer);
  uint32_t width = 0, height = 0;
#if THEFT4_RENUT_ENGINE
  // theft4: this SDK's ImGuiDrawer (v0.9) has no HasDialogs(); a frame with no dialog records nothing (below).
  const bool has_dialogs = drawer != nullptr;
#else
  const bool has_dialogs = drawer && drawer->HasDialogs();
#endif
  if (!drawer || !has_dialogs || !GetRenderWindowPixelSize(width, height) || !width ||
      !height) {
    OverlayDrawer::ClearLatest();
    return;
  }
  const uint64_t recorded = OverlayDrawer::FramesRecorded();
  rex::ui::AppUIDrawContext ctx(width, height);
  drawer->Draw(ctx);
  if (OverlayDrawer::FramesRecorded() == recorded)
    OverlayDrawer::ClearLatest();
}

// Records the SDK's menus and drives Video::PresentOverlayOnly for the whole
// session. Ticks come from their own thread: a UI-thread tick that re-queues
// itself would starve the UI thread's event processing.
class OverlayPump {
public:
  void Start(rex::ui::WindowedAppContext &app_context,
             std::function<rex::ui::ImGuiDrawer *()> imgui_drawer) {
    Stop();
    stop_.store(false, std::memory_order_release);
    pending_.store(false, std::memory_order_release);
    thread_ = std::thread([this, &app_context, imgui_drawer = std::move(imgui_drawer)] {
      while (!stop_.load(std::memory_order_acquire)) {
        if (!pending_.exchange(true, std::memory_order_acq_rel)) {
          app_context.CallInUIThreadDeferred([this, imgui_drawer] {
            RecordSdkMenus(imgui_drawer());
            Video::PresentOverlayOnly();
            pending_.store(false, std::memory_order_release);
          });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
      }
    });
  }

  void Stop() {
    stop_.store(true, std::memory_order_release);
    if (thread_.joinable())
      thread_.join();
  }

  ~OverlayPump() { Stop(); }

private:
  std::thread thread_;
  std::atomic<bool> stop_{true};
  std::atomic<bool> pending_{false};
};

OverlayPump g_pump;

} // namespace

void ConfigureRuntime(rex::RuntimeConfig &config) {
  config.graphics = nullptr;
  config.gpu_plugin.clear();
}

std::unique_ptr<rex::ui::ImmediateDrawer> CreateOverlayDrawer() {
  return std::make_unique<OverlayDrawer>();
}

bool StartRenderer(rex::ui::WindowedAppContext &app_context,
                   std::function<rex::ui::ImGuiDrawer *()> imgui_drawer) {
  if (!Video::CreateHostDevice()) {
    RGPU_ERROR("Renderer initialisation failed");
    return false;
  }
  // reNut's own overlay (overlay_ui.h), built on the UI thread with the SDK's.
#if !defined(__SWITCH__)
  if (!overlay::Start([&app_context](std::function<void()> build) {
        app_context.CallInUIThreadDeferred(std::move(build));
      }))
    RGPU_WARN("Overlay input unavailable: no game window");
#else
  // banjo-nx: not on the Switch. Its Dear ImGui there is the SDK's one copy (gpu.cmake), whose current context the
  // SDK switches from any thread: the reason Renut builds its own copy elsewhere.
#endif

  // The SDK's own menus: recorded on the UI thread by the pump, drawn here
  // from the latest recording, so Present never waits for the UI thread.
  Video::SetOverlayHook([](plume::RenderCommandList *cmd, plume::RenderFramebuffer *framebuffer,
                           uint32_t width, uint32_t height) {
    OverlayDrawer::DrawLatestLocked(cmd, framebuffer, width, height);
  });

  g_pump.Start(app_context, std::move(imgui_drawer));
  return true;
}

void OnWindowResized() {
  Video::RequestResize();
}

void ShutdownRenderer() {
  g_pump.Stop();
  overlay::Stop();
  Video::BeginShutdown();
}

} // namespace renut::gpu
