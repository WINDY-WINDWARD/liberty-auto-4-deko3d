#pragma once
/**
 * @file    renut_engine/gpu/backend/lsfg_deko3d_bridge.h
 * @brief   LSFG-Deko3D frame-generation bridge for GTA IV Switch.
 *
 * Adapted from gtav-nx renut_engine/gpu/backend/lsfg_present.h to work with
 * Renut's deko3d present path (gpu/backend/present.cpp) and
 * /switch/gta4nx/lsfg shader caches.
 */

#include <cstdint>
#include <deko3d.h>

namespace plume {
struct Deko3DSwapChain;
}

namespace renut::gpu::lsfg_bridge {

// Returns 1 when LSFG frame generation is active for this present, 0 otherwise.
uint32_t Planned(uint32_t swap_images);

// True if the LSFG present worker has presented since the last Drain().
bool Active();

// Number of swapchain images the LSFG present worker has shown (generated
// plus real frames).
uint64_t PresentedCount();

// Drains all queued LSFG jobs and idles the LSFG present queue before
// Deko3DPresenter acquires a swapchain image directly or rebuilds the swapchain.
void Drain();

// Submits a completed real frame (matching the swapchain size/format) into the
// LSFG compute pipeline and hands the real + generated frames to the present thread.
void SubmitFrame(plume::Deko3DSwapChain* swap, const DkImage& real);

// Effective live LSFG mode: 0 off, 1-3 modes. Independent of the toml
// deko3d_lsfg_mode key.
int Mode();

// Sets the live LSFG mode, clamped to 0..3.
void SetMode(int mode);

// Number of swapchain images the LSFG present thread has acquired to display.
uint64_t ShownAcquireCount();

}  // namespace renut::gpu::lsfg_bridge
