/**
 * @file        ui/windowed_app_main_switch.cpp
 * @brief       Entry point for windowed applications on Nintendo Switch
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>

#include <cstdio>

#include <rex/cvar.h>
#include <rex/diagnostics/policy.h>
#include <rex/logging.h>
#include <rex/ui/windowed_app.h>
#include <rex/ui/windowed_app_context_switch.h>
#include "rex/ui/switch_apm.h"

#include <cstdio>

extern "C" void RexSwitchGpuProfilePrepare(void);

// Only the syscall header: switch.h drags typedefs that collide with rex.
extern "C" {
#include <switch/types.h>
// libnx runtime internals used for the exit below.
extern u32 __nx_applet_exit_mode;
NX_NORETURN void __libnx_exit(int rc);
// switch/runtime/devices/romfs_dev.h (romfsInit() is a macro over this).
Result romfsMountSelf(const char* name);
}

#if defined(GTA4NX_PGO)
extern "C" void __gcov_dump(void);
#endif

namespace {

// Returning from main is not a clean exit for this runtime on Switch. libnx
// never runs .fini_array, so static destructors do not run, and any thread
// owned by a global object (the TimerQueue dispatcher, and in a title the
// guest, GPU and audio threads) outlives the NRO. hbloader then loads hbmenu
// into the same process while those threads still own stacks aliased out of
// the heap, and hbmenu data-aborts on the first heap page it touches (seen on
// console with uiprobe; the Atmosphere report showed the TimerQueue thread
// still waiting in TimerThreadMain). The process has to end instead, which
// takes every thread down with it.
//
// Ending it directly is not right either: svcExitProcess, with or without
// __appExit first, is reported by the system as "closed because an error
// occurred", with no crash report (seen on console). An application must ask
// the system to close it. libnx does that when __nx_applet_exit_mode is 1: its
// applet cleanup installs _appletExitProcess as the exit function, which sends
// ISelfController::Exit and sleeps until the system terminates the process
// (read from libnx's _appletCleanup in the linked binary). __libnx_exit runs
// that path after closing the services, without returning to hbloader.
[[noreturn]] void ExitProcess(int result) {
  REXLOG_INFO("Switch: exiting process ({})", result);
#if defined(GTA4NX_PGO)
  // Write the GCC profile counters to the SD (.gcda) before the process ends.
  __gcov_dump();
#endif
  rex::FlushLogging();
  std::fflush(nullptr);
  __nx_applet_exit_mode = 1;
  __libnx_exit(result);
}

}  // namespace

int main(int argc, char* argv[]) {
  // The NRO's RomFS holds the title's resources (rex::filesystem::
  // GetResourcesFolder()). An NRO without one fails here harmlessly.
  const Result romfs_result = romfsMountSelf("romfs");
  auto remaining = rex::cvar::Init(argc, argv);
  rex::cvar::ApplyEnvironment();
  // The REXLOG macros are gated on the diagnostics policy (see
  // windowed_app_main_sdl.cpp); without this call every log line is
  // suppressed and a hang leaves no trace. On Switch the log is the only
  // window into the title, so logging is always on (only logging: the other
  // categories add instrumentation cost).
  // (The Vulkan category, which also logs the driver's own errors, turns on
  // per-frame verbose renderer logging too; it is left for diagnostic builds.)
  // logs/rex/perfil_gpu.flag next to the NRO: also the renderer's pass profile
  // (GPU timestamps per pass), armed later by the profile thread.
  const bool perfil_gpu = [] {
    if (FILE* f = std::fopen("sdmc:/switch/gta4nx/logs/rex/perfil_gpu.flag", "rb")) {
      std::fclose(f);
      return true;
    }
    return false;
  }();
  rex::diagnostics::Configure(true, perfil_gpu ? "logging,native-profiler" : "logging");
  if (perfil_gpu) RexSwitchGpuProfilePrepare();
  // Render at the console's own 1280x720 in both modes. Docked it otherwise
  // follows the TV's 1920x1080: 2.25x the pixels (the boat cutscene measured
  // 64 ms of GPU per frame at 1080p). The presenter scales 720p to the screen.
  // Only applies while the "resolution" cvar is left at its default.
  if (!rex::cvar::HasNonDefaultValue("resolution")) {
    rex::cvar::SetFlagByName("resolution", "720p");
  }
  rex::InitLoggingEarly();
  REXLOG_INFO("Switch: romfs mount 0x{:X}", romfs_result);
  // Clocks (switch_apm.cpp): CPU 1785 / GPU 921 / memory 1600 MHz, the
  // console's own boost and docked table, set with clkrst and kept by the
  // profile thread. With relogios_normais.flag on the SD: only the official
  // apm handheld profile (GPU 460.8 MHz), as before.
  if (RexSwitchRelojesNormales()) {
    RexSwitchApmPedirGpuMhz(460);
    RexSwitchApmAplicar();
  } else {
    RexSwitchRelojesPedir(1785, 921, 1600);
  }

  int result;
  {
    rex::ui::SwitchWindowedAppContext app_context;
    if (!app_context.Initialize()) {
      ExitProcess(EXIT_FAILURE);
    }

    std::unique_ptr<rex::ui::WindowedApp> app = rex::ui::GetWindowedAppCreator()(app_context);

    // Match remaining positional args to the app's expected options.
    const auto& option_names = app->GetPositionalOptions();
    std::map<std::string, std::string> parsed;
    size_t count = std::min(remaining.size(), option_names.size());
    for (size_t i = 0; i < count; ++i) {
      parsed[option_names[i]] = remaining[i];
    }
    app->SetParsedArguments(std::move(parsed));

    const bool initialized = app->OnInitialize();
    if (!initialized) {
      REXLOG_ERROR("Switch: app initialization failed");
    }
    result = initialized ? app_context.RunMainMessageLoop() : EXIT_FAILURE;

    app->InvokeOnDestroy();
  }
  ExitProcess(result);
}
