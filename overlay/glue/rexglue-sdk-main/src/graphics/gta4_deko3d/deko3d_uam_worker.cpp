// Private UAM worker copy shim. This object is linked with one localized copy
// of libuamlib.a; the localize script keeps only the gta4_uamwN_* exports global.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <uam_api.h>

#ifndef GTA4_UAM_WORKER
#error "GTA4_UAM_WORKER must be defined to 1 or 2"
#endif

#define GTA4_UAM_JOIN3_(a, b, c) a##b##c
#define GTA4_UAM_JOIN3(a, b, c) GTA4_UAM_JOIN3_(a, b, c)
#define GTA4_UAM_SYMBOL(name) GTA4_UAM_JOIN3(gta4_uamw, GTA4_UAM_WORKER, name)

extern "C" {

void GTA4_UAM_SYMBOL(_init)(bool resident_frontend) {
  uam::init(resident_frontend);
}

void GTA4_UAM_SYMBOL(_shutdown)() {
  uam::shutdown();
}

int GTA4_UAM_SYMBOL(_compile_fast)(int stage, const char* glsl,
                                   std::vector<uint8_t>* out_dksh, std::string* out_log) {
  if (!glsl || !out_dksh || !out_log) return 0;
  uam::Result result = uam::compileFast(static_cast<uam::Stage>(stage), glsl);
  *out_dksh = std::move(result.dksh);
  *out_log = std::move(result.log);
  return result.ok ? 1 : 0;
}

}  // extern "C"
