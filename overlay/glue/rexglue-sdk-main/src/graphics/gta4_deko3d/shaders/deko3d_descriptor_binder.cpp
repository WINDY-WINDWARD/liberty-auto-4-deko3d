#include "deko3d_descriptor_binder.h"

#include <cstring>

namespace gta4::deko3d {

Deko3DDescriptorBinder::Deko3DDescriptorBinder()
    : images_(kMaxImageSlots), samplers_(kMaxSamplerSlots) {}

void Deko3DDescriptorBinder::SetImageDescriptor(uint32_t slot,
                                                const Deko3DRawDescriptor& desc) {
  if (slot >= images_.size()) {
    return;
  }
  if (std::memcmp(&images_[slot], &desc, sizeof(desc)) != 0) {
    images_[slot] = desc;
    dirty_image_slots_.push_back(slot);
  }
}

void Deko3DDescriptorBinder::SetSamplerDescriptor(uint32_t slot,
                                                  const Deko3DRawDescriptor& desc) {
  if (slot >= samplers_.size()) {
    return;
  }
  if (std::memcmp(&samplers_[slot], &desc, sizeof(desc)) != 0) {
    samplers_[slot] = desc;
    dirty_sampler_slots_.push_back(slot);
  }
}

bool Deko3DDescriptorBinder::BindUniformBuffer(uint32_t stage_index, uint32_t slot,
                                               uint64_t gpu_address, uint32_t size) {
  if (stage_index >= bound_ubos_.size() || slot >= kMaxUniformSlots) {
    return false;
  }
  auto& cur = bound_ubos_[stage_index][slot];
  if (cur.gpu_address == gpu_address && cur.size == size) {
    return false;
  }
  cur = {gpu_address, size};
  return true;
}

bool Deko3DDescriptorBinder::BindStorageBuffer(uint32_t stage_index, uint32_t slot,
                                               uint64_t gpu_address, uint32_t size) {
  if (stage_index >= bound_ssbos_.size() || slot >= kMaxStorageSlots) {
    return false;
  }
  auto& cur = bound_ssbos_[stage_index][slot];
  if (cur.gpu_address == gpu_address && cur.size == size) {
    return false;
  }
  cur = {gpu_address, size};
  return true;
}

void Deko3DDescriptorBinder::ResetFrameBindings() {
  for (auto& stage : bound_ubos_) {
    stage.fill({});
  }
  for (auto& stage : bound_ssbos_) {
    stage.fill({});
  }
}

bool Deko3DDescriptorBinder::ConsumeDirtyImages(std::vector<uint32_t>& out_dirty_slots) {
  if (dirty_image_slots_.empty()) {
    return false;
  }
  out_dirty_slots.swap(dirty_image_slots_);
  dirty_image_slots_.clear();
  return true;
}

bool Deko3DDescriptorBinder::ConsumeDirtySamplers(std::vector<uint32_t>& out_dirty_slots) {
  if (dirty_sampler_slots_.empty()) {
    return false;
  }
  out_dirty_slots.swap(dirty_sampler_slots_);
  dirty_sampler_slots_.clear();
  return true;
}

const Deko3DRawDescriptor& Deko3DDescriptorBinder::ImageDescriptor(uint32_t slot) const {
  return images_.at(slot);
}

const Deko3DRawDescriptor& Deko3DDescriptorBinder::SamplerDescriptor(uint32_t slot) const {
  return samplers_.at(slot);
}

}  // namespace gta4::deko3d
