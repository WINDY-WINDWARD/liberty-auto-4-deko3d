#pragma once
/**
 * @file    gta4-deko3d/graphics/deko3d_ring_manager.h
 * @brief   Deko3D 2-slot command ring, scratch upload arena, buffer arena, and surface pool
 *          for the GTA IV Switch native Deko3D backend.
 */

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include <deko3d.h>

namespace rex::graphics::gta4_deko3d {

// ============================================================================
// Deko3DCommandRing: 2-slot frame ring with per-slot DkCmdBuf, DkFence,
// linear scratch upload memory, and deferred destruction queue.
// ============================================================================
class Deko3DCommandRing final {
 public:
  static constexpr uint32_t kSlotCount = 2;
  static constexpr uint32_t kDefaultCmdBytes = 6u * 1024u * 1024u;
  static constexpr uint32_t kDefaultScratchBytes = 16u * 1024u * 1024u;

  struct ScratchSlice {
    void* cpu = nullptr;
    DkGpuAddr gpu = 0;
    uint32_t size = 0;
    explicit operator bool() const { return cpu != nullptr && gpu != 0; }
  };

  Deko3DCommandRing() = default;
  ~Deko3DCommandRing();

  Deko3DCommandRing(const Deko3DCommandRing&) = delete;
  Deko3DCommandRing& operator=(const Deko3DCommandRing&) = delete;

  bool Initialize(DkDevice device, DkQueue queue,
                  uint32_t cmd_bytes_per_slot = kDefaultCmdBytes,
                  uint32_t scratch_bytes_per_slot = kDefaultScratchBytes);
  void Shutdown();

  // Waits for the next slot's fence if still in flight, flushes its deferred
  // destructions, resets its command buffer and scratch bump pointer, and
  // returns the active slot index.
  uint32_t BeginFrame();

  // Submits the active slot's command list to the queue and signals its fence.
  uint64_t SubmitFrame();

  // Waits for all in-flight slots and runs all deferred destructions.
  void WaitIdle();

  DkCmdBuf cmd() const { return slots_[active_slot_].cmd; }
  uint32_t active_slot() const { return active_slot_; }
  uint64_t completed_epoch() const { return completed_epoch_; }
  uint64_t submitted_epoch() const { return submitted_epoch_; }

  // Allocates aligned scratch memory from the active slot's linear buffer.
  // Returns an invalid ScratchSlice if the slot's scratch capacity is exceeded.
  ScratchSlice AllocateScratch(uint32_t size, uint32_t alignment = 256);

  // Schedules a cleanup callback to execute once the active slot's GPU fence
  // has completed.
  void DeferDestroy(std::function<void()> fn);

 private:
  struct FrameSlot {
    DkMemBlock cmd_mem = nullptr;
    DkCmdBuf cmd = nullptr;
    DkMemBlock scratch_mem = nullptr;
    uint8_t* scratch_cpu = nullptr;
    DkGpuAddr scratch_gpu = 0;
    uint32_t scratch_capacity = 0;
    uint32_t scratch_offset = 0;
    DkFence fence{};
    bool fence_pending = false;
    uint64_t epoch = 0;
    std::vector<std::function<void()>> deferred;
  };

  void DrainSlot(FrameSlot& slot);

  DkDevice device_ = nullptr;
  DkQueue queue_ = nullptr;
  std::array<FrameSlot, kSlotCount> slots_{};
  uint32_t active_slot_ = 0;
  uint64_t submitted_epoch_ = 0;
  uint64_t completed_epoch_ = 0;
  bool initialized_ = false;
};

// ============================================================================
// Deko3DBufferArena: Best-fit suballocator backed by GPU-resident DkMemBlocks
// for immutable guest vertex/index buffers.
// ============================================================================
class Deko3DBufferArena final {
 public:
  static constexpr uint64_t kDefaultBlockCapacity = 16ull * 1024ull * 1024ull;
  static constexpr uint64_t kDefaultAlignment = 256ull;

  struct Allocation {
    uint64_t id = 0;
    uint64_t block_id = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    DkMemBlock mem = nullptr;
    DkGpuAddr gpu_addr = 0;
    void* cpu_ptr = nullptr;

    explicit operator bool() const { return id != 0 && mem != nullptr; }
  };

  Deko3DBufferArena() = default;
  ~Deko3DBufferArena();

  Deko3DBufferArena(const Deko3DBufferArena&) = delete;
  Deko3DBufferArena& operator=(const Deko3DBufferArena&) = delete;

  bool Initialize(DkDevice device, uint64_t block_capacity = kDefaultBlockCapacity,
                  uint64_t alignment = kDefaultAlignment);
  void Shutdown();

  Allocation Allocate(uint64_t size);
  void Release(uint64_t allocation_id, uint64_t current_epoch);
  void TrimFreeBlocks(uint64_t completed_epoch, uint64_t grace_epochs = 2);

 private:
  struct Range {
    uint64_t offset = 0;
    uint64_t size = 0;
  };

  struct Block {
    uint64_t id = 0;
    uint64_t capacity = 0;
    DkMemBlock mem = nullptr;
    DkGpuAddr gpu_base = 0;
    void* cpu_base = nullptr;
    std::optional<uint64_t> empty_since_epoch;
    std::vector<Range> free_ranges;
  };

  struct Record {
    Allocation alloc{};
    uint64_t aligned_size = 0;
  };

  bool CreateBlock(uint64_t capacity, Block& out_block);
  void InsertAndCoalesce(Block& block, Range range);

  DkDevice device_ = nullptr;
  uint64_t block_capacity_ = kDefaultBlockCapacity;
  uint64_t alignment_ = kDefaultAlignment;
  uint64_t next_block_id_ = 1;
  uint64_t next_alloc_id_ = 1;
  std::mutex mutex_;
  std::vector<Block> blocks_;
  std::unordered_map<uint64_t, Record> live_;
};

// ============================================================================
// Deko3DSurfacePool: Manages DkImage + DkMemBlock for guest render targets,
// depth-stencil surfaces (with Zcull/HwCompression), and sampled textures.
// ============================================================================
struct Deko3DSurfaceDesc {
  uint32_t guest_address = 0;  // Surface handle (render target/depth identity).
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t logical_width = 0;
  uint32_t logical_height = 0;
  uint32_t levels = 1;
  uint32_t samples = 1;
  DkImageFormat format = DkImageFormat_RGBA8_Unorm;
  bool is_depth = false;
  bool is_render_target = false;
};

struct Deko3DSurface {
  uint64_t id = 0;
  Deko3DSurfaceDesc desc{};
  DkMemBlock mem = nullptr;
  DkImage image{};
  DkImageView view{};
  DkGpuAddr gpu_addr = 0;
  uint32_t descriptor_slot = UINT32_MAX;
  uint64_t last_used_epoch = 0;
  uint64_t mem_bytes = 0;
  bool valid = false;
  bool needs_init = false;
};

class Deko3DSurfacePool final {
 public:
  static constexpr uint32_t kMaxImageDescriptors = 8192;
  static constexpr uint32_t kMaxSamplerDescriptors = 1024;

  Deko3DSurfacePool() = default;
  ~Deko3DSurfacePool();

  Deko3DSurfacePool(const Deko3DSurfacePool&) = delete;
  Deko3DSurfacePool& operator=(const Deko3DSurfacePool&) = delete;

  bool Initialize(DkDevice device);
  void Shutdown();

  // Binds the unified image + sampler descriptor heaps onto cmd.
  void BindDescriptorHeaps(DkCmdBuf cmd) const;

  // Finds or creates a Deko3DSurface matching desc. If an existing surface at
  // guest_address has incompatible dimensions/format, it is retired via ring.
  Deko3DSurface* AcquireSurface(const Deko3DSurfaceDesc& desc, Deko3DCommandRing& ring);

  // Looks up an existing surface by guest address without creating one.
  Deko3DSurface* FindByGuestAddress(uint32_t guest_address) const;

  // Retires a surface by guest address, deferring GPU memory release to ring.
  void ReleaseByGuestAddress(uint32_t guest_address, Deko3DCommandRing& ring);

  DkGpuAddr image_descriptor_gpu() const { return image_desc_gpu_; }
  DkGpuAddr sampler_descriptor_gpu() const { return sampler_desc_gpu_; }

  // Shared descriptor heaps for textures as well as surfaces.
  uint32_t AcquireImageDescriptor(const DkImageView& view);
  void UpdateImageDescriptor(uint32_t slot, const DkImageView& view);
  void ReleaseImageDescriptor(uint32_t slot);
  uint32_t AcquireSamplerDescriptor(const DkSampler& sampler);
  void ReleaseSamplerDescriptor(uint32_t slot);
  uint64_t descriptor_epoch() const { return descriptor_epoch_.load(std::memory_order_acquire); }
  uint64_t total_memory_bytes() const;
  size_t surface_count() const;

 private:
  void TrimLocked(Deko3DCommandRing& ring);
  uint32_t AllocDescriptorSlot();
  void FreeDescriptorSlot(uint32_t slot);
  void WriteImageDescriptor(uint32_t slot, const DkImageView& view);
  uint32_t AllocSamplerSlot();

  DkDevice device_ = nullptr;
  DkMemBlock image_desc_mem_ = nullptr;
  DkImageDescriptor* image_descs_ = nullptr;
  DkGpuAddr image_desc_gpu_ = 0;

  DkMemBlock sampler_desc_mem_ = nullptr;
  DkSamplerDescriptor* sampler_descs_ = nullptr;
  DkGpuAddr sampler_desc_gpu_ = 0;

  std::vector<uint32_t> free_slots_;
  uint32_t next_slot_ = 0;
  std::vector<uint32_t> free_sampler_slots_;
  uint32_t next_sampler_slot_ = 1;
  std::atomic<uint64_t> descriptor_epoch_{1};
  uint64_t next_surface_id_ = 1;
  mutable std::mutex mutex_;
  std::unordered_map<uint32_t, std::unique_ptr<Deko3DSurface>> surfaces_;
};

}  // namespace rex::graphics::gta4_deko3d
