/**
 * @file    gta4-deko3d/graphics/deko3d_ring_manager.cpp
 * @brief   Deko3D 2-slot command ring, scratch upload arena, buffer arena, and surface pool.
 */

#include "deko3d_ring_manager.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include <rex/logging.h>
#include <rex/ui/deko3d/deko3d_queue_lock.h>

namespace rex::graphics::gta4_deko3d {

namespace {

constexpr uint32_t AlignUp32(uint32_t value, uint32_t align) {
  return (value + align - 1u) & ~(align - 1u);
}

constexpr uint64_t AlignUp64(uint64_t value, uint64_t align) {
  return (value + align - 1ull) & ~(align - 1ull);
}

// Set once the GPU queue reports an error: later submissions would abort.
std::atomic<bool> g_gpu_error{false};

void NoteGpuError(DkQueue queue, const char* where) {
  if (!queue || !dkQueueIsInErrorState(queue)) return;
  if (!g_gpu_error.exchange(true)) {
    REXLOG_ERROR("[gta4-deko3d] GPU queue is in error state ({}) - submissions stopped", where);
    std::fprintf(stderr, "[gta4-deko3d] GPU queue error (%s) - submissions stopped\n", where);
    rex::FlushLogging();
  }
}

bool GpuInError() {
  return g_gpu_error.load(std::memory_order_relaxed);
}

}  // namespace

// ============================================================================
// Deko3DCommandRing
// ============================================================================

Deko3DCommandRing::~Deko3DCommandRing() { Shutdown(); }

bool Deko3DCommandRing::Initialize(DkDevice device, DkQueue queue,
                                  uint32_t cmd_bytes_per_slot,
                                  uint32_t scratch_bytes_per_slot) {
  if (initialized_) return true;
  if (!device || !queue) return false;

  device_ = device;
  queue_ = queue;

  const uint32_t cmd_size = AlignUp32(cmd_bytes_per_slot, DK_MEMBLOCK_ALIGNMENT);
  const uint32_t scratch_size = AlignUp32(scratch_bytes_per_slot, DK_MEMBLOCK_ALIGNMENT);

  for (uint32_t i = 0; i < kSlotCount; ++i) {
    FrameSlot& slot = slots_[i];

    DkMemBlockMaker cmd_mem_maker;
    dkMemBlockMakerDefaults(&cmd_mem_maker, device_, cmd_size);
    cmd_mem_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    slot.cmd_mem = dkMemBlockCreate(&cmd_mem_maker);
    if (!slot.cmd_mem) {
      Shutdown();
      return false;
    }

    DkCmdBufMaker cmd_maker;
    dkCmdBufMakerDefaults(&cmd_maker, device_);
    slot.cmd = dkCmdBufCreate(&cmd_maker);
    if (!slot.cmd) {
      Shutdown();
      return false;
    }
    dkCmdBufAddMemory(slot.cmd, slot.cmd_mem, 0, cmd_size);

    DkMemBlockMaker scratch_maker;
    dkMemBlockMakerDefaults(&scratch_maker, device_, scratch_size);
    scratch_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    slot.scratch_mem = dkMemBlockCreate(&scratch_maker);
    if (!slot.scratch_mem) {
      Shutdown();
      return false;
    }
    slot.scratch_cpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(slot.scratch_mem));
    slot.scratch_gpu = dkMemBlockGetGpuAddr(slot.scratch_mem);
    slot.scratch_capacity = scratch_size;
    slot.scratch_offset = 0;
    slot.fence_pending = false;
    slot.epoch = 0;
  }

  active_slot_ = 0;
  submitted_epoch_ = 0;
  completed_epoch_ = 0;
  initialized_ = true;
  return true;
}

void Deko3DCommandRing::Shutdown() {
  if (!initialized_ && !device_) return;
  WaitIdle();
  for (FrameSlot& slot : slots_) {
    DrainSlot(slot);
    if (slot.cmd) {
      dkCmdBufDestroy(slot.cmd);
      slot.cmd = nullptr;
    }
    if (slot.cmd_mem) {
      dkMemBlockDestroy(slot.cmd_mem);
      slot.cmd_mem = nullptr;
    }
    if (slot.scratch_mem) {
      dkMemBlockDestroy(slot.scratch_mem);
      slot.scratch_mem = nullptr;
    }
    slot.scratch_cpu = nullptr;
    slot.scratch_gpu = 0;
    slot.scratch_capacity = 0;
    slot.scratch_offset = 0;
  }
  device_ = nullptr;
  queue_ = nullptr;
  initialized_ = false;
}

void Deko3DCommandRing::DrainSlot(FrameSlot& slot) {
  if (slot.fence_pending) {
    DkResult result = dkFenceWait(&slot.fence, 500000000ll);
    while (result == DkResult_Timeout && !dkQueueIsInErrorState(queue_)) {
      result = dkFenceWait(&slot.fence, 500000000ll);
    }
    slot.fence_pending = false;
    completed_epoch_ = std::max(completed_epoch_, slot.epoch);
    NoteGpuError(queue_, "fence-wait");
  }
  for (auto& fn : slot.deferred) {
    if (fn) fn();
  }
  slot.deferred.clear();
}

uint32_t Deko3DCommandRing::BeginFrame() {
  FrameSlot& slot = slots_[active_slot_];
  DrainSlot(slot);
  dkCmdBufClear(slot.cmd);
  dkCmdBufAddMemory(slot.cmd, slot.cmd_mem, 0,
                    static_cast<uint32_t>(dkMemBlockGetSize(slot.cmd_mem)));
  slot.scratch_offset = 0;
  return active_slot_;
}

uint64_t Deko3DCommandRing::SubmitFrame() {
  FrameSlot& slot = slots_[active_slot_];
  const uint64_t epoch = ++submitted_epoch_;
  slot.epoch = epoch;

  if (GpuInError()) {
    // The queue is dead: submitting again would abort. The game keeps running
    // so the log survives.
    active_slot_ = (active_slot_ + 1u) % kSlotCount;
    return epoch;
  }

  DkCmdList list = dkCmdBufFinishList(slot.cmd);
  {
    std::lock_guard queue_lock(rex::ui::deko3d::QueueLock());
    dkQueueSubmitCommands(queue_, list);
    dkQueueSignalFence(queue_, &slot.fence, false);
    dkQueueFlush(queue_);
  }
  slot.fence_pending = true;
  NoteGpuError(queue_, "submit");

  active_slot_ = (active_slot_ + 1u) % kSlotCount;
  return epoch;
}

void Deko3DCommandRing::WaitIdle() {
  if (queue_) {
    dkQueueWaitIdle(queue_);
  }
  for (FrameSlot& slot : slots_) {
    if (slot.fence_pending) {
      slot.fence_pending = false;
      completed_epoch_ = std::max(completed_epoch_, slot.epoch);
    }
    for (auto& fn : slot.deferred) {
      if (fn) fn();
    }
    slot.deferred.clear();
  }
}

Deko3DCommandRing::ScratchSlice Deko3DCommandRing::AllocateScratch(uint32_t size,
                                                                   uint32_t alignment) {
  if (!size) return {};
  FrameSlot& slot = slots_[active_slot_];
  const uint32_t aligned_off = AlignUp32(slot.scratch_offset, std::max(1u, alignment));
  if (aligned_off + size > slot.scratch_capacity) {
    return {};
  }
  slot.scratch_offset = aligned_off + size;
  return ScratchSlice{slot.scratch_cpu + aligned_off, slot.scratch_gpu + aligned_off, size};
}

void Deko3DCommandRing::DeferDestroy(std::function<void()> fn) {
  if (!fn) return;
  if (!initialized_) {
    fn();
    return;
  }
  slots_[active_slot_].deferred.push_back(std::move(fn));
}

// ============================================================================
// Deko3DBufferArena
// ============================================================================

Deko3DBufferArena::~Deko3DBufferArena() { Shutdown(); }

bool Deko3DBufferArena::Initialize(DkDevice device, uint64_t block_capacity,
                                   uint64_t alignment) {
  if (!device || !block_capacity || !alignment) return false;
  std::lock_guard lock(mutex_);
  device_ = device;
  block_capacity_ = AlignUp64(block_capacity, DK_MEMBLOCK_ALIGNMENT);
  alignment_ = alignment;
  return true;
}

void Deko3DBufferArena::Shutdown() {
  std::lock_guard lock(mutex_);
  for (Block& b : blocks_) {
    if (b.mem) {
      dkMemBlockDestroy(b.mem);
      b.mem = nullptr;
    }
  }
  blocks_.clear();
  live_.clear();
  device_ = nullptr;
}

bool Deko3DBufferArena::CreateBlock(uint64_t capacity, Block& out_block) {
  const uint64_t cap = AlignUp64(capacity, DK_MEMBLOCK_ALIGNMENT);
  DkMemBlockMaker maker;
  dkMemBlockMakerDefaults(&maker, device_, static_cast<uint32_t>(cap));
  maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
  DkMemBlock mem = dkMemBlockCreate(&maker);
  if (!mem) return false;

  out_block.id = next_block_id_++;
  out_block.capacity = cap;
  out_block.mem = mem;
  out_block.gpu_base = dkMemBlockGetGpuAddr(mem);
  out_block.cpu_base = dkMemBlockGetCpuAddr(mem);
  out_block.free_ranges = {{0, cap}};
  return true;
}

void Deko3DBufferArena::InsertAndCoalesce(Block& block, Range range) {
  auto it = std::lower_bound(block.free_ranges.begin(), block.free_ranges.end(), range.offset,
                             [](const Range& r, uint64_t off) { return r.offset < off; });
  it = block.free_ranges.insert(it, range);
  if (it != block.free_ranges.begin()) {
    auto prev = std::prev(it);
    if (prev->offset + prev->size == it->offset) {
      prev->size += it->size;
      it = block.free_ranges.erase(it);
      --it;
    }
  }
  auto next = std::next(it);
  if (next != block.free_ranges.end() && it->offset + it->size == next->offset) {
    it->size += next->size;
    block.free_ranges.erase(next);
  }
}

Deko3DBufferArena::Allocation Deko3DBufferArena::Allocate(uint64_t size) {
  if (!size || !device_) return {};
  const uint64_t aligned = AlignUp64(size, alignment_);
  std::lock_guard lock(mutex_);

  size_t best_block = SIZE_MAX;
  size_t best_range = SIZE_MAX;
  uint64_t best_size = UINT64_MAX;

  for (size_t bi = 0; bi < blocks_.size(); ++bi) {
    const Block& b = blocks_[bi];
    for (size_t ri = 0; ri < b.free_ranges.size(); ++ri) {
      const Range& r = b.free_ranges[ri];
      if (r.size >= aligned && r.size < best_size) {
        best_size = r.size;
        best_block = bi;
        best_range = ri;
      }
    }
  }

  if (best_block == SIZE_MAX) {
    Block b;
    if (!CreateBlock(std::max(block_capacity_, aligned), b)) {
      return {};
    }
    blocks_.push_back(std::move(b));
    best_block = blocks_.size() - 1;
    best_range = 0;
  }

  Block& b = blocks_[best_block];
  Range& r = b.free_ranges[best_range];
  const uint64_t off = r.offset;
  if (r.size == aligned) {
    b.free_ranges.erase(b.free_ranges.begin() + static_cast<ptrdiff_t>(best_range));
  } else {
    r.offset += aligned;
    r.size -= aligned;
  }
  b.empty_since_epoch.reset();

  Allocation alloc;
  alloc.id = next_alloc_id_++;
  alloc.block_id = b.id;
  alloc.offset = off;
  alloc.size = size;
  alloc.mem = b.mem;
  alloc.gpu_addr = b.gpu_base + off;
  alloc.cpu_ptr = static_cast<uint8_t*>(b.cpu_base) + off;

  live_[alloc.id] = Record{alloc, aligned};
  return alloc;
}

void Deko3DBufferArena::Release(uint64_t allocation_id, uint64_t current_epoch) {
  std::lock_guard lock(mutex_);
  auto it = live_.find(allocation_id);
  if (it == live_.end()) return;
  const Record rec = it->second;
  live_.erase(it);

  for (Block& b : blocks_) {
    if (b.id != rec.alloc.block_id) continue;
    InsertAndCoalesce(b, Range{rec.alloc.offset, rec.aligned_size});
    if (b.free_ranges.size() == 1 && b.free_ranges[0].offset == 0 &&
        b.free_ranges[0].size == b.capacity) {
      b.empty_since_epoch = current_epoch;
    }
    break;
  }
}

void Deko3DBufferArena::TrimFreeBlocks(uint64_t completed_epoch, uint64_t grace_epochs) {
  std::lock_guard lock(mutex_);
  for (auto it = blocks_.begin(); it != blocks_.end();) {
    if (it->empty_since_epoch.has_value() &&
        completed_epoch >= *it->empty_since_epoch + grace_epochs) {
      if (it->mem) dkMemBlockDestroy(it->mem);
      it = blocks_.erase(it);
    } else {
      ++it;
    }
  }
}

// ============================================================================
// Deko3DSurfacePool
// ============================================================================

Deko3DSurfacePool::~Deko3DSurfacePool() { Shutdown(); }

bool Deko3DSurfacePool::Initialize(DkDevice device) {
  if (!device) return false;
  std::lock_guard lock(mutex_);
  device_ = device;

  const uint32_t img_desc_bytes =
      AlignUp32(kMaxImageDescriptors * sizeof(DkImageDescriptor), DK_MEMBLOCK_ALIGNMENT);
  DkMemBlockMaker img_maker;
  dkMemBlockMakerDefaults(&img_maker, device_, img_desc_bytes);
  img_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
  image_desc_mem_ = dkMemBlockCreate(&img_maker);
  if (!image_desc_mem_) return false;
  image_descs_ = static_cast<DkImageDescriptor*>(dkMemBlockGetCpuAddr(image_desc_mem_));
  image_desc_gpu_ = dkMemBlockGetGpuAddr(image_desc_mem_);

  const uint32_t smp_desc_bytes =
      AlignUp32(kMaxSamplerDescriptors * sizeof(DkSamplerDescriptor), DK_MEMBLOCK_ALIGNMENT);
  DkMemBlockMaker smp_maker;
  dkMemBlockMakerDefaults(&smp_maker, device_, smp_desc_bytes);
  smp_maker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
  sampler_desc_mem_ = dkMemBlockCreate(&smp_maker);
  if (!sampler_desc_mem_) {
    Shutdown();
    return false;
  }
  sampler_descs_ = static_cast<DkSamplerDescriptor*>(dkMemBlockGetCpuAddr(sampler_desc_mem_));
  sampler_desc_gpu_ = dkMemBlockGetGpuAddr(sampler_desc_mem_);

  // Initialize slot 0 with a default linear clamp sampler.
  DkSampler default_sampler;
  dkSamplerDefaults(&default_sampler);
  default_sampler.minFilter = DkFilter_Linear;
  default_sampler.magFilter = DkFilter_Linear;
  default_sampler.mipFilter = DkMipFilter_Linear;
  default_sampler.wrapMode[0] = DkWrapMode_ClampToEdge;
  default_sampler.wrapMode[1] = DkWrapMode_ClampToEdge;
  default_sampler.wrapMode[2] = DkWrapMode_ClampToEdge;
  dkSamplerDescriptorInitialize(&sampler_descs_[0], &default_sampler);
  free_slots_.clear();
  free_sampler_slots_.clear();
  next_slot_ = 0;
  next_sampler_slot_ = 1;
  descriptor_epoch_.store(1, std::memory_order_release);

  return true;
}

void Deko3DSurfacePool::Shutdown() {
  std::lock_guard lock(mutex_);
  for (auto& [addr, surf] : surfaces_) {
    if (surf && surf->mem) {
      dkMemBlockDestroy(surf->mem);
      surf->mem = nullptr;
    }
  }
  surfaces_.clear();
  free_slots_.clear();
  next_slot_ = 0;
  free_sampler_slots_.clear();
  next_sampler_slot_ = 1;

  if (image_desc_mem_) {
    dkMemBlockDestroy(image_desc_mem_);
    image_desc_mem_ = nullptr;
  }
  if (sampler_desc_mem_) {
    dkMemBlockDestroy(sampler_desc_mem_);
    sampler_desc_mem_ = nullptr;
  }
  image_descs_ = nullptr;
  sampler_descs_ = nullptr;
  image_desc_gpu_ = 0;
  sampler_desc_gpu_ = 0;
  device_ = nullptr;
}

void Deko3DSurfacePool::BindDescriptorHeaps(DkCmdBuf cmd) const {
  if (!cmd || !image_desc_gpu_ || !sampler_desc_gpu_) return;
  dkCmdBufBindImageDescriptorSet(cmd, image_desc_gpu_, kMaxImageDescriptors);
  dkCmdBufBindSamplerDescriptorSet(cmd, sampler_desc_gpu_, kMaxSamplerDescriptors);
}

uint32_t Deko3DSurfacePool::AllocDescriptorSlot() {
  if (!free_slots_.empty()) {
    const uint32_t s = free_slots_.back();
    free_slots_.pop_back();
    return s;
  }
  if (next_slot_ < kMaxImageDescriptors) {
    return next_slot_++;
  }
  return UINT32_MAX;
}

void Deko3DSurfacePool::FreeDescriptorSlot(uint32_t slot) {
  if (slot < kMaxImageDescriptors) {
    free_slots_.push_back(slot);
    descriptor_epoch_.fetch_add(1, std::memory_order_release);
  }
}

void Deko3DSurfacePool::WriteImageDescriptor(uint32_t slot, const DkImageView& view) {
  if (slot < kMaxImageDescriptors && image_descs_) {
    dkImageDescriptorInitialize(&image_descs_[slot], &view, false, false);
    descriptor_epoch_.fetch_add(1, std::memory_order_release);
  }
}

uint32_t Deko3DSurfacePool::AcquireImageDescriptor(const DkImageView& view) {
  if (!device_) return UINT32_MAX;
  std::lock_guard lock(mutex_);
  const uint32_t slot = AllocDescriptorSlot();
  if (slot == UINT32_MAX) return UINT32_MAX;
  WriteImageDescriptor(slot, view);
  return slot;
}

void Deko3DSurfacePool::UpdateImageDescriptor(uint32_t slot, const DkImageView& view) {
  if (!device_) return;
  std::lock_guard lock(mutex_);
  WriteImageDescriptor(slot, view);
}

void Deko3DSurfacePool::ReleaseImageDescriptor(uint32_t slot) {
  if (!device_) return;
  std::lock_guard lock(mutex_);
  FreeDescriptorSlot(slot);
}

uint32_t Deko3DSurfacePool::AllocSamplerSlot() {
  if (!free_sampler_slots_.empty()) {
    const uint32_t s = free_sampler_slots_.back();
    free_sampler_slots_.pop_back();
    return s;
  }
  if (next_sampler_slot_ < kMaxSamplerDescriptors) {
    return next_sampler_slot_++;
  }
  return UINT32_MAX;
}

uint32_t Deko3DSurfacePool::AcquireSamplerDescriptor(const DkSampler& sampler) {
  if (!device_ || !sampler_descs_) return UINT32_MAX;
  std::lock_guard lock(mutex_);
  const uint32_t slot = AllocSamplerSlot();
  if (slot == UINT32_MAX) return UINT32_MAX;
  dkSamplerDescriptorInitialize(&sampler_descs_[slot], &sampler);
  descriptor_epoch_.fetch_add(1, std::memory_order_release);
  return slot;
}

void Deko3DSurfacePool::ReleaseSamplerDescriptor(uint32_t slot) {
  if (!device_ || slot == 0 || slot >= kMaxSamplerDescriptors) return;
  std::lock_guard lock(mutex_);
  free_sampler_slots_.push_back(slot);
  descriptor_epoch_.fetch_add(1, std::memory_order_release);
}

Deko3DSurface* Deko3DSurfacePool::AcquireSurface(const Deko3DSurfaceDesc& desc,
                                                 Deko3DCommandRing& ring) {
  if (!device_ || !desc.width || !desc.height) return nullptr;
  std::lock_guard lock(mutex_);

  auto it = surfaces_.find(desc.guest_address);
  if (it != surfaces_.end()) {
    Deko3DSurface* existing = it->second.get();
    if (existing && existing->desc.width == desc.width &&
        existing->desc.height == desc.height && existing->desc.format == desc.format &&
        existing->desc.samples == desc.samples && existing->desc.is_depth == desc.is_depth) {
      existing->desc.logical_width = desc.logical_width;
      existing->desc.logical_height = desc.logical_height;
      existing->desc.levels = desc.levels;
      existing->desc.is_render_target = desc.is_render_target;
      existing->last_used_epoch = ring.submitted_epoch();
      return existing;
    }
    // Incompatible alias: retire old backing after GPU fence completes.
    if (existing) {
      DkMemBlock old_mem = existing->mem;
      const uint32_t old_slot = existing->descriptor_slot;
      existing->mem = nullptr;
      ring.DeferDestroy([this, old_mem, old_slot]() {
        if (old_mem) dkMemBlockDestroy(old_mem);
        if (old_slot != UINT32_MAX) FreeDescriptorSlot(old_slot);
      });
    }
    surfaces_.erase(it);
  }
  TrimLocked(ring);

  DkImageLayoutMaker layout_maker;
  dkImageLayoutMakerDefaults(&layout_maker, device_);
  layout_maker.type = DkImageType_2D;
  layout_maker.format = desc.format;
  layout_maker.dimensions[0] = desc.width;
  layout_maker.dimensions[1] = desc.height;
  layout_maker.dimensions[2] = 0;
  layout_maker.mipLevels = std::max(1u, desc.levels);
  if (desc.is_depth) {
    layout_maker.flags = DkImageFlags_UsageRender;
  } else {
    layout_maker.flags = DkImageFlags_UsageLoadStore | DkImageFlags_Usage2DEngine;
    if (desc.is_render_target) {
      layout_maker.flags |= DkImageFlags_UsageRender;
    }
  }

  DkImageLayout layout;
  dkImageLayoutInitialize(&layout, &layout_maker);
  const uint64_t mem_size =
      AlignUp64(dkImageLayoutGetSize(&layout), DK_MEMBLOCK_ALIGNMENT);

  DkMemBlockMaker mem_maker;
  dkMemBlockMakerDefaults(&mem_maker, device_, static_cast<uint32_t>(mem_size));
  mem_maker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
  DkMemBlock mem = dkMemBlockCreate(&mem_maker);
  if (!mem) return nullptr;

  auto surf = std::make_unique<Deko3DSurface>();
  surf->id = next_surface_id_++;
  surf->desc = desc;
  surf->mem = mem;
  surf->mem_bytes = mem_size;
  surf->gpu_addr = dkMemBlockGetGpuAddr(mem);
  dkImageInitialize(&surf->image, &layout, mem, 0);
  dkImageViewDefaults(&surf->view, &surf->image);
  surf->descriptor_slot = AllocDescriptorSlot();
  if (surf->descriptor_slot == UINT32_MAX) {
    dkMemBlockDestroy(surf->mem);
    return nullptr;
  }
  WriteImageDescriptor(surf->descriptor_slot, surf->view);
  surf->last_used_epoch = ring.submitted_epoch();
  surf->valid = true;
  surf->needs_init = true;

  Deko3DSurface* ptr = surf.get();
  surfaces_[desc.guest_address] = std::move(surf);
  return ptr;
}

void Deko3DSurfacePool::TrimLocked(Deko3DCommandRing& ring) {
  static constexpr uint64_t kBudget = 32ull * 1024ull * 1024ull;
  static constexpr uint64_t kTarget = 20ull * 1024ull * 1024ull;
  uint64_t total = 0;
  for (const auto& [addr, surf] : surfaces_) {
    (void)addr;
    if (surf) total += surf->mem_bytes;
  }
  if (total <= kBudget) return;
  const uint64_t now = ring.submitted_epoch();
  struct Candidate {
    uint64_t epoch;
    uint32_t address;
  };
  std::vector<Candidate> candidates;
  for (const auto& [addr, surf] : surfaces_) {
    if (surf && surf->mem && surf->last_used_epoch + 30 < now) {
      candidates.push_back({surf->last_used_epoch, addr});
    }
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) { return a.epoch < b.epoch; });
  for (const Candidate& candidate : candidates) {
    if (total <= kTarget) break;
    auto it = surfaces_.find(candidate.address);
    if (it == surfaces_.end() || !it->second || !it->second->mem) continue;
    Deko3DSurface* surf = it->second.get();
    DkMemBlock old_mem = surf->mem;
    const uint32_t old_slot = surf->descriptor_slot;
    surf->mem = nullptr;
    surf->valid = false;
    surf->descriptor_slot = UINT32_MAX;
    total = total > surf->mem_bytes ? total - surf->mem_bytes : 0;
    ring.DeferDestroy([this, old_mem, old_slot]() {
      if (old_mem) dkMemBlockDestroy(old_mem);
      if (old_slot != UINT32_MAX) FreeDescriptorSlot(old_slot);
    });
    surfaces_.erase(it);
  }
}

uint64_t Deko3DSurfacePool::total_memory_bytes() const {
  std::lock_guard lock(mutex_);
  uint64_t total = 0;
  for (const auto& [addr, surf] : surfaces_) {
    (void)addr;
    if (surf) total += surf->mem_bytes;
  }
  return total;
}

size_t Deko3DSurfacePool::surface_count() const {
  std::lock_guard lock(mutex_);
  return surfaces_.size();
}

Deko3DSurface* Deko3DSurfacePool::FindByGuestAddress(uint32_t guest_address) const {
  std::lock_guard lock(mutex_);
  auto it = surfaces_.find(guest_address);
  return it != surfaces_.end() ? it->second.get() : nullptr;
}

void Deko3DSurfacePool::ReleaseByGuestAddress(uint32_t guest_address, Deko3DCommandRing& ring) {
  std::lock_guard lock(mutex_);
  auto it = surfaces_.find(guest_address);
  if (it == surfaces_.end()) return;
  if (it->second) {
    DkMemBlock old_mem = it->second->mem;
    const uint32_t old_slot = it->second->descriptor_slot;
    it->second->mem = nullptr;
    ring.DeferDestroy([this, old_mem, old_slot]() {
      if (old_mem) dkMemBlockDestroy(old_mem);
      FreeDescriptorSlot(old_slot);
    });
  }
  surfaces_.erase(it);
}

}  // namespace rex::graphics::gta4_deko3d
