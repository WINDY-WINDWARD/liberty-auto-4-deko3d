#pragma once
// Serializes access to uam, which is single-threaded and also used for the
// fixed fullscreen shaders (resolve, depth handoff, present).
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace rex::graphics::gta4_deko3d {

std::mutex& UamCompileMutex();
// Must be called with UamCompileMutex() held. Initializes uam once.
void EnsureUamInitializedLocked();
// Compiles GLSL on a dedicated thread with a large stack (uam recursion).
// Serialized internally with the backend compiler thread.
bool CompileUamShader(bool vertex_stage, const std::string& glsl,
                      std::vector<uint8_t>& out_dksh, std::string& out_log);

}  // namespace rex::graphics::gta4_deko3d
