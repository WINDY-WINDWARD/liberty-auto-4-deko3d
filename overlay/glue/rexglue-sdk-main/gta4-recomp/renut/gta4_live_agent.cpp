// Lightweight live telemetry and control channel for the GTA IV Switch test build.
//
// A low-priority thread on the console listens on TCP port 5001. Commands are
// one text line; replies are one text line, except TAIL which sends a byte
// count line and the raw bytes. Nothing here pauses the game or takes its
// locks; STATUS reads atomics and the frame-stats snapshot.

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>

#include "renut_engine/gpu/backend/lsfg_deko3d_bridge.h"
#include "renut_engine/gpu/banjo_renut_tuning.h"
#include "renut_engine/perf/frame_stats.h"

#if REX_PLATFORM_SWITCH
#include <switch.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <malloc.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

extern "C" void Gta4LiveAgentEnsureStarted(void);
#if REX_PLATFORM_SWITCH
extern "C" void RexSwitchArenaStats(uint64_t out[2]);
#endif
extern "C" void __gcov_dump(void) __attribute__((weak));
extern std::atomic<uint64_t> g_sa2_game_frames;

namespace {

constexpr uint16_t kLivePort = 5001;
constexpr int kMaxTailBytes = 256 * 1024;

std::atomic<bool> g_started{false};

#if REX_PLATFORM_SWITCH
Thread g_agent_thread{};

void SendAll(int fd, const char* data, size_t size) {
  while (size) {
    const ssize_t n = send(fd, data, size, 0);
    if (n <= 0)
      return;
    data += n;
    size -= size_t(n);
  }
}

void Reply(int fd, const char* fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  const int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n <= 0)
    return;
  const size_t len = size_t(n) < sizeof buf ? size_t(n) : sizeof buf - 1;
  SendAll(fd, buf, len);
}

bool SetKey(const std::string& key, const std::string& value) {
  char* end = nullptr;
  const long n = std::strtol(value.c_str(), &end, 10);
  const bool int_ok = end != value.c_str() && *end == '\0';
  if (key == "lsfg_mode" && int_ok && n >= 0 && n <= 3) {
    renut::gpu::lsfg_bridge::SetMode(int(n));
    return true;
  }
  if (key == "lsfg_quality" && int_ok && (n == 0 || n == 1))
    return rex::cvar::SetFlagByName("deko3d_lsfg_performance", n ? "true" : "false");
  if (key == "lsfg_max_height" && int_ok && n >= 360 && n <= 1080)
    return rex::cvar::SetFlagByName("deko3d_lsfg_max_height", std::to_string(n));
  if (key == "draw_distance") {
    char* dend = nullptr;
    const double d = std::strtod(value.c_str(), &dend);
    if (dend != value.c_str() && *dend == '\0' && d >= 0.25 && d <= 2.0) {
      char tmp[32];
      std::snprintf(tmp, sizeof tmp, "%.3f", d);
      return rex::cvar::SetFlagByName("gta4_draw_distance_scale", tmp);
    }
    return false;
  }
  if (key == "render_height" && int_ok &&
      (n == 480 || n == 540 || n == 720 || n == 1080))
    return rex::cvar::SetFlagByName("gta4_renut_render_height", std::to_string(n));
  if (key == "far_clip") {
    char* dend = nullptr;
    const double d = std::strtod(value.c_str(), &dend);
    if (dend != value.c_str() && *dend == '\0' && d >= 0.0 && d <= 10000.0) {
      if (d == 0.0 || d >= 100.0) {
        char tmp[32];
        std::snprintf(tmp, sizeof tmp, "%.1f", d);
        return rex::cvar::SetFlagByName("gta4_far_clip_max", tmp);
      }
    }
    return false;
  }
  if (key == "gpu_profile" && int_ok && n >= 0 && n <= 600)
    return rex::cvar::SetFlagByName("renut_gpu_profile", std::to_string(n));
  if (key == "fps_overlay" && int_ok && (n == 0 || n == 1))
    return rex::cvar::SetFlagByName("gta4_fps_overlay", n ? "true" : "false");
  if (key == "aniso" && int_ok && (n == 1 || n == 2 || n == 4 || n == 8 || n == 16))
    return rex::cvar::SetFlagByName("renut_anisotropic_filtering", n == 1 ? "Game" : std::to_string(n) + "x");
  if (key == "post_high" && int_ok && (n == 0 || n == 1))
    return rex::cvar::SetFlagByName("renut_post_process_precision", n ? "High" : "Game");
  if (key == "store_cards_verify" && int_ok && (n == 0 || n == 1)) {
    banjo::renut_gpu::SetStoreCardsVerify(n != 0);
    return true;
  }
  return false;
}

void HandleTail(int fd, const std::string& which, long want) {
  const char* path = nullptr;
  if (which == "gta4")
    path = "sdmc:/switch/gta4nx/gta4.log";
  else if (which == "perfil")
    path = "sdmc:/switch/gta4nx/logs/rex/rex_perfil.log";
  else if (which == "deko3d")
    path = "sdmc:/switch/gta4nx/deko3d.log";
  if (!path) {
    Reply(fd, "ERR unknown log\n");
    return;
  }
  if (want <= 0)
    want = 8192;
  if (want > kMaxTailBytes)
    want = kMaxTailBytes;
  FILE* f = std::fopen(path, "rb");
  if (!f) {
    Reply(fd, "ERR cannot open\n");
    return;
  }
  std::fseek(f, 0, SEEK_END);
  const long size = std::ftell(f);
  long start = size > want ? size - want : 0;
  std::fseek(f, start, SEEK_SET);
  std::string data;
  data.resize(size_t(size - start));
  const size_t got = data.empty() ? 0 : std::fread(data.data(), 1, data.size(), f);
  std::fclose(f);
  data.resize(got);
  Reply(fd, "OK %zu\n", data.size());
  SendAll(fd, data.data(), data.size());
}

void HandleCommand(int fd, std::string cmd) {
  while (!cmd.empty() && (cmd.back() == '\r' || cmd.back() == '\n' || cmd.back() == ' '))
    cmd.pop_back();
  if (cmd == "PING") {
    Reply(fd, "PONG\n");
    return;
  }
  if (cmd == "HELP") {
    Reply(fd, "OK STATUS|SET <key> <value>|TAIL <gta4|perfil|deko3d> [bytes]|LOG <text>|PGO_DUMP|PING\n");
    return;
  }
  if (cmd == "STATUS") {
    const auto s = renut::frame_stats::Get();
    const auto c = banjo::renut_gpu::GetLiveCounters();
    uint64_t ar[2] = {};
#if REX_PLATFORM_SWITCH
    RexSwitchArenaStats(ar);
    const struct mallinfo mi = mallinfo();
    const uint64_t heap_used = uint64_t(mi.uordblks) >> 20;
    const uint64_t heap_free = uint64_t(mi.fordblks) >> 20;
#else
    const uint64_t heap_used = 0, heap_free = 0;
#endif
    Reply(fd,
          "OK fps=%.2f frame_ms=%.2f worst_ms=%.2f render_ms=%.2f gpu_ms=%.2f lsfg_mode=%d lsfg_active=%d "
          "frames=%llu shown=%llu acquired=%llu exact=%llu exact_mb=%.1f cards_clean=%llu clean_mb=%.1f "
          "cards_dirty=%llu cards_missed=%llu streams=%llu ranges=%llu cache_mb=%.1f pool_mb=%.1f "
          "arena_used_mb=%llu arena_res_mb=%llu heap_used_mb=%llu heap_free_mb=%llu\n",
          s.fps, s.frame_ms, s.worst_ms,
          s.render_thread_known ? s.render_thread_ms : 0.0,
          s.gpu_known ? s.gpu_ms : 0.0,
          renut::gpu::lsfg_bridge::Mode(), renut::gpu::lsfg_bridge::Active() ? 1 : 0,
          (unsigned long long)g_sa2_game_frames.load(std::memory_order_relaxed),
          (unsigned long long)renut::gpu::lsfg_bridge::PresentedCount(),
          (unsigned long long)renut::gpu::lsfg_bridge::ShownAcquireCount(),
          (unsigned long long)c.exact_checks, double(c.exact_bytes) / (1024.0 * 1024.0),
          (unsigned long long)c.cards_clean, double(c.cards_clean_bytes) / (1024.0 * 1024.0),
          (unsigned long long)c.cards_dirty, (unsigned long long)c.cards_missed,
          (unsigned long long)c.streams, (unsigned long long)c.index_ranges,
          double(c.cache_bytes) / (1024.0 * 1024.0), double(c.pool_bytes) / (1024.0 * 1024.0),
          (unsigned long long)(ar[0] >> 20), (unsigned long long)(ar[1] >> 20),
          (unsigned long long)heap_used, (unsigned long long)heap_free);
    return;
  }
  if (cmd.rfind("SET ", 0) == 0) {
    const size_t sp = cmd.find(' ', 4);
    if (sp == std::string::npos) {
      Reply(fd, "ERR usage: SET <key> <value>\n");
      return;
    }
    const std::string key = cmd.substr(4, sp - 4);
    const std::string value = cmd.substr(sp + 1);
    const bool ok = SetKey(key, value);
    Reply(fd, ok ? "OK\n" : "ERR unsupported or out of range\n");
    return;
  }
  if (cmd.rfind("TAIL ", 0) == 0) {
    char which[32] = {};
    long bytes = 0;
    const int n = std::sscanf(cmd.c_str() + 5, "%31s %ld", which, &bytes);
    if (n < 1) {
      Reply(fd, "ERR usage: TAIL <gta4|perfil|deko3d> [bytes]\n");
      return;
    }
    HandleTail(fd, which, bytes);
    return;
  }
  if (cmd.rfind("LOG ", 0) == 0) {
    REXLOG_INFO("[live] {}", cmd.substr(4));
    Reply(fd, "OK\n");
    return;
  }
  if (cmd == "PGO_DUMP") {
    if (__gcov_dump) {
      __gcov_dump();
      Reply(fd, "OK\n");
    } else {
      Reply(fd, "ERR not a PGO build\n");
    }
    return;
  }
  Reply(fd, "ERR unknown command\n");
}

void RunServer() {
  const Result init = socketInitializeDefault();
  if (R_FAILED(init)) {
    REXLOG_WARN("[live] socketInitializeDefault failed: 0x{:08X}; live agent off", init);
    return;
  }
  const int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd < 0) {
    REXLOG_WARN("[live] socket() failed");
    return;
  }
  int yes = 1;
  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(kLivePort);
  if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
      listen(listen_fd, 2) != 0) {
    REXLOG_WARN("[live] bind/listen on {} failed", kLivePort);
    close(listen_fd);
    return;
  }
  REXLOG_INFO("[live] agent listening on port {}", kLivePort);

  for (;;) {
    sockaddr_in peer{};
    socklen_t peer_len = sizeof peer;
    const int fd = accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (fd < 0) {
      svcSleepThread(100 * 1000 * 1000);
      continue;
    }
    timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    char buf[512];
    const ssize_t got = recv(fd, buf, sizeof buf - 1, 0);
    if (got > 0) {
      buf[got] = '\0';
      HandleCommand(fd, std::string(buf));
    }
    close(fd);
  }
}

void AgentEntry(void*) { RunServer(); }
#endif

}  // namespace

extern "C" void Gta4LiveAgentEnsureStarted(void) {
#if REX_PLATFORM_SWITCH
  if (g_started.exchange(true))
    return;
  const Result rc = threadCreate(&g_agent_thread, AgentEntry, nullptr, nullptr, 0x20000, 0x2C, -2);
  if (R_FAILED(rc)) {
    REXLOG_WARN("[live] thread create failed: 0x{:08X}; live agent off", rc);
    return;
  }
  threadStart(&g_agent_thread);
#endif
}
