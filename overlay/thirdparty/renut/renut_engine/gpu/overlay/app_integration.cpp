/**
 * @file    gpu/overlay/app_integration.cpp
 */
#include "renut_engine/gpu/overlay/app_integration.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>
#include <utility>

#include <imgui.h>
#include <rex/cvar.h>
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
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif

// Guest frames the game has presented (gta4_renut_compat.cpp, incremented on
// every guest D3DDevice_Swap).
extern std::atomic<uint64_t> g_sa2_game_frames;
// Live telemetry/control agent on TCP 5001 (gta4_live_agent.cpp).
extern "C" void Gta4LiveAgentEnsureStarted(void);

namespace renut::gpu {

REXCVAR_DEFINE_BOOL(gta4_fps_overlay, true, "GTA IV/Performance",
                    "Show the on-screen FPS overlay.");

namespace {

// On-screen FPS counter, shown while gta4_fps_overlay is set or
// /switch/gta4nx/fps_overlay.flag exists. The real frame rate comes from
// g_sa2_game_frames (guest swaps), and the shown frame rate from the swapchain
// images the LSFG present thread acquires while it is active.
class FpsOverlayDialog : public rex::ui::ImGuiDialog {
public:
  explicit FpsOverlayDialog(rex::ui::ImGuiDrawer *drawer) : ImGuiDialog(drawer) {}

protected:
  void OnDraw(ImGuiIO &io) override {
    if (io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f)
      return;
    const uint64_t real_count = g_sa2_game_frames.load(std::memory_order_relaxed);
    const uint64_t shown_count = lsfg_bridge::ShownAcquireCount();
    const bool lsfg_on = lsfg_bridge::Active();
    const auto now = std::chrono::steady_clock::now();
    if (!started_) {
      started_ = true;
      start_ = now;
      last_real_ = real_count;
      last_shown_ = shown_count;
      last_lsfg_on_ = lsfg_on;
    } else if (lsfg_on != last_lsfg_on_) {
      // LSFG toggled: start a new window so the shown baseline is clean.
      last_lsfg_on_ = lsfg_on;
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
  bool last_lsfg_on_ = false;
  uint64_t last_real_ = 0, last_shown_ = 0;
  double real_fps_ = 0.0, shown_fps_ = 0.0;
  std::chrono::steady_clock::time_point start_{};
};

// Trims leading and trailing spaces, tabs, CR and LF.
std::string TrimAscii(std::string s) {
  const size_t begin = s.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos)
    return {};
  const size_t end = s.find_last_not_of(" \t\r\n");
  return s.substr(begin, end - begin + 1);
}

// Integer value of a perf_menu.ini value, or -1 when it is not a number.
// allow_bool_words also accepts "true" (1) and "false" (0).
int ParsePerfInt(const std::string &v, bool allow_bool_words) {
  if (allow_bool_words) {
    if (v == "true")
      return 1;
    if (v == "false")
      return 0;
  }
  char *end = nullptr;
  const long n = std::strtol(v.c_str(), &end, 10);
  if (end == v.c_str() || *end != '\0')
    return -1;
  return int(n);
}

// Floating-point value of a perf_menu.ini value, or -1.0 when it is not a number.
double ParsePerfDouble(const std::string &v) {
  char *end = nullptr;
  const double d = std::strtod(v.c_str(), &end);
  if (end == v.c_str() || *end != '\0')
    return -1.0;
  return d;
}

// Reads sdmc:/switch/gta4nx/perf_menu.ini ([perf] section) every 500 ms on the
// calling pump thread and applies the changed, validated keys. No thread is
// created. A missing file is ignored silently.
void PollPerfMenu() {
  Gta4LiveAgentEnsureStarted();
  static std::chrono::steady_clock::time_point next_poll{};
  const auto now = std::chrono::steady_clock::now();
  if (now < next_poll)
    return;
  next_poll = now + std::chrono::milliseconds(500);
  FILE *f = std::fopen("sdmc:/switch/gta4nx/perf_menu.ini", "r");
  if (!f)
    return;
  int fps_overlay = -1, lsfg_mode = -1, lsfg_quality = -1, lsfg_max_height = -1,
      gpu_profile = -1, tiled_cache = -1, data_only_inv = -1, vs_input_mask = -1,
      render_height = -1, aniso = -1, post_high = -1;
  double draw_distance = -1.0, far_clip = -1.0;
  char buf[256];
  bool in_perf = true;  // Flat key=value files without a section also count.
  while (std::fgets(buf, sizeof buf, f)) {
    const std::string line = TrimAscii(buf);
    if (line.empty() || line[0] == ';' || line[0] == '#')
      continue;
    if (line[0] == '[') {
      in_perf = (line == "[perf]");
      continue;
    }
    if (!in_perf)
      continue;
    const size_t eq = line.find('=');
    if (eq == std::string::npos)
      continue;
    const std::string key = TrimAscii(line.substr(0, eq));
    const std::string value = TrimAscii(line.substr(eq + 1));
    if (key == "fps_overlay")
      fps_overlay = ParsePerfInt(value, true);
    else if (key == "lsfg_mode")
      lsfg_mode = ParsePerfInt(value, false);
    else if (key == "lsfg_quality")
      lsfg_quality = ParsePerfInt(value, true);
    else if (key == "lsfg_max_height")
      lsfg_max_height = ParsePerfInt(value, false);
    else if (key == "gpu_profile")
      gpu_profile = ParsePerfInt(value, false);
    else if (key == "tiled_cache")
      tiled_cache = ParsePerfInt(value, true);
    else if (key == "data_only_inv")
      data_only_inv = ParsePerfInt(value, true);
    else if (key == "vs_input_mask")
      vs_input_mask = ParsePerfInt(value, true);
    else if (key == "draw_distance")
      draw_distance = ParsePerfDouble(value);
    else if (key == "far_clip")
      far_clip = ParsePerfDouble(value);
    else if (key == "render_height")
      render_height = ParsePerfInt(value, false);
    else if (key == "aniso")
      aniso = ParsePerfInt(value, false);
    else if (key == "post_high")
      post_high = ParsePerfInt(value, true);
  }
  std::fclose(f);
  static struct {
    int fps_overlay = -1, lsfg_mode = -1, lsfg_quality = -1, lsfg_max_height = -1,
        gpu_profile = -1, tiled_cache = -1, data_only_inv = -1, vs_input_mask = -1,
        render_height = -1, aniso = -1, post_high = -1;
    double draw_distance = -1.0, far_clip = -1.0;
  } last_applied;
  if ((fps_overlay == 0 || fps_overlay == 1) && fps_overlay != last_applied.fps_overlay) {
    rex::cvar::SetFlagByName("gta4_fps_overlay", fps_overlay ? "true" : "false");
    last_applied.fps_overlay = fps_overlay;
  }
  if (lsfg_mode >= 0 && lsfg_mode <= 3 && lsfg_mode != last_applied.lsfg_mode) {
    lsfg_bridge::SetMode(lsfg_mode);
    last_applied.lsfg_mode = lsfg_mode;
  }
  if ((lsfg_quality == 0 || lsfg_quality == 1) &&
      lsfg_quality != last_applied.lsfg_quality) {
    rex::cvar::SetFlagByName("deko3d_lsfg_performance", lsfg_quality ? "true" : "false");
    last_applied.lsfg_quality = lsfg_quality;
  }
  // Bridge clamps below 500 up to 500 because quarter flow rejects smaller heights.
  if (lsfg_max_height >= 360 && lsfg_max_height <= 1080 &&
      lsfg_max_height != last_applied.lsfg_max_height) {
    rex::cvar::SetFlagByName("deko3d_lsfg_max_height", std::to_string(lsfg_max_height));
    last_applied.lsfg_max_height = lsfg_max_height;
  }
  if (gpu_profile >= 0 && gpu_profile <= 600 && gpu_profile != last_applied.gpu_profile) {
    rex::cvar::SetFlagByName("renut_gpu_profile", std::to_string(gpu_profile));
    last_applied.gpu_profile = gpu_profile;
  }
#if defined(PLUME_DEKO3D)
  if ((tiled_cache == 0 || tiled_cache == 1) && tiled_cache != last_applied.tiled_cache) {
    plume::g_deko3dOptions.tiledCache = tiled_cache != 0;
    last_applied.tiled_cache = tiled_cache;
  }
  if ((data_only_inv == 0 || data_only_inv == 1) && data_only_inv != last_applied.data_only_inv) {
    plume::g_deko3dOptions.dataOnlyInvalidate = data_only_inv != 0;
    last_applied.data_only_inv = data_only_inv;
  }
  if ((vs_input_mask == 0 || vs_input_mask == 1) && vs_input_mask != last_applied.vs_input_mask) {
    plume::g_deko3dOptions.vsInputMask = vs_input_mask != 0;
    last_applied.vs_input_mask = vs_input_mask;
  }
#endif
  if (draw_distance >= 0.25 && draw_distance <= 2.0 && draw_distance != last_applied.draw_distance) {
    rex::cvar::SetFlagByName("gta4_draw_distance_scale", std::to_string(draw_distance));
    last_applied.draw_distance = draw_distance;
  }
  if ((far_clip == 0.0 || (far_clip >= 100.0 && far_clip <= 10000.0)) &&
      far_clip != last_applied.far_clip) {
    rex::cvar::SetFlagByName("gta4_far_clip_max", std::to_string(far_clip));
    last_applied.far_clip = far_clip;
  }
  if ((render_height == 480 || render_height == 540 || render_height == 720 || render_height == 1080) &&
      render_height != last_applied.render_height) {
    rex::cvar::SetFlagByName("gta4_renut_render_height", std::to_string(render_height));
    last_applied.render_height = render_height;
  }
  if ((aniso == 1 || aniso == 2 || aniso == 4 || aniso == 8 || aniso == 16) &&
      aniso != last_applied.aniso) {
    rex::cvar::SetFlagByName("renut_anisotropic_filtering",
                             aniso == 1 ? "Game" : std::to_string(aniso) + "x");
    last_applied.aniso = aniso;
  }
  if ((post_high == 0 || post_high == 1) && post_high != last_applied.post_high) {
    rex::cvar::SetFlagByName("renut_post_process_precision", post_high ? "High" : "Game");
    last_applied.post_high = post_high;
  }
}

void UpdateFpsDialog(rex::ui::ImGuiDrawer *drawer) {
  if (!drawer)
    return;
  PollPerfMenu();
  static FpsOverlayDialog *dialog = nullptr;
  static bool flag_on = false;
  static std::chrono::steady_clock::time_point next_check{};
  const auto now = std::chrono::steady_clock::now();
  if (next_check.time_since_epoch().count() == 0 || now >= next_check) {
    next_check = now + std::chrono::milliseconds(250);
    FILE *f = std::fopen("sdmc:/switch/gta4nx/fps_overlay.flag", "rb");
    flag_on = f != nullptr;
    if (f)
      std::fclose(f);
  }
  const bool on = REXCVAR_GET(gta4_fps_overlay) || flag_on;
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
