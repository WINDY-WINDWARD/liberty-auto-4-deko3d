/**
 * @file    gta4-deko3d/graphics/deko3d_graphics_system.h
 * @brief   Native Deko3D implementation of rex::system::IGraphicsSystem for GTA IV Switch.
 */

#include "deko3d_graphics_system.h"
#include "deko3d_ring_manager.h"
#include "deko3d_shader_backend.h"
#include "deko3d_uam.h"
#include "deko3d_wait_font.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <cstring>
#include <limits>
#include <malloc.h>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>
#include <rex/platform.h>
#include <rex/graphics/pipeline/texture/conversion.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/deko3d/deko3d_presenter.h>
#include <rex/ui/deko3d/deko3d_queue_lock.h>
#if REX_PLATFORM_SWITCH
#include <switch.h>
#endif

#include "../gta4_native/core/draw_state.h"
#include "../gta4_native/core/geometry.h"
#include "../gta4_native/native_buffer_metadata.h"
#include "../gta4_native/native_clip_control.h"
#include "../gta4_native/native_color_output.h"
#include "../gta4_native/native_fixed_function_policy.h"
#include "../gta4_native/native_msaa_policy.h"
#include "../gta4_native/native_shader_booleans.h"
#include "../gta4_native/native_texture_image_identity.h"
#include <rex/graphics/gta4_native/forward_stencil.h>
#include <rex/graphics/gta4_native/surface_view.h>
#include <rex/graphics/gta4_native/temporal_commands.h>

namespace rex::graphics::gta4_deko3d {

using namespace gta4_native;
using gta4_native::core::DecodeFixedState;
using gta4_native::core::FixedFunctionState;
using gta4_native::core::SharedConstants;

REXCVAR_DEFINE_BOOL(gta4_deko3d_clear, true, "GTA IV/Graphics",
                    "Runs Clear commands on the Deko3D backend.");
REXCVAR_DEFINE_BOOL(gta4_deko3d_present_blit, true, "GTA IV/Graphics",
                    "Presents the frontbuffer on the Deko3D backend.");
REXCVAR_DEFINE_BOOL(gta4_deko3d_bind_heaps, true, "GTA IV/Graphics",
                    "Binds the Deko3D descriptor heaps at the start of each frame.");
REXCVAR_DEFINE_BOOL(gta4_deko3d_present_barrier, true, "GTA IV/Graphics",
                    "Records the cache-invalidate barrier in the Deko3D present path.");
REXCVAR_DEFINE_BOOL(gta4_deko3d_draw, true, "GTA IV/Graphics",
                    "Records the Deko3D draw path.");

namespace {

constexpr uint32_t kVertexConstantsOffset = 0x780;
constexpr uint32_t kVertexConstantsSize = 0x1000;
constexpr uint32_t kPixelConstantsOffset = 0x1780;
constexpr uint32_t kPixelConstantsSize = 0xE00;
constexpr uint32_t kTextureFetchBase = 0x480;
constexpr uint32_t kTextureFetchSize = 0x18;
constexpr uint32_t kTextureHandleBase = 0x30F8;
constexpr uint32_t kStreamBufferBase = 12452;
constexpr uint32_t kIndexBufferOffset = 12428;
constexpr uint32_t kRenderTargetOffset = 12432;
constexpr uint32_t kDepthStencilOffset = 12448;
constexpr uint32_t kCompletedFrameOffset = 16552;
constexpr uint32_t kSpecAlphaTestEnable = 2u;
constexpr uint32_t kSpecAlphaTestFunctionShift = 8u;
constexpr uint32_t kIndex32Flag = 0x80000000u;
constexpr uint32_t kMaxTexturePayloadBytes = 256u * 1024u * 1024u;
constexpr uint32_t kMaxBufferPayloadBytes = 128u * 1024u * 1024u;
constexpr uint32_t kMaxPrimitiveUpBytes = 16u * 1024u * 1024u;

constexpr uint32_t AlignUp32(uint32_t value, uint32_t align) {
  return (value + align - 1u) & ~(align - 1u);
}
constexpr uint64_t AlignUp64(uint64_t value, uint64_t align) {
  return (value + align - 1ull) & ~(align - 1ull);
}

uint32_t GuestWord(const uint8_t* bytes, size_t offset) {
  uint32_t value;
  std::memcpy(&value, bytes + offset, sizeof(value));
  return __builtin_bswap32(value);
}

SurfaceDescriptor CaptureSurfaceDescriptor(memory::Memory* memory, uint32_t handle) {
  SurfaceDescriptor descriptor{};
  descriptor.handle = handle;
  if (!handle || !memory) return descriptor;
  const uint8_t* object = memory->TranslateVirtual<const uint8_t*>(handle);
  if (!object) return descriptor;
  descriptor.flags = GuestWord(object, 0);
  descriptor.base = GuestWord(object, 24);
  descriptor.address = GuestWord(object, 28);
  descriptor.packed_dimensions = GuestWord(object, 36);
  descriptor.format = GuestWord(object, 40);
  descriptor.width = (std::rotl(descriptor.packed_dimensions, 14) & 0x3FFFu) + 1u;
  descriptor.height = (std::rotl(descriptor.packed_dimensions, 29) & 0x7FFFu) + 1u;
  descriptor.sample_type = (descriptor.base >> 16) & 3u;
  return descriptor;
}

DkImageFormat SurfaceToDkFormat(uint32_t raw, bool depth) {
  if (depth) {
    return DkImageFormat_ZF32_X24S8;
  }
  switch (raw) {
    case core::kD3dFmtA16B16G16R16F2:
      return DkImageFormat_RGBA16_Float;
    case core::kD3dFmtR32F:
      return DkImageFormat_R32_Float;
    case core::kD3dFmtG16R16F:
    case core::kD3dFmtG16R16F2:
      return DkImageFormat_RG16_Float;
    case core::kD3dFmtA8R8G8B8:
      return DkImageFormat_RGBA8_Unorm;
    default:
      return DkImageFormat_RGBA8_Unorm;
  }
}

uint32_t SurfaceFormatComponentMask(uint32_t raw, bool depth) {
  if (depth) return 0xFu;
  switch (raw) {
    case core::kD3dFmtR32F:
      return 0x1u;
    case core::kD3dFmtG16R16F:
    case core::kD3dFmtG16R16F2:
      return 0x3u;
    case core::kD3dFmtA8R8G8B8:
    case core::kD3dFmtA16B16G16R16F2:
      return 0xFu;
    default:
      return 0xFu;
  }
}

uint32_t SurfaceDkColorMask(DkImageFormat format) {
  switch (format) {
    case DkImageFormat_R32_Float:
    case DkImageFormat_R32_Uint:
    case DkImageFormat_R32_Sint:
      return DkColorMask_R;
    case DkImageFormat_RG16_Float:
      return DkColorMask_R | DkColorMask_G;
    default:
      return DkColorMask_RGBA;
  }
}

DkCompareOp ToDkCompare(uint32_t function) {
  switch (function) {
    case 0: return DkCompareOp_Never;
    case 1: return DkCompareOp_Less;
    case 2: return DkCompareOp_Equal;
    case 3: return DkCompareOp_Lequal;
    case 4: return DkCompareOp_Greater;
    case 5: return DkCompareOp_NotEqual;
    case 6: return DkCompareOp_Gequal;
    case 7: return DkCompareOp_Always;
    default: return DkCompareOp_Always;
  }
}

DkStencilOp ToDkStencilOp(uint32_t op) {
  switch (op) {
    case 0: return DkStencilOp_Keep;
    case 1: return DkStencilOp_Zero;
    case 2: return DkStencilOp_Replace;
    case 3: return DkStencilOp_Incr;
    case 4: return DkStencilOp_Decr;
    case 5: return DkStencilOp_Invert;
    case 6: return DkStencilOp_IncrWrap;
    case 7: return DkStencilOp_DecrWrap;
    default: return DkStencilOp_Keep;
  }
}

DkBlendFactor ToDkBlendFactor(uint32_t factor) {
  switch (factor) {
    case 0: return DkBlendFactor_Zero;
    case 1: return DkBlendFactor_One;
    case 4: return DkBlendFactor_SrcColor;
    case 5: return DkBlendFactor_InvSrcColor;
    case 6: return DkBlendFactor_SrcAlpha;
    case 7: return DkBlendFactor_InvSrcAlpha;
    case 8: return DkBlendFactor_DstColor;
    case 9: return DkBlendFactor_InvDstColor;
    case 10: return DkBlendFactor_DstAlpha;
    case 11: return DkBlendFactor_InvDstAlpha;
    case 12: return DkBlendFactor_ConstColor;
    case 13: return DkBlendFactor_InvConstColor;
    case 14: return DkBlendFactor_ConstAlpha;
    case 15: return DkBlendFactor_InvConstAlpha;
    case 16: return DkBlendFactor_SrcAlphaSaturate;
    default: return DkBlendFactor_One;
  }
}

DkBlendOp ToDkBlendOp(uint32_t op) {
  switch (op) {
    case 0: return DkBlendOp_Add;
    case 1: return DkBlendOp_Sub;
    case 2: return DkBlendOp_Min;
    case 3: return DkBlendOp_Max;
    case 4: return DkBlendOp_RevSub;
    default: return DkBlendOp_Add;
  }
}

bool GetVertexElementDkFormat(uint32_t type, uint8_t numeric_type, DkVtxAttribSize& size,
                              DkVtxAttribType& out_type, bool& bgra) {
  const bool is_float = numeric_type == 0;
  const bool is_signed = numeric_type == 1;
  const bool is_uint = numeric_type == 2;
  bgra = false;
  auto set = [&](DkVtxAttribSize s, DkVtxAttribType t) {
    size = s;
    out_type = t;
    return true;
  };
  switch (type) {
    case 0x2C83A4: return is_float ? set(DkVtxAttribSize_1x32, DkVtxAttribType_Float) : false;
    case 0x2C23A5: return is_float ? set(DkVtxAttribSize_2x32, DkVtxAttribType_Float) : false;
    case 0x2A23B9: return is_float ? set(DkVtxAttribSize_3x32, DkVtxAttribType_Float) : false;
    case 0x1A23A6: return is_float ? set(DkVtxAttribSize_4x32, DkVtxAttribType_Float) : false;
    case 0x182886:
      if (is_uint) return set(DkVtxAttribSize_4x8, DkVtxAttribType_Uint);
      if (is_float) {
        bgra = true;
        return set(DkVtxAttribSize_4x8, DkVtxAttribType_Unorm);
      }
      return false;
    case 0x1A2286:
    case 0x1A2386: return set(DkVtxAttribSize_4x8, DkVtxAttribType_Uint);
    case 0x1A2086:
    case 0x1A2186:
      return set(DkVtxAttribSize_4x8,
                 is_uint ? DkVtxAttribType_Uint : DkVtxAttribType_Unorm);
    case 0x2C2359: return set(DkVtxAttribSize_2x16, DkVtxAttribType_Sint);
    case 0x1A235A: return set(DkVtxAttribSize_4x16, DkVtxAttribType_Sint);
    case 0x2C2159:
      return set(DkVtxAttribSize_2x16,
                 is_signed ? DkVtxAttribType_Sint : DkVtxAttribType_Snorm);
    case 0x1A215A:
      return set(DkVtxAttribSize_4x16,
                 is_signed ? DkVtxAttribType_Sint : DkVtxAttribType_Snorm);
    case 0x2C2059:
      return set(DkVtxAttribSize_2x16,
                 is_uint ? DkVtxAttribType_Uint : DkVtxAttribType_Unorm);
    case 0x1A205A:
      return set(DkVtxAttribSize_4x16,
                 is_uint ? DkVtxAttribType_Uint : DkVtxAttribType_Unorm);
    case 0x2C82A1:
    case 0x2A2287:
    case 0x2A2187:
    case 0x2A2190:
    case 0x2A2390: return set(DkVtxAttribSize_1x32, DkVtxAttribType_Uint);
    case 0x1A2187: return set(DkVtxAttribSize_10_10_10_2, DkVtxAttribType_Snorm);
    case 0x2C235F: return set(DkVtxAttribSize_2x16, DkVtxAttribType_Float);
    case 0x1A2360: return set(DkVtxAttribSize_4x16, DkVtxAttribType_Float);
    default: return false;
  }
}

DkPrimitive ToDkPrimitiveForDirect(uint32_t type) {
  switch (type) {
    case 1: return DkPrimitive_Points;
    case 2: return DkPrimitive_Lines;
    case 3: return DkPrimitive_LineStrip;
    case 4: return DkPrimitive_Triangles;
    case 5: return DkPrimitive_TriangleFan;
    case 6: return DkPrimitive_TriangleStrip;
    case 8: return DkPrimitive_TriangleStrip;
    case 13: return DkPrimitive_Triangles;
    default: return DkPrimitive_Triangles;
  }
}

DkSampler BuildDkSampler(const xenos::xe_gpu_texture_fetch_t& fetch, uint32_t image_mips) {
  DkSampler sampler;
  std::memset(&sampler, 0, sizeof(sampler));
  dkSamplerDefaults(&sampler);
  xenos::ClampMode clamp_u = xenos::ClampMode::kRepeat;
  xenos::ClampMode clamp_v = xenos::ClampMode::kRepeat;
  xenos::ClampMode clamp_w = xenos::ClampMode::kRepeat;
  texture_util::GetClampModesForDimension(fetch, clamp_u, clamp_v, clamp_w);
  auto wrap = [](xenos::ClampMode mode) -> DkWrapMode {
    switch (mode) {
      case xenos::ClampMode::kRepeat: return DkWrapMode_Repeat;
      case xenos::ClampMode::kMirroredRepeat: return DkWrapMode_MirroredRepeat;
      case xenos::ClampMode::kClampToBorder: return DkWrapMode_ClampToBorder;
      case xenos::ClampMode::kMirrorClampToEdge:
      case xenos::ClampMode::kMirrorClampToHalfway: return DkWrapMode_MirrorClampToEdge;
      case xenos::ClampMode::kMirrorClampToBorder: return DkWrapMode_MirrorClampToBorder;
      case xenos::ClampMode::kClampToEdge:
      case xenos::ClampMode::kClampToHalfway:
      default: return DkWrapMode_ClampToEdge;
    }
  };
  sampler.wrapMode[0] = wrap(clamp_u);
  sampler.wrapMode[1] = wrap(clamp_v);
  sampler.wrapMode[2] = wrap(clamp_w);
  auto norm_filter = [](xenos::TextureFilter filter) {
    return filter == xenos::TextureFilter::kUseFetchConst ? xenos::TextureFilter::kPoint : filter;
  };
  xenos::TextureFilter min_filter = norm_filter(fetch.min_filter);
  xenos::TextureFilter mag_filter = norm_filter(fetch.mag_filter);
  xenos::TextureFilter mip_filter = norm_filter(fetch.mip_filter);
  sampler.minFilter = min_filter == xenos::TextureFilter::kLinear ? DkFilter_Linear : DkFilter_Nearest;
  sampler.magFilter = mag_filter == xenos::TextureFilter::kLinear ? DkFilter_Linear : DkFilter_Nearest;
  sampler.mipFilter = mip_filter == xenos::TextureFilter::kLinear ? DkMipFilter_Linear : DkMipFilter_Nearest;
  uint32_t mip_min = 0, mip_max = 0;
  texture_util::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr, nullptr,
                                                 &mip_min, &mip_max);
  if (mip_filter == xenos::TextureFilter::kBaseMap) mip_max = mip_min;
  if (image_mips) {
    const uint32_t max_image_mip = image_mips - 1;
    mip_min = std::min(mip_min, max_image_mip);
    mip_max = std::clamp(mip_max, mip_min, max_image_mip);
  }
  sampler.lodClampMin = float(mip_min);
  sampler.lodClampMax = float(mip_max);
  sampler.lodBias = 0.0f;
  sampler.lodSnap = 0.0f;
  sampler.compareEnable = false;
  sampler.compareOp = DkCompareOp_Always;
  const bool border = xenos::ClampModeUsesBorder(clamp_u) || xenos::ClampModeUsesBorder(clamp_v) ||
                      xenos::ClampModeUsesBorder(clamp_w);
  const float border_value =
      border && fetch.border_color == xenos::BorderColor::k_ABGR_White ? 1.0f : 0.0f;
  for (auto& color : sampler.borderColor) color.value_f = border_value;
  xenos::AnisoFilter aniso = fetch.aniso_filter == xenos::AnisoFilter::kUseFetchConst
                                 ? xenos::AnisoFilter::kDisabled
                                 : fetch.aniso_filter;
  if (aniso != xenos::AnisoFilter::kDisabled) {
    const uint32_t factor = 1u << std::min(4u, uint32_t(aniso) - 1u);
    sampler.maxAnisotropy = float(factor);
    sampler.minFilter = DkFilter_Linear;
    sampler.magFilter = DkFilter_Linear;
    sampler.mipFilter = DkMipFilter_Linear;
  } else {
    sampler.maxAnisotropy = 1.0f;
  }
  return sampler;
}

constexpr uint32_t MakeTextureSwizzle(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
  return x | (y << 3) | (z << 6) | (w << 9);
}
constexpr uint32_t kSwizzleRRRR = MakeTextureSwizzle(0, 0, 0, 0);
constexpr uint32_t kSwizzleRGGG = MakeTextureSwizzle(0, 1, 1, 1);
constexpr uint32_t kSwizzleRGBB = MakeTextureSwizzle(0, 1, 2, 2);
constexpr uint32_t kSwizzleRGBA = MakeTextureSwizzle(0, 1, 2, 3);

uint32_t ComposeGuestSwizzle(uint32_t guest_swizzle, uint32_t host_format_swizzle) {
  uint32_t composed = 0;
  for (uint32_t channel = 0; channel < 4; ++channel) {
    const uint32_t guest_component = (guest_swizzle >> (3 * channel)) & 0x7u;
    const uint32_t host_component =
        guest_component >= 4u
            ? (guest_component & 0x5u)
            : ((host_format_swizzle >> (3 * guest_component)) & 0x7u);
    composed |= host_component << (3 * channel);
  }
  return composed;
}

uint32_t DkFormatRawSwizzle(DkImageFormat format) {
  switch (format) {
    case DkImageFormat_R8_Unorm:
    case DkImageFormat_R8_Snorm:
    case DkImageFormat_R8_Uint:
    case DkImageFormat_R8_Sint:
    case DkImageFormat_R16_Float:
    case DkImageFormat_R16_Unorm:
    case DkImageFormat_R16_Snorm:
    case DkImageFormat_R32_Float:
    case DkImageFormat_R32_Uint:
    case DkImageFormat_R32_Sint:
    case DkImageFormat_Z24S8:
    case DkImageFormat_ZF32_X24S8:
      return kSwizzleRRRR;
    case DkImageFormat_RG8_Unorm:
    case DkImageFormat_RG8_Snorm:
    case DkImageFormat_RG16_Float:
    case DkImageFormat_RG16_Unorm:
    case DkImageFormat_RG16_Snorm:
    case DkImageFormat_RG32_Float:
    case DkImageFormat_RG32_Uint:
    case DkImageFormat_RG32_Sint:
      return kSwizzleRGGG;
    case DkImageFormat_RGB565_Unorm:
      return kSwizzleRGBB;
    default:
      return kSwizzleRGBA;
  }
}

struct TextureFormatPlan {
  xenos::TextureFormat base = xenos::TextureFormat::k_8;
  DkImageFormat dk_format = DkImageFormat_None;
  const FormatInfo* guest = nullptr;
  const FormatInfo* host = nullptr;
  bool expand = false;
  bool depth = false;
  uint32_t raw_swizzle = kSwizzleRGBA;
};

bool GetTextureFormatPlan(xenos::TextureFormat format, TextureFormatPlan& plan) {
  plan = {};
  plan.base = GetBaseFormat(format);
  if (plan.base == xenos::TextureFormat::k_8_A || plan.base == xenos::TextureFormat::k_8_B)
    plan.base = xenos::TextureFormat::k_8;
  if (plan.base == xenos::TextureFormat::k_16_EXPAND)
    plan.base = xenos::TextureFormat::k_16_FLOAT;
  if (plan.base == xenos::TextureFormat::k_16_16_EXPAND)
    plan.base = xenos::TextureFormat::k_16_16_FLOAT;
  if (plan.base == xenos::TextureFormat::k_16_16_16_16_EXPAND)
    plan.base = xenos::TextureFormat::k_16_16_16_16_FLOAT;
  plan.guest = FormatInfo::Get(format);
  if (!plan.guest) return false;
  switch (plan.base) {
    case xenos::TextureFormat::k_8:
      plan.dk_format = DkImageFormat_R8_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_8);
      plan.raw_swizzle = kSwizzleRRRR;
      break;
    case xenos::TextureFormat::k_8_8:
      plan.dk_format = DkImageFormat_RG8_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_8_8);
      plan.raw_swizzle = kSwizzleRGGG;
      break;
    case xenos::TextureFormat::k_8_8_8_8:
    case xenos::TextureFormat::k_8_8_8_8_A:
      plan.base = xenos::TextureFormat::k_8_8_8_8;
      plan.dk_format = DkImageFormat_RGBA8_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_8_8_8_8);
      break;
    case xenos::TextureFormat::k_2_10_10_10:
      plan.dk_format = DkImageFormat_RGB10A2_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_2_10_10_10);
      break;
    case xenos::TextureFormat::k_5_6_5:
    case xenos::TextureFormat::k_1_5_5_5:
    case xenos::TextureFormat::k_4_4_4_4:
      plan.dk_format = DkImageFormat_RGBA8_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_8_8_8_8);
      break;
    case xenos::TextureFormat::k_16:
      plan.dk_format = DkImageFormat_R16_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_16);
      plan.raw_swizzle = kSwizzleRRRR;
      break;
    case xenos::TextureFormat::k_16_16:
      plan.dk_format = DkImageFormat_RG16_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_16_16);
      plan.raw_swizzle = kSwizzleRGGG;
      break;
    case xenos::TextureFormat::k_16_16_16_16:
      plan.dk_format = DkImageFormat_RGBA16_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_16_16_16_16);
      break;
    case xenos::TextureFormat::k_16_FLOAT:
      plan.dk_format = DkImageFormat_R16_Float;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_16_FLOAT);
      plan.raw_swizzle = kSwizzleRRRR;
      break;
    case xenos::TextureFormat::k_16_16_FLOAT:
      plan.dk_format = DkImageFormat_RG16_Float;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_16_16_FLOAT);
      plan.raw_swizzle = kSwizzleRGGG;
      break;
    case xenos::TextureFormat::k_16_16_16_16_FLOAT:
      plan.dk_format = DkImageFormat_RGBA16_Float;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_16_16_16_16_FLOAT);
      break;
    case xenos::TextureFormat::k_32_FLOAT:
      plan.dk_format = DkImageFormat_R32_Float;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_32_FLOAT);
      plan.raw_swizzle = kSwizzleRRRR;
      break;
    case xenos::TextureFormat::k_32_32_FLOAT:
      plan.dk_format = DkImageFormat_RG32_Float;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_32_32_FLOAT);
      plan.raw_swizzle = kSwizzleRGGG;
      break;
    case xenos::TextureFormat::k_32_32_32_32_FLOAT:
      plan.dk_format = DkImageFormat_RGBA32_Float;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_32_32_32_32_FLOAT);
      break;
    case xenos::TextureFormat::k_DXT1:
      plan.dk_format = DkImageFormat_RGBA_BC1;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_DXT1);
      break;
    case xenos::TextureFormat::k_DXT2_3:
      plan.dk_format = DkImageFormat_RGBA_BC2;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_DXT2_3);
      break;
    case xenos::TextureFormat::k_DXT4_5:
      plan.dk_format = DkImageFormat_RGBA_BC3;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_DXT4_5);
      break;
    case xenos::TextureFormat::k_DXT3A:
      plan.dk_format = DkImageFormat_R8_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_8);
      plan.expand = true;
      plan.raw_swizzle = kSwizzleRRRR;
      break;
    case xenos::TextureFormat::k_DXT5A:
      plan.dk_format = DkImageFormat_R8_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_8);
      plan.expand = true;
      plan.raw_swizzle = kSwizzleRRRR;
      break;
    case xenos::TextureFormat::k_CTX1:
    case xenos::TextureFormat::k_DXN:
      plan.dk_format = DkImageFormat_RG8_Unorm;
      plan.host = FormatInfo::Get(xenos::TextureFormat::k_8_8);
      plan.expand = true;
      plan.raw_swizzle = kSwizzleRGGG;
      break;
    case xenos::TextureFormat::k_24_8:
      plan.dk_format = DkImageFormat_Z24S8;
      plan.host = plan.guest;
      plan.depth = true;
      plan.raw_swizzle = kSwizzleRRRR;
      break;
    case xenos::TextureFormat::k_24_8_FLOAT:
      plan.dk_format = DkImageFormat_ZF32_X24S8;
      plan.host = plan.guest;
      plan.depth = true;
      plan.raw_swizzle = kSwizzleRRRR;
      break;
    default:
      return false;
  }
  return plan.host != nullptr;
}

void CopyGuestBlockSwapped(xenos::Endian endian, void* output, const void* input, size_t length) {
  uint8_t* out = static_cast<uint8_t*>(output);
  const uint8_t* in = static_cast<const uint8_t*>(input);
  switch (endian) {
    case xenos::Endian::k8in16:
      for (size_t i = 0; i + 1 < length; i += 2) {
        out[i] = in[i + 1];
        out[i + 1] = in[i];
      }
      if (length & 1) out[length - 1] = in[length - 1];
      break;
    case xenos::Endian::k8in32:
      for (size_t i = 0; i < length; ++i) {
        const size_t group = (i & ~size_t(3)) + 3 - (i & 3);
        out[i] = group < length ? in[group] : uint8_t(0);
      }
      break;
    case xenos::Endian::k16in32:
      for (size_t i = 0; i < length; ++i) {
        const size_t group = i & ~size_t(3);
        const size_t offset = i - group;
        const size_t swapped = offset < 2 ? offset + 2 : offset - 2;
        out[i] = group + swapped < length ? in[group + swapped] : uint8_t(0);
      }
      break;
    default:
      std::memcpy(output, input, length);
      break;
  }
}

void DecodePackedTexelToRGBA8(xenos::TextureFormat base, uint8_t* output, const uint8_t* input,
                              uint32_t row_pitch) {
  uint8_t raw[4] = {0, 0, 0, 0};
  const uint32_t bytes = base == xenos::TextureFormat::k_2_10_10_10 ? 4u : 2u;
  std::memcpy(raw, input, bytes);
  uint32_t value = bytes == 4 ? uint32_t(raw[0]) | (uint32_t(raw[1]) << 8) |
                                    (uint32_t(raw[2]) << 16) | (uint32_t(raw[3]) << 24)
                              : uint32_t(raw[0]) | (uint32_t(raw[1]) << 8);
  uint32_t r = 0, g = 0, b = 0, a = 255;
  switch (base) {
    case xenos::TextureFormat::k_1_5_5_5:
      r = ((value >> 0) & 31u) * 255u / 31u;
      g = ((value >> 5) & 31u) * 255u / 31u;
      b = ((value >> 10) & 31u) * 255u / 31u;
      a = ((value >> 15) & 1u) ? 255u : 0u;
      break;
    case xenos::TextureFormat::k_5_6_5:
      r = ((value >> 0) & 31u) * 255u / 31u;
      g = ((value >> 5) & 63u) * 255u / 63u;
      b = ((value >> 11) & 31u) * 255u / 31u;
      a = 255u;
      break;
    case xenos::TextureFormat::k_4_4_4_4:
      r = ((value >> 0) & 15u) * 17u;
      g = ((value >> 4) & 15u) * 17u;
      b = ((value >> 8) & 15u) * 17u;
      a = ((value >> 12) & 15u) * 17u;
      break;
    case xenos::TextureFormat::k_2_10_10_10:
      r = ((value >> 0) & 1023u) * 255u / 1023u;
      g = ((value >> 10) & 1023u) * 255u / 1023u;
      b = ((value >> 20) & 1023u) * 255u / 1023u;
      a = ((value >> 30) & 3u) * 85u;
      break;
    default:
      break;
  }
  output[0] = uint8_t(r);
  output[1] = uint8_t(g);
  output[2] = uint8_t(b);
  output[3] = uint8_t(a);
  (void)row_pitch;
}

void DecodeDXT3AToR8(xenos::Endian endian, uint8_t* output, const uint8_t* input,
                     uint32_t row_pitch) {
  uint8_t block[8] = {};
  CopyGuestBlockSwapped(endian, block, input, sizeof(block));
  for (uint32_t pixel = 0; pixel < 16; ++pixel) {
    const uint8_t nibble = (block[pixel >> 1] >> ((pixel & 1) * 4)) & 0x0Fu;
    output[(pixel >> 2) * row_pitch + (pixel & 3)] = uint8_t(nibble * 17u);
  }
}

bool CreateDkImage(DkDevice device, DkImageType type, DkImageFormat format, uint32_t width,
                   uint32_t height, uint32_t depth_or_layers, uint32_t mip_levels,
                   uint32_t flags, DkMemBlock& out_mem, DkImage& out_image) {
  DkImageLayoutMaker layout_maker;
  dkImageLayoutMakerDefaults(&layout_maker, device);
  layout_maker.type = type;
  layout_maker.format = format;
  layout_maker.dimensions[0] = std::max(1u, width);
  layout_maker.dimensions[1] = std::max(1u, height);
  layout_maker.dimensions[2] = type == DkImageType_2D ? 0u : std::max(1u, depth_or_layers);
  layout_maker.mipLevels = std::max(1u, mip_levels);
  layout_maker.flags = flags;
  DkImageLayout layout;
  dkImageLayoutInitialize(&layout, &layout_maker);
  const uint64_t mem_size = AlignUp64(dkImageLayoutGetSize(&layout), DK_MEMBLOCK_ALIGNMENT);
  if (!mem_size || mem_size > 0x7FFFFFFFull) return false;
  DkMemBlockMaker mem_maker;
  dkMemBlockMakerDefaults(&mem_maker, device, static_cast<uint32_t>(mem_size));
  mem_maker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
  DkMemBlock mem = dkMemBlockCreate(&mem_maker);
  if (!mem) return false;
  dkImageInitialize(&out_image, &layout, mem, 0);
  out_mem = mem;
  return true;
}

const char* kFullscreenVs = R"GLSL(#version 460
void main() {
  float x = (gl_VertexID == 1) ? 3.0 : -1.0;
  float y = (gl_VertexID == 2) ? 3.0 : -1.0;
  gl_Position = vec4(x, y, 0.0, 1.0);
}
)GLSL";

const char* kClearColorFs = R"GLSL(#version 460
layout(binding = 0, std140) uniform Params { vec4 color; } params;
layout(location = 0) out vec4 out_color;
void main() { out_color = params.color; }
)GLSL";

const char* kClearDepthFs = R"GLSL(#version 460
layout(binding = 0, std140) uniform Params { vec4 value; } params;
layout(location = 0) out vec4 out_color;
void main() {
  gl_FragDepth = clamp(params.value.x, 0.0, 1.0);
  out_color = vec4(params.value.x);
}
)GLSL";

const char* kResolveColorFs = R"GLSL(#version 460
layout(binding = 0, std140) uniform Params { ivec4 p0; ivec4 p1; ivec4 p2; ivec4 p3; } params;
layout(binding = 1) uniform sampler2D source_image;
layout(location = 0) out vec4 out_color;
void main() {
  ivec2 dst = ivec2(gl_FragCoord.xy);
  ivec2 local = dst - params.p1.xy;
  vec4 c;
  if (params.p2.y == 0) {
    c = texelFetch(source_image, params.p0.xy + local, 0);
  } else {
    vec2 src_size = vec2(textureSize(source_image, 0));
    vec2 uv = (vec2(params.p0.xy) + (vec2(local) + 0.5) * vec2(params.p0.zw) / vec2(params.p1.zw)) / src_size;
    c = texture(source_image, uv);
  }
  c *= exp2(float(params.p2.x));
  if (params.p2.z != 0) {
    if (isnan(c.r)) c.r = 0.0;
    if (isnan(c.g)) c.g = 0.0;
    if (isnan(c.b)) c.b = 0.0;
    if (isnan(c.a)) c.a = 0.0;
    c = clamp(c, vec4(-65504.0), vec4(65504.0));
  }
  out_color = c;
}
)GLSL";

const char* kResolveDepthFs = R"GLSL(#version 460
layout(binding = 0, std140) uniform Params { ivec4 p0; ivec4 p1; ivec4 p2; ivec4 p3; } params;
layout(binding = 1) uniform sampler2D source_image;
layout(location = 0) out vec4 out_color;
void main() {
  ivec2 dst = ivec2(gl_FragCoord.xy);
  ivec2 local = dst - params.p1.xy;
  float d;
  if (params.p2.y == 0) {
    d = texelFetch(source_image, params.p0.xy + local, 0).r;
  } else {
    vec2 src_size = vec2(textureSize(source_image, 0));
    vec2 uv = (vec2(params.p0.xy) + (vec2(local) + 0.5) * vec2(params.p0.zw) / vec2(params.p1.zw)) / src_size;
    d = texture(source_image, uv).r;
  }
  d = clamp(d, 0.0, 1.0);
  gl_FragDepth = d;
  out_color = vec4(d);
}
)GLSL";

const char* kDepthHandoffFs = R"GLSL(#version 460
layout(binding = 0, std140) uniform Params { ivec4 p0; ivec4 p1; ivec4 p2; ivec4 p3; } params;
layout(binding = 1) uniform sampler2D source_image;
layout(location = 0) out vec4 out_color;
void main() {
  float d = texelFetch(source_image, ivec2(gl_FragCoord.xy), 0).r;
  if (params.p0.x != 0 && d <= 0.0) discard;
  d = clamp(d, 0.0, 1.0);
  gl_FragDepth = d;
  out_color = vec4(d);
}
)GLSL";

const char* kPresentFs = R"GLSL(#version 460
layout(binding = 0, std140) uniform Params { ivec4 p0; ivec4 p1; ivec4 p2; ivec4 p3; } params;
layout(binding = 1) uniform sampler2D source_image;
layout(location = 0) out vec4 out_color;
void main() {
  ivec2 dst = ivec2(gl_FragCoord.xy);
  vec4 c;
  if (params.p1.x == 0) {
    c = texelFetch(source_image, dst, 0);
  } else {
    vec2 uv = (vec2(dst) + 0.5) / vec2(params.p0.zw);
    c = texture(source_image, uv);
  }
  out_color = c;
}
)GLSL";

struct alignas(16) FsParamBlock {
  int32_t v[16]{};
};

struct VertexDeclaration {
  uint32_t device = 0;
  uint32_t declaration = 0;
  uint32_t maximum_stream = 0;
  std::vector<VertexElement> elements;
};

struct VertexStreamState {
  uint32_t buffer = 0;
  uint32_t offset = 0;
  uint32_t stride = 0;
  uint32_t stride_words = 0;
};

struct DeviceState {
  uint32_t pixel_shader = 0;
  uint32_t vertex_shader = 0;
  uint32_t vertex_declaration = 0;
  uint32_t index_buffer = 0;
  std::array<VertexStreamState, kVertexStreamCount> streams{};
};

struct VirtualResourceRecord {
  VirtualResourceKind kind = VirtualResourceKind::kTexture;
  uint32_t wrapper = 0;
  uint32_t companion = 0;
  uint32_t guest_backing_width = 0;
  uint32_t guest_backing_height = 0;
  uint32_t logical_width = 0;
  uint32_t logical_height = 0;
  uint32_t physical_width = 0;
  uint32_t physical_height = 0;
  uint32_t packed_depth_source = 0;
  VirtualResourceScaleDomain scale_domain = VirtualResourceScaleDomain::kLogical;
  uint32_t constructor_caller = 0;
  uint64_t lifetime = 0;
  bool guest_write_conflict = false;

  bool HasSameIdentity(const RegisterVirtualResourceCommand& command) const {
    return kind == command.kind && wrapper == command.wrapper &&
           companion == command.companion &&
           guest_backing_width == command.guest_backing_width &&
           guest_backing_height == command.guest_backing_height &&
           logical_width == command.logical_width &&
           logical_height == command.logical_height &&
           physical_width == command.physical_width &&
           physical_height == command.physical_height &&
           scale_domain == command.scale_domain &&
           constructor_caller == command.constructor_caller &&
           packed_depth_source == command.packed_depth_source;
  }
};

struct ReflectionRecord {
  uint32_t physical_width = 0;
  uint32_t physical_height = 0;
  uint32_t sample_count_override = 0;
};

struct TextureResource {
  uint32_t handle = 0;
  xenos::xe_gpu_texture_fetch_t fetch{};
  TextureInfo info{};
  std::array<uint32_t, 6> image_key{};
  DkMemBlock mem = nullptr;
  DkImage image{};
  DkImageView view{};
  uint32_t descriptor_slot = UINT32_MAX;
  DkImageFormat format = DkImageFormat_None;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mip_levels = 1;
  uint32_t layers = 1;
  bool cube = false;
  bool depth = false;
  bool gpu_produced = false;
  bool valid = false;
  uint64_t virtual_lifetime = 0;
  uint32_t raw_swizzle = kSwizzleRGBA;
  uint64_t initialized_levels = 0;
  uint64_t mem_bytes = 0;
  uint64_t last_used = 0;
  uint64_t last_used_frame = 0;
  DkImageType type = DkImageType_2D;
  std::vector<uint8_t> debug_staging;
  uint32_t debug_blocks_x = 0;
  uint32_t debug_blocks_y = 0;
  uint32_t debug_row_pitch = 0;
};

struct BoundTexture {
  uint32_t image_slot = UINT32_MAX;
  uint32_t sampler_slot = 0;
  uint32_t width = 1;
  uint32_t height = 1;
  uint32_t swizzle = kSwizzleRGBA;
  bool is_cube = false;
  bool valid = false;
};

struct CapturedBuffer {
  uint32_t handle = 0;
  uint32_t flags = 0;
  uint32_t guest_address = 0;
  uint32_t guest_size = 0;
  bool locked = false;
};

struct VertexCacheEntry {
  uint32_t flags = 0;
  uint32_t guest_address = 0;
  uint32_t guest_size = 0;
  uint64_t declaration_key = 0;
  uint64_t shader_hash = 0;
  uint32_t stream = 0;
  uint32_t stream_offset = 0;
  uint32_t stride = 0;
  uint64_t last_used_frame = 0;
  Deko3DBufferArena::Allocation alloc{};
};

struct IndexCacheEntry {
  uint32_t flags = 0;
  uint32_t guest_address = 0;
  uint32_t guest_size = 0;
  uint64_t last_used_frame = 0;
  Deko3DBufferArena::Allocation alloc{};
};

struct UboCacheEntry {
  uint64_t hash = 0;
  uint32_t size = 0;
  uint8_t* cpu = nullptr;
  DkGpuAddr gpu = 0;
};

struct FsPipeline {
  DkShader fs{};
  DkMemBlock fs_mem = nullptr;
  bool attempted = false;
  bool ready = false;
};

enum class FsKind : uint32_t {
  kClearColor = 0,
  kClearDepth = 1,
  kResolveColor = 2,
  kResolveDepth = 3,
  kDepthHandoff = 4,
  kPresent = 5,
  kCount = 6,
};

uint32_t GetFloat32VertexElementComponentCount(uint32_t type) {
  switch (type) {
    case 0x2C83A4: return 1;
    case 0x2C23A5: return 2;
    case 0x2A23B9: return 3;
    case 0x1A23A6: return 4;
    default: return 0;
  }
}

uint64_t HashBytes64(const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  uint64_t h = 14695981039346656037ull;
  for (size_t i = 0; i < size; ++i) {
    h ^= bytes[i];
    h *= 1099511628211ull;
  }
  return h;
}

void ConvertVertexPayloadForDeko(uint8_t* destination, const uint8_t* source, size_t size,
                                 const VertexDeclaration& declaration,
                                 const Deko3DStageShaderMeta& shader, uint32_t vertex_stream,
                                 uint32_t stream_offset, uint32_t stride) {
  core::CopyGuestWordsToHost(destination, source, size);
  if (!stride || stream_offset >= size) return;
  for (const VertexElement& element : declaration.elements) {
    if (element.stream != vertex_stream || element.offset >= stride) continue;
    const auto shader_input = std::find_if(
        shader.vertex_inputs.begin(), shader.vertex_inputs.end(),
        [&element](const auto& input) {
          return input.location ==
                 core::ConvertVertexUsageToLocation(element.usage, element.usage_index);
        });
    if (shader_input == shader.vertex_inputs.end()) continue;
    const uint32_t component_16_count = core::GetVertexElement16BitComponentCount(element.type);
    const bool unsigned_color = element.type == 0x182886 && shader_input->numeric_type == 2;
    if (!component_16_count && element.type != 0x1A2187 && !unsigned_color) continue;
    const size_t element_size =
        component_16_count ? size_t(component_16_count) * sizeof(uint16_t) : sizeof(uint32_t);
    for (size_t vertex_offset = size_t(stream_offset) + element.offset;
         vertex_offset <= size && element_size <= size - vertex_offset; vertex_offset += stride) {
      if (component_16_count) {
        for (uint32_t component = 0; component < component_16_count; ++component) {
          uint16_t value;
          const size_t component_offset = vertex_offset + size_t(component) * sizeof(uint16_t);
          std::memcpy(&value, source + component_offset, sizeof(value));
          value = __builtin_bswap16(value);
          std::memcpy(destination + component_offset, &value, sizeof(value));
        }
      } else if (element.type == 0x1A2187) {
        uint32_t value;
        std::memcpy(&value, destination + vertex_offset, sizeof(value));
        value = (value & 0x3FFFFFFFu) | 0x40000000u;
        std::memcpy(destination + vertex_offset, &value, sizeof(value));
      } else {
        std::swap(destination[vertex_offset], destination[vertex_offset + 2]);
      }
    }
  }
}

}  // namespace

struct Deko3DGraphicsSystem::Impl {
  // Device and services.
  std::mutex mutex;
  DkDevice dk_device = nullptr;
  DkQueue dk_queue = nullptr;
  std::unique_ptr<plume::Deko3DDevice> plume_device;
  std::unique_ptr<ui::deko3d::Deko3DPresenter> presenter;
  Deko3DCommandRing ring;
  Deko3DBufferArena arena;
  Deko3DSurfacePool pool;
  std::unique_ptr<IDeko3DShaderBackend> backend;
  std::unique_ptr<::gta4::deko3d::DkshDiskCache> fs_dksh_cache;
  memory::Memory* memory = nullptr;
  std::filesystem::path shader_cache_root;
  bool initialized = false;
  bool frame_open = false;
  bool backend_initialized = false;
  bool fs_cache_initialized = false;
  std::filesystem::path backend_cache_root;

  // Frame-local state.
  uint64_t bound_desc_epoch = 0;
  bool force_desc_barrier = true;
  uint64_t bound_backend_code_epoch = 0;
  uint64_t bound_fs_code_epoch = 0;
  bool image_write_dirty = false;
  uint64_t fs_code_epoch = 1;
  std::array<FsPipeline, size_t(FsKind::kCount)> fs_pipelines{};
  DkShader fs_vs{};
  DkMemBlock fs_vs_mem = nullptr;
  bool fs_vs_attempted = false;
  bool fs_vs_ready = false;
  std::unordered_map<uint64_t, std::vector<UboCacheEntry>> ubo_cache;

  // Game state.
  std::unordered_map<uint32_t, uint64_t> vertex_shader_hashes;
  std::unordered_map<uint32_t, uint64_t> pixel_shader_hashes;
  std::unordered_map<uint64_t, VertexDeclaration> declarations;
  std::unordered_map<uint32_t, DeviceState> devices;
  std::unordered_map<uint32_t, VirtualResourceRecord> virtuals;
  uint64_t next_virtual_lifetime = 1;
  std::unordered_map<uint32_t, ReflectionRecord> reflections;
  std::unordered_map<uint32_t, EnvironmentalDataV2> environments;

  // GPU resources.
  std::unordered_map<uint32_t, std::unique_ptr<TextureResource>> textures;
  std::unordered_set<uint32_t> dirty_textures;
  std::unordered_map<std::string, uint32_t> sampler_cache;
  std::unordered_map<uint32_t, std::string> sampler_keys_by_slot;
  uint32_t sampler_evict_cursor = 1;
  std::unordered_map<uint32_t, std::vector<std::unique_ptr<VertexCacheEntry>>> vertex_cache;
  std::unordered_map<uint32_t, std::vector<std::unique_ptr<IndexCacheEntry>>> index_cache;
  std::unique_ptr<TextureResource> fallback_2d_tex;
  std::unique_ptr<TextureResource> fallback_cube_tex;
  uint64_t texture_clock = 0;
  uint64_t texture_bytes = 0;
  uint64_t pending_texture_bytes = 0;
  uint64_t vertex_cache_bytes = 0;
  uint64_t index_cache_bytes = 0;
  uint64_t frame_counter = 0;
  std::unordered_map<uint32_t, uint64_t> vertex_texture_frame;

  // Stats for bounded diagnostics.
  std::atomic<uint64_t> draw_attempts{0};
  std::atomic<uint64_t> draw_recorded{0};
  std::atomic<uint64_t> draw_skipped{0};
  std::array<std::atomic<uint64_t>, 64> skip_reasons{};
  std::atomic<uint64_t> resolve_count{0};
  std::atomic<uint64_t> present_count{0};
  std::atomic<uint64_t> textures_created{0};
  std::atomic<uint64_t> texture_upload_bytes{0};
  std::atomic<uint64_t> vertex_conversions{0};
  std::atomic<uint64_t> vertex_conversion_bytes{0};
  std::atomic<uint64_t> index_conversions{0};
  std::atomic<uint64_t> texture_evictions{0};
  std::atomic<uint64_t> present_failures{0};
  std::atomic<uint64_t> resolve_failures{0};
  std::atomic<uint64_t> resolve_destination_failures{0};
  std::atomic<uint64_t> texture_needs_swizzle{0};
  std::atomic<uint64_t> bind_surface{0};
  std::atomic<uint64_t> bind_cpu{0};
  std::atomic<uint64_t> bind_fallback{0};
  std::atomic<uint64_t> bind_none{0};
  std::atomic<uint64_t> bind_unbound{0};
  std::atomic<uint64_t> bind_failed{0};
  std::atomic<uint64_t> texfail_prepare{0};
  std::atomic<uint64_t> texfail_mips{0};
  std::atomic<uint64_t> texfail_virtual_backing{0};
  std::atomic<uint64_t> texfail_block{0};
  std::atomic<uint64_t> texfail_staging{0};
  std::atomic<uint64_t> texfail_arena{0};
  std::atomic<uint64_t> texfail_decode{0};
  std::atomic<uint64_t> texfail_image{0};
  std::atomic<uint64_t> texfail_desc{0};
  std::atomic<uint64_t> texfail_gpumismatch{0};
  std::atomic<uint64_t> fallback_frames{0};
  uint32_t debug_texfail_logged = 0;
  uint32_t debug_bindfail_logged = 0;

  void SkipDraw(uint32_t reason) {
    if (reason < skip_reasons.size()) {
      skip_reasons[reason].fetch_add(1, std::memory_order_relaxed);
    }
    draw_skipped.fetch_add(1, std::memory_order_relaxed);
  }
  bool logged_shader_wait = false;
  bool logged_no_target = false;
  bool logged_texture_fail = false;
  bool logged_stream_fail = false;
  bool logged_fs_fail = false;
  bool logged_sampler_exhausted = false;
  bool logged_present_fail = false;
  bool logged_topology = false;
  uint32_t debug_last_rt_handle = 0;
  uint32_t debug_last_rt_format = 0;
  uint32_t debug_last_mrt_handle = 0;
  uint32_t debug_last_mrt_format = 0;
  uint32_t debug_clear_logged = 0;
  uint32_t debug_depth_clear_logged = 0;
  uint32_t debug_clear_index = 0;
  uint32_t debug_texture_dump_count = 0;
  uint32_t debug_mrt_logged = 0;
  std::unordered_map<uint32_t, uint32_t> debug_frame_draw_counts;
  std::unordered_map<uint32_t, uint32_t> debug_tex_format_ok;
  std::unordered_map<uint32_t, uint32_t> debug_tex_format_fail;
  uint64_t debug_bind_surface = 0;
  uint64_t debug_bind_cpu = 0;
  uint64_t debug_bind_fallback = 0;
  uint64_t debug_bind_none = 0;

// ---------------------------------------------------------------------------
// Device, frame and utility pipeline management.
// ---------------------------------------------------------------------------

  // -------------------------------------------------------------------------
  // First-launch stock shader cache wait screen.
  // -------------------------------------------------------------------------
  static constexpr uint32_t kWaitScreenWidth = 1280;
  static constexpr uint32_t kWaitScreenHeight = 720;
  std::vector<uint8_t> wait_screen_pixels;

  static void WaitFillRect(uint8_t* bgra, uint32_t w, uint32_t h, int x0, int y0, int x1, int y1,
                           uint8_t b, uint8_t g, uint8_t r) {
    x0 = std::clamp(x0, 0, int(w));
    x1 = std::clamp(x1, 0, int(w));
    y0 = std::clamp(y0, 0, int(h));
    y1 = std::clamp(y1, 0, int(h));
    for (int y = y0; y < y1; ++y) {
      uint8_t* row = bgra + (size_t(y) * w + size_t(x0)) * 4;
      for (int x = x0; x < x1; ++x) {
        row[0] = b;
        row[1] = g;
        row[2] = r;
        row[3] = 255;
        row += 4;
      }
    }
  }

  static int WaitTextWidth(const char* text, int scale) {
    const int count = int(std::strlen(text));
    return count ? count * gta4::deko3d::kWaitFontWidth * scale : 0;
  }

  static void WaitDrawText(uint8_t* bgra, uint32_t w, uint32_t h, int x, int y, int scale,
                           const char* text, uint8_t b, uint8_t g, uint8_t r) {
    const int cw = gta4::deko3d::kWaitFontWidth;
    const int ch = gta4::deko3d::kWaitFontHeight;
    for (const char* p = text; *p; ++p) {
      const unsigned char c = static_cast<unsigned char>(*p);
      if (c >= 32 && c < 127) {
        const int gi = c - 32;
        for (int gy = 0; gy < ch; ++gy) {
          const uint16_t bits = gta4::deko3d::kWaitFontBits[gi][gy];
          if (!bits) continue;
          for (int gx = 0; gx < cw; ++gx) {
            if (!(bits & (1u << gx))) continue;
            WaitFillRect(bgra, w, h, x + gx * scale, y + gy * scale, x + (gx + 1) * scale,
                         y + (gy + 1) * scale, b, g, r);
          }
        }
      }
      x += cw * scale;
      if (x >= int(w)) break;
    }
  }

  void ComposeShaderWaitScreen(bool complete, uint32_t done, uint32_t total, uint32_t failed) {
    const uint32_t w = kWaitScreenWidth;
    const uint32_t h = kWaitScreenHeight;
    wait_screen_pixels.resize(size_t(w) * size_t(h) * 4);
    uint8_t* px = wait_screen_pixels.data();
    // Green terminal background with subtle scanlines.
    for (uint32_t y = 0; y < h; ++y) {
      uint8_t* row = px + size_t(y) * size_t(w) * 4;
      const uint8_t g = (y % 3 == 0) ? 15 : 9;
      for (uint32_t x = 0; x < w; ++x) {
        row[0] = 4;
        row[1] = g;
        row[2] = 2;
        row[3] = 255;
        row += 4;
      }
    }
    const uint8_t b = 60, g = 255, r = 90;
    WaitFillRect(px, w, h, 36, 36, int(w) - 36, 42, b / 2, g / 2, r / 2);
    WaitFillRect(px, w, h, 36, int(h) - 42, int(w) - 36, int(h) - 36, b / 2, g / 2, r / 2);
    WaitFillRect(px, w, h, 36, 36, 42, int(h) - 36, b / 2, g / 2, r / 2);
    WaitFillRect(px, w, h, int(w) - 42, 36, int(w) - 36, int(h) - 36, b / 2, g / 2, r / 2);

    const int scale = 2;
    const int line_h = gta4::deko3d::kWaitFontHeight * scale;
    int y = 84;
    WaitDrawText(px, w, h, 84, y, scale, "GTA IV - DEKO3D", b, g, r);
    y += line_h + 14;
    WaitDrawText(px, w, h, 84, y, scale, "SHADER CACHE BUILDER", b, g, r);
    y += line_h + 40;
    if (!complete) {
      WaitDrawText(px, w, h, 84, y, scale, "COMPILING SHADERS FOR FIRST LAUNCH", 190, 255, 190);
      y += line_h + 18;
      WaitDrawText(px, w, h, 84, y, scale, "THIS HAPPENS ONCE. DO NOT TURN OFF THE CONSOLE.",
                   150, 210, 150);
      const int bx0 = 140;
      const int bx1 = int(w) - 140;
      const int by0 = 468;
      const int by1 = 522;
      WaitFillRect(px, w, h, bx0 - 6, by0 - 6, bx1 + 6, by1 + 6, 30, 100, 36);
      WaitFillRect(px, w, h, bx0, by0, bx1, by1, 8, 26, 10);
      const float frac = total ? std::clamp(float(done) / float(total), 0.0f, 1.0f) : 0.0f;
      const int fill_x = bx0 + int(float(bx1 - bx0) * frac);
      WaitFillRect(px, w, h, bx0, by0, fill_x, by1, 70, 255, 100);
      char line[112];
      const int pct = total ? int(100.0f * float(done) / float(total)) : 0;
      std::snprintf(line, sizeof(line), "%u / %u SHADERS   %d%%", done, total, pct);
      WaitDrawText(px, w, h, (int(w) - WaitTextWidth(line, scale)) / 2, by0 - line_h - 16, scale,
                   line, 210, 255, 210);
      if (failed) {
        std::snprintf(line, sizeof(line), "RETRYING FAILED SHADERS: %u", failed);
        WaitDrawText(px, w, h, 84, by1 + 26, scale, line, 255, 200, 120);
      }
    } else {
      WaitDrawText(px, w, h, 84, y, scale, "SHADER CACHE READY", 190, 255, 190);
      y += line_h + 18;
      char line[112];
      std::snprintf(line, sizeof(line), "%u SHADERS CACHED - REUSED ON EVERY LAUNCH", done);
      WaitDrawText(px, w, h, 84, y, scale, line, 150, 210, 150);
      if (failed) {
        const int fy = y + line_h + 12;
        std::snprintf(line, sizeof(line), "WARNING: %u SHADERS FAILED TO COMPILE", failed);
        WaitDrawText(px, w, h, 84, fy, scale, line, 255, 200, 120);
      }
      const char* btn = "PRESS A TO START GAME";
      const int bscale = 3;
      const int bw = WaitTextWidth(btn, bscale) + 72;
      const int bh = gta4::deko3d::kWaitFontHeight * bscale + 54;
      const int bx = (int(w) - bw) / 2;
      const int by = 440;
      WaitFillRect(px, w, h, bx, by, bx + bw, by + bh, 70, 255, 100);
      WaitFillRect(px, w, h, bx + 5, by + 5, bx + bw - 5, by + bh - 5, 8, 32, 12);
      WaitDrawText(px, w, h, bx + 36, by + 27, bscale, btn, 150, 255, 160);
    }
  }

  void RunShaderCachePrebuildWaitLoop() {
    if (!backend || shader_cache_root.empty()) return;
    const std::filesystem::path marker =
        shader_cache_root / "deko3d_dksh" / "stock_prebuilt_v4.done";
    std::error_code ec;
    if (std::filesystem::exists(marker, ec)) {
      std::fprintf(stderr, "[gta4-deko3d] stock shader cache present, skipping prebuild\n");
      return;
    }
    std::fprintf(stderr, "[gta4-deko3d] stock shader prebuild starting\n");
    backend->StartStockPrebuild();
    if (!backend->StockPrebuildActive()) return;

    bool have_pad = false;
#if REX_PLATFORM_SWITCH
    PadState pad{};
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    have_pad = true;
#endif
    auto last_screen = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    uint32_t last_done = UINT32_MAX;
    bool complete_screen = false;
    const bool screen_ok = presenter != nullptr;
    if (screen_ok) {
      ComposeShaderWaitScreen(false, 0, backend->StockPrebuildTotal(), 0);
      presenter->PresentWaitScreen(wait_screen_pixels.data(), kWaitScreenWidth,
                                   kWaitScreenHeight);
      last_screen = std::chrono::steady_clock::now();
    }
    for (;;) {
      const bool active = backend->StockPrebuildActive();
      const uint32_t total = backend->StockPrebuildTotal();
      const uint32_t done = backend->StockPrebuildDone();
      const uint32_t failed = backend->StockPrebuildFailed();
      if (active) {
        const auto now = std::chrono::steady_clock::now();
        if (screen_ok &&
            (done != last_done || now - last_screen > std::chrono::milliseconds(150))) {
          ComposeShaderWaitScreen(false, done, total, failed);
          presenter->PresentWaitScreen(wait_screen_pixels.data(), kWaitScreenWidth,
                                       kWaitScreenHeight);
          last_screen = now;
          last_done = done;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        continue;
      }
      if (!complete_screen) {
        complete_screen = true;
        last_done = UINT32_MAX;
        std::fprintf(stderr,
                     "[gta4-deko3d] stock shader prebuild finished total=%u done=%u failed=%u\n",
                     total, done, failed);
      }
      if (have_pad) {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad);
        if (down & (HidNpadButton_A | HidNpadButton_Plus)) break;
      } else {
        break;
      }
      const auto now = std::chrono::steady_clock::now();
      if (screen_ok && now - last_screen > std::chrono::milliseconds(100)) {
        ComposeShaderWaitScreen(true, done, total, failed);
        presenter->PresentWaitScreen(wait_screen_pixels.data(), kWaitScreenWidth,
                                     kWaitScreenHeight);
        last_screen = now;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
    std::error_code mkdir_ec;
    std::filesystem::create_directories(marker.parent_path(), mkdir_ec);
    std::ofstream out(marker, std::ios::binary | std::ios::trunc);
    if (out) {
      out << "version=4\n";
      out << "total=" << backend->StockPrebuildTotal() << "\n";
      out << "failed=" << backend->StockPrebuildFailed() << "\n";
    }
    if (presenter) presenter->ReleaseWaitScreenResources();
    wait_screen_pixels.clear();
    wait_screen_pixels.shrink_to_fit();
  }

bool InitializeDevice() {
  if (initialized) return true;
  DkDeviceMaker device_maker;
  dkDeviceMakerDefaults(&device_maker);
  device_maker.flags = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
  dk_device = dkDeviceCreate(&device_maker);
  if (!dk_device) {
    REXLOG_ERROR("[gta4-deko3d] dkDeviceCreate failed");
    return false;
  }
  DkQueueMaker queue_maker;
  dkQueueMakerDefaults(&queue_maker, dk_device);
  queue_maker.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_MediumPrio |
                      DkQueueFlags_DisableZcull;
  queue_maker.commandMemorySize = 1u << 20;
  queue_maker.flushThreshold = queue_maker.commandMemorySize / 8;
  queue_maker.perWarpScratchMemorySize = 128u << 10;
  dk_queue = dkQueueCreate(&queue_maker);
  if (!dk_queue) {
    dkDeviceDestroy(dk_device);
    dk_device = nullptr;
    REXLOG_ERROR("[gta4-deko3d] dkQueueCreate failed");
    return false;
  }
  plume_device = std::make_unique<plume::Deko3DDevice>();
  plume_device->dk = dk_device;
  plume_device->queue = dk_queue;
  if (!ring.Initialize(dk_device, dk_queue) || !arena.Initialize(dk_device) ||
      !pool.Initialize(dk_device)) {
    REXLOG_ERROR("[gta4-deko3d] Failed to initialize ring, arena or surface pool");
    Shutdown();
    return false;
  }
  if (!backend) backend = std::make_unique<Deko3DShaderBackend>();
  EnsureBackendInitialized();
  initialized = true;
  REXLOG_INFO("[gta4-deko3d] device initialized");
  std::fprintf(stderr, "[gta4-deko3d] device initialized\n");
  return true;
}

void EnsureBackendInitialized() {
  if (!backend || !dk_device) return;
  if (!backend_initialized ||
      (!shader_cache_root.empty() && shader_cache_root != backend_cache_root)) {
    backend->Initialize(dk_device, shader_cache_root);
    backend_initialized = true;
    backend_cache_root = shader_cache_root;
  }
  if (!shader_cache_root.empty() && !fs_cache_initialized) {
    fs_dksh_cache = std::make_unique<::gta4::deko3d::DkshDiskCache>(
        shader_cache_root / "deko3d_fs");
    fs_cache_initialized = true;
  }
}

void Shutdown() {
  if (ring.cmd()) ring.WaitIdle();
  for (auto& pipeline : fs_pipelines) {
    if (pipeline.fs_mem) {
      dkMemBlockDestroy(pipeline.fs_mem);
      pipeline.fs_mem = nullptr;
    }
    pipeline = FsPipeline{};
  }
  if (fs_vs_mem) {
    dkMemBlockDestroy(fs_vs_mem);
    fs_vs_mem = nullptr;
  }
  fs_vs = DkShader{};
  fs_vs_ready = false;
  fs_vs_attempted = false;
  fs_dksh_cache.reset();
  fs_cache_initialized = false;
  if (backend) {
    backend->Shutdown();
    backend_initialized = false;
  }
  backend_cache_root.clear();
  // Release cached GPU resources before device destruction.
  for (auto& [handle, entry] : textures) {
    (void)handle;
    if (entry && entry->mem) {
      dkMemBlockDestroy(entry->mem);
      entry->mem = nullptr;
    }
  }
  textures.clear();
  dirty_textures.clear();
  vertex_texture_frame.clear();
  texture_bytes = 0;
  pending_texture_bytes = 0;
  texture_clock = 0;
  vertex_cache_bytes = 0;
  index_cache_bytes = 0;
  auto destroy_fallback = [this](std::unique_ptr<TextureResource>& texture) {
    if (!texture) return;
    if (texture->mem) {
      dkMemBlockDestroy(texture->mem);
      texture->mem = nullptr;
    }
    if (texture->descriptor_slot != UINT32_MAX) {
      pool.ReleaseImageDescriptor(texture->descriptor_slot);
      texture->descriptor_slot = UINT32_MAX;
    }
    texture.reset();
  };
  destroy_fallback(fallback_2d_tex);
  destroy_fallback(fallback_cube_tex);
  sampler_cache.clear();
  sampler_keys_by_slot.clear();
  sampler_evict_cursor = 1;
  vertex_cache.clear();
  index_cache.clear();
  ring.Shutdown();
  pool.Shutdown();
  arena.Shutdown();
  presenter.reset();
  if (plume_device) {
    // Deko3DDevice destroys its own dk/queue in its destructor; we own them.
    plume_device->queue = nullptr;
    plume_device->dk = nullptr;
    plume_device.reset();
  }
  if (dk_queue) {
    dkQueueDestroy(dk_queue);
    dk_queue = nullptr;
  }
  if (dk_device) {
    dkDeviceDestroy(dk_device);
    dk_device = nullptr;
  }
  frame_open = false;
  initialized = false;
  ubo_cache.clear();
  vertex_shader_hashes.clear();
  pixel_shader_hashes.clear();
  declarations.clear();
  devices.clear();
  virtuals.clear();
  next_virtual_lifetime = 1;
  reflections.clear();
  environments.clear();
  bound_backend_code_epoch = 0;
  bound_fs_code_epoch = 0;
  bound_desc_epoch = 0;
  force_desc_barrier = true;
  image_write_dirty = false;
}

bool BeginFrameIfNeeded() {
  if (!initialized || !dk_device) return false;
  if (frame_open) return true;
  ring.BeginFrame();
  pool.BindDescriptorHeaps(ring.cmd());
  force_desc_barrier = true;
  bound_desc_epoch = 0;
  bound_backend_code_epoch = 0;
  bound_fs_code_epoch = 0;
  image_write_dirty = false;
  ubo_cache.clear();
  ++frame_counter;
  frame_open = true;
  return true;
}

void EnsureBackendShaderBarrier(DkCmdBuf cmd) {
  if (!backend) return;
  const uint64_t epoch = backend->ShaderCodeEpoch();
  if (epoch != bound_backend_code_epoch) {
    dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Shader);
    bound_backend_code_epoch = epoch;
  }
}

void EnsureFsShaderBarrier(DkCmdBuf cmd) {
  if (fs_code_epoch != bound_fs_code_epoch) {
    dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Shader);
    bound_fs_code_epoch = fs_code_epoch;
  }
}

void EnsureDescriptorBarrier(DkCmdBuf cmd) {
  const uint64_t epoch = pool.descriptor_epoch();
  if (force_desc_barrier || epoch != bound_desc_epoch) {
    dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Descriptors);
    bound_desc_epoch = epoch;
    force_desc_barrier = false;
  }
}

void EnsureImageReadBarrier(DkCmdBuf cmd) {
  if (image_write_dirty) {
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
    image_write_dirty = false;
  }
}

bool UploadUbo(const void* data, uint32_t size, uint32_t* out_size, DkGpuAddr* out_gpu) {
  if (!data || !size || size > DK_UNIFORM_BUF_MAX_SIZE) return false;
  size = AlignUp32(size, 16);
  const uint64_t hash = HashBytes64(data, size) ^ (uint64_t(size) << 32);
  auto& bucket = ubo_cache[hash];
  for (const UboCacheEntry& entry : bucket) {
    if (entry.size == size && std::memcmp(entry.cpu, data, size) == 0) {
      if (out_size) *out_size = size;
      if (out_gpu) *out_gpu = entry.gpu;
      return true;
    }
  }
  auto slice = ring.AllocateScratch(size, DK_UNIFORM_BUF_ALIGNMENT);
  if (!slice) return false;
  std::memcpy(slice.cpu, data, size);
  bucket.push_back({hash, size, static_cast<uint8_t*>(slice.cpu), slice.gpu});
  if (out_size) *out_size = size;
  if (out_gpu) *out_gpu = slice.gpu;
  return true;
}

  struct DebugImageStats {
    uint64_t pixels = 0;
    uint64_t nonzero = 0;
    double mean[4] = {0, 0, 0, 0};
    uint32_t max_byte = 0;
    uint8_t sample[4] = {0, 0, 0, 0};
  };

  static uint32_t DebugBytesPerPixel(DkImageFormat format) {
    switch (format) {
      case DkImageFormat_RGBA16_Float: return 8;
      case DkImageFormat_RGBA8_Unorm:
      case DkImageFormat_R32_Float:
      case DkImageFormat_RG16_Float: return 4;
      default: return 0;
    }
  }

  bool DebugReadbackImage(DkImage image, uint32_t width, uint32_t height, uint32_t bpp,
                          bool save_pixels, DebugImageStats& stats,
                          std::vector<uint8_t>& pixels) {
    stats = {};
    pixels.clear();
    if (!dk_device || !dk_queue || !width || !height || (bpp != 4 && bpp != 8)) {
      return false;
    }
    const uint32_t row_pitch = AlignUp32(width * bpp, 256u);
    const uint32_t bytes = row_pitch * height;
    if (!bytes || bytes > 0x4000000u) return false;
    DkMemBlockMaker mb;
    dkMemBlockMakerDefaults(&mb, dk_device, AlignUp32(bytes, DK_MEMBLOCK_ALIGNMENT));
    mb.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
    DkMemBlock readback = dkMemBlockCreate(&mb);
    if (!readback) return false;
    DkMemBlockMaker cm;
    dkMemBlockMakerDefaults(&cm, dk_device, 0x10000);
    cm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    DkMemBlock cmd_mem = dkMemBlockCreate(&cm);
    DkCmdBufMaker cbm;
    dkCmdBufMakerDefaults(&cbm, dk_device);
    DkCmdBuf cmd = dkCmdBufCreate(&cbm);
    if (!cmd_mem || !cmd) {
      if (cmd) dkCmdBufDestroy(cmd);
      if (cmd_mem) dkMemBlockDestroy(cmd_mem);
      dkMemBlockDestroy(readback);
      return false;
    }
    dkCmdBufAddMemory(cmd, cmd_mem, 0, 0x10000);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageView view;
    dkImageViewDefaults(&view, &image);
    DkImageRect rect{0, 0, 0, width, height, 1};
    DkCopyBuf dst{dkMemBlockGetGpuAddr(readback), row_pitch, bytes};
    dkCmdBufCopyImageToBuffer(cmd, &view, &rect, &dst, 0);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    const DkCmdList list = dkCmdBufFinishList(cmd);
    DkFence fence{};
    {
      std::lock_guard queue_lock(rex::ui::deko3d::QueueLock());
      dkQueueSubmitCommands(dk_queue, list);
      dkQueueSignalFence(dk_queue, &fence, true);
      dkQueueFlush(dk_queue);
    }
    const DkResult wait = dkFenceWait(&fence, 2000000000ll);
    if (wait == DkResult_Success) {
      uint8_t* base = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(readback));
#if REX_PLATFORM_SWITCH
      armDCacheFlush(base, bytes);
#endif
      stats.pixels = uint64_t(width) * height;
      std::array<double, 4> sums{};
      pixels.resize(size_t(width) * uint64_t(height) * uint64_t(bpp));
      for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* row = base + size_t(y) * row_pitch;
        std::memcpy(pixels.data() + size_t(y) * width * bpp, row, size_t(width) * bpp);
        for (uint32_t x = 0; x < width; ++x) {
          const uint8_t* p = row + size_t(x) * bpp;
          bool any = false;
          for (uint32_t b = 0; b < bpp; ++b) {
            if (p[b]) any = true;
            if (p[b] > stats.max_byte) stats.max_byte = p[b];
          }
          if (any) ++stats.nonzero;
          if (bpp == 4) {
            for (uint32_t ch = 0; ch < 4; ++ch) sums[ch] += double(p[ch]) / 255.0;
          } else {
            for (uint32_t ch = 0; ch < 4; ++ch) {
              uint16_t h = 0;
              std::memcpy(&h, p + ch * 2, 2);
              float v = DebugHalfToFloat(h);
              if (std::isfinite(v)) sums[ch] += double(std::clamp(v, -1000.0f, 1000.0f));
            }
          }
        }
      }
      if (stats.pixels) {
        for (uint32_t ch = 0; ch < 4; ++ch) stats.mean[ch] = sums[ch] / double(stats.pixels);
        if (pixels.size() >= bpp) {
          if (bpp == 4) {
            std::memcpy(stats.sample, pixels.data() + pixels.size() - 4, 4);
          } else {
            for (uint32_t ch = 0; ch < 4; ++ch) {
              uint16_t h = 0;
              std::memcpy(&h, pixels.data() + pixels.size() - 8 + ch * 2, 2);
              float v = std::clamp(DebugHalfToFloat(h), 0.0f, 1.0f);
              stats.sample[ch] = uint8_t(v * 255.0f + 0.5f);
            }
          }
        }
      }
    }
    dkCmdBufDestroy(cmd);
    dkMemBlockDestroy(cmd_mem);
    dkMemBlockDestroy(readback);
    return wait == DkResult_Success;
  }

  bool DebugReadbackBlocks(DkImage image, uint32_t width, uint32_t height, uint32_t block_bytes,
                           uint32_t blocks_x, uint32_t blocks_y, uint32_t row_pitch,
                           std::vector<uint8_t>& out) {
    out.clear();
    if (!dk_device || !dk_queue || !block_bytes || !blocks_x || !blocks_y || !row_pitch) {
      return false;
    }
    const uint32_t bytes = row_pitch * blocks_y;
    if (!bytes || bytes > 0x4000000u) return false;
    DkMemBlockMaker mb;
    dkMemBlockMakerDefaults(&mb, dk_device, AlignUp32(bytes, DK_MEMBLOCK_ALIGNMENT));
    mb.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached;
    DkMemBlock readback = dkMemBlockCreate(&mb);
    if (!readback) return false;
    DkMemBlockMaker cm;
    dkMemBlockMakerDefaults(&cm, dk_device, 0x10000);
    cm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    DkMemBlock cmd_mem = dkMemBlockCreate(&cm);
    DkCmdBufMaker cbm;
    dkCmdBufMakerDefaults(&cbm, dk_device);
    DkCmdBuf cmd = dkCmdBufCreate(&cbm);
    if (!cmd_mem || !cmd) {
      if (cmd) dkCmdBufDestroy(cmd);
      if (cmd_mem) dkMemBlockDestroy(cmd_mem);
      dkMemBlockDestroy(readback);
      return false;
    }
    dkCmdBufAddMemory(cmd, cmd_mem, 0, 0x10000);
    DkImageView view;
    dkImageViewDefaults(&view, &image);
    DkImageRect rect{0, 0, 0, width, height, 1};
    DkCopyBuf dst{dkMemBlockGetGpuAddr(readback), row_pitch, bytes};
    dkCmdBufCopyImageToBuffer(cmd, &view, &rect, &dst, 0);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_L2Cache);
    const DkCmdList list = dkCmdBufFinishList(cmd);
    DkFence fence{};
    {
      std::lock_guard queue_lock(rex::ui::deko3d::QueueLock());
      dkQueueSubmitCommands(dk_queue, list);
      dkQueueSignalFence(dk_queue, &fence, true);
      dkQueueFlush(dk_queue);
    }
    const DkResult wait = dkFenceWait(&fence, 2000000000ll);
    if (wait == DkResult_Success) {
      uint8_t* base = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(readback));
#if REX_PLATFORM_SWITCH
      armDCacheFlush(base, bytes);
#endif
      out.assign(base, base + bytes);
    }
    dkCmdBufDestroy(cmd);
    dkMemBlockDestroy(cmd_mem);
    dkMemBlockDestroy(readback);
    return wait == DkResult_Success;
  }

  static float DebugHalfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
      if (!mant) {
        bits = sign;
      } else {
        exp = 127 - 15 + 1;
        while (!(mant & 0x400u)) {
          mant <<= 1;
          --exp;
        }
        mant &= 0x3FFu;
        bits = sign | (exp << 23) | (mant << 13);
      }
    } else if (exp == 31) {
      bits = sign | 0x7F800000u | (mant << 13);
    } else {
      bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
  }

  static void DebugStorePpmRaw(const char* name, const uint8_t* data, uint32_t width,
                               uint32_t height, uint32_t bpp, float exposure) {
    if (!data || !width || !height) return;
    std::vector<uint8_t> rgb(size_t(width) * height * 3u);
    for (size_t i = 0, n = size_t(width) * height; i < n; ++i) {
      float channels[4] = {0, 0, 1, 1};
      if (bpp == 4) {
        channels[0] = data[i * 4 + 0] / 255.0f;
        channels[1] = data[i * 4 + 1] / 255.0f;
        channels[2] = data[i * 4 + 2] / 255.0f;
        channels[3] = data[i * 4 + 3] / 255.0f;
      } else {
        for (int c = 0; c < 4; ++c) {
          uint16_t h = 0;
          std::memcpy(&h, data + i * 8 + c * 2, 2);
          channels[c] = DebugHalfToFloat(h);
        }
      }
      for (int c = 0; c < 3; ++c) {
        float v = channels[c] * exposure;
        if (!(v > 0.0f)) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        rgb[i * 3 + c] = uint8_t(v * 255.0f + 0.5f);
      }
    }
    const char* prefixes[3] = {"sdmc:/switch/gta4nx/", "/switch/gta4nx/", ""};
    for (const char* prefix : prefixes) {
      std::string path = std::string(prefix) + name;
      FILE* file = std::fopen(path.c_str(), "wb");
      if (!file) continue;
      std::fprintf(file, "P6\n%u %u\n255\n", width, height);
      std::fwrite(rgb.data(), 1, rgb.size(), file);
      std::fclose(file);
      REXLOG_INFO("[gta4-deko3d] debug image wrote {:.240}", path);
      return;
    }
    REXLOG_INFO("[gta4-deko3d] debug image write failed {:.240}", name);
  }

  static void DebugStorePpm(const char* name, const uint8_t* rgba, uint32_t width,
                            uint32_t height) {
    DebugStorePpmRaw(name, rgba, width, height, 4, 1.0f);
  }

  static void DebugStoreFile(const char* name, const void* data, size_t size) {
    if (!data || !size) return;
    const char* prefixes[3] = {"sdmc:/switch/gta4nx/", "/switch/gta4nx/", ""};
    for (const char* prefix : prefixes) {
      std::string path = std::string(prefix) + name;
      FILE* file = std::fopen(path.c_str(), "wb");
      if (!file) continue;
      std::fwrite(data, 1, size, file);
      std::fclose(file);
      REXLOG_INFO("[gta4-deko3d] debug file wrote {:.240} bytes={}", path, size);
      return;
    }
    REXLOG_INFO("[gta4-deko3d] debug file write failed {:.240}", name);
  }

  void DebugPresentProbe(uint64_t present_index, TextureResource* source,
                         const PresentCommand& command) {
    (void)command;
    auto get_count = [](const std::atomic<uint64_t>& v) {
      return static_cast<unsigned long long>(v.load(std::memory_order_relaxed));
    };
    size_t cpu_textures = 0, gpu_textures = 0;
    uint64_t cpu_texbytes = 0, gpu_texbytes = 0;
    for (const auto& [handle, r] : textures) {
      (void)handle;
      if (!r) continue;
      if (r->gpu_produced) {
        ++gpu_textures;
        gpu_texbytes += r->mem_bytes;
      } else {
        ++cpu_textures;
        cpu_texbytes += r->mem_bytes;
      }
    }
    const struct mallinfo heap = mallinfo();
    std::fprintf(stderr,
                 "[gta4-deko3d] stats present=%llu heapused=%d heapfree=%d attempts=%llu "
                 "recorded=%llu skipped=%llu "
                 "resolves=%llu textures=%zu texbytes=%llu texcpu=%zu/%llu texgpu=%zu/%llu "
                 "vcache=%llu icache=%llu surfs=%zu/%llu texcreated=%llu texupload=%llu "
                 "vconv=%llu vbytes=%llu iconv=%llu evict=%llu pend=%llu pfail=%llu "
                 "rfail=%llu rdstfail=%llu",
                 static_cast<unsigned long long>(present_index), int(heap.uordblks),
                 int(heap.fordblks), get_count(draw_attempts),
                 get_count(draw_recorded), get_count(draw_skipped), get_count(resolve_count),
                 textures.size(), static_cast<unsigned long long>(texture_bytes), cpu_textures,
                 static_cast<unsigned long long>(cpu_texbytes), gpu_textures,
                 static_cast<unsigned long long>(gpu_texbytes),
                 static_cast<unsigned long long>(vertex_cache_bytes),
                 static_cast<unsigned long long>(index_cache_bytes), pool.surface_count(),
                 static_cast<unsigned long long>(pool.total_memory_bytes()),
                 get_count(textures_created), get_count(texture_upload_bytes),
                 get_count(vertex_conversions), get_count(vertex_conversion_bytes),
                 get_count(index_conversions), get_count(texture_evictions),
                 static_cast<unsigned long long>(pending_texture_bytes),
                 get_count(present_failures), get_count(resolve_failures),
                 get_count(resolve_destination_failures));
    for (uint32_t i = 0; i < skip_reasons.size(); ++i) {
      const uint64_t count = skip_reasons[i].load(std::memory_order_relaxed);
      if (count) std::fprintf(stderr, " sk%u=%llu", i, static_cast<unsigned long long>(count));
    }
    std::fprintf(stderr, "\n");
    std::fprintf(stderr,
                 "[gta4-deko3d] stats2 bind S=%llu T=%llu F=%llu N=%llu unbound=%llu "
                 "badbind=%llu swz=%llu fmtok=%zu fmtfail=%zu vprep=%llu vmip=%llu "
                 "vvirt=%llu vblk=%llu vstg=%llu varena=%llu vdec=%llu vimg=%llu vdesc=%llu "
                 "vgpum=%llu",
                 get_count(bind_surface), get_count(bind_cpu), get_count(bind_fallback),
                 get_count(bind_none), get_count(bind_unbound), get_count(bind_failed),
                 get_count(texture_needs_swizzle), debug_tex_format_ok.size(),
                 debug_tex_format_fail.size(), get_count(texfail_prepare), get_count(texfail_mips),
                 get_count(texfail_virtual_backing), get_count(texfail_block),
                 get_count(texfail_staging), get_count(texfail_arena), get_count(texfail_decode),
                 get_count(texfail_image), get_count(texfail_desc),
                 get_count(texfail_gpumismatch));
    for (const auto& [format, count] : debug_tex_format_fail) {
      std::fprintf(stderr, " fail%x=%u", format, count);
    }
    for (const auto& [format, count] : debug_tex_format_ok) {
      std::fprintf(stderr, " ok%x=%u", format, count);
    }
    std::fprintf(stderr, "\n");
    if (source && source->valid && source->width && source->height &&
        (present_index <= 4 || (present_index % 600) == 0)) {
      const uint32_t bpp = DebugBytesPerPixel(source->format);
      if (bpp == 4 || bpp == 8) {
        DebugImageStats stats{};
        std::vector<uint8_t> pixels;
        if (DebugReadbackImage(source->image, source->width, source->height, bpp, true, stats,
                               pixels) &&
            stats.pixels) {
          const double luma = (stats.mean[0] + stats.mean[1] + stats.mean[2]) / 3.0;
          {
            char frame_name[64];
            std::snprintf(frame_name, sizeof(frame_name), "probe_%llu.ppm",
                          static_cast<unsigned long long>(present_index));
            if (bpp == 4) {
              DebugStorePpm(frame_name, pixels.data(), source->width, source->height);
            } else {
              DebugStorePpmRaw(frame_name, pixels.data(), source->width, source->height, 8, 1.0f);
            }
          }
          if (luma > 0.98) {
            char name[64];
            std::snprintf(name, sizeof(name), "probe_white_%llu.ppm",
                          static_cast<unsigned long long>(present_index));
            if (bpp == 4) {
              DebugStorePpm(name, pixels.data(), source->width, source->height);
            } else {
              DebugStorePpmRaw(name, pixels.data(), source->width, source->height, 8, 1.0f);
            }
            std::fprintf(stderr,
                         "[gta4-deko3d] probe white present=%llu src=%08x %ux%u luma=%.4f\n",
                         static_cast<unsigned long long>(present_index), source->handle,
                         source->width, source->height, luma);
          } else {
            std::fprintf(stderr,
                         "[gta4-deko3d] probe present=%llu src=%08x %ux%u luma=%.4f rgb=%.3f/"
                         "%.3f/%.3f\n",
                         static_cast<unsigned long long>(present_index), source->handle,
                         source->width, source->height, luma, stats.mean[0], stats.mean[1],
                         stats.mean[2]);
          }
        }
      }
    }
  }

  bool MakeShaderFromDksh(const std::vector<uint8_t>& dksh, DkMemBlock* out_mem,
                          DkShader* out_shader) {
  if (!dk_device || dksh.empty()) return false;
  const uint32_t size = static_cast<uint32_t>(dksh.size());
  const uint32_t aligned =
      AlignUp32(size + DK_SHADER_CODE_UNUSABLE_SIZE, DK_MEMBLOCK_ALIGNMENT);
  DkMemBlockMaker block_maker;
  dkMemBlockMakerDefaults(&block_maker, dk_device, aligned);
  block_maker.flags =
      DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code;
  DkMemBlock block = dkMemBlockCreate(&block_maker);
  if (!block) return false;
  std::memcpy(dkMemBlockGetCpuAddr(block), dksh.data(), size);
  DkShaderMaker shader_maker;
  dkShaderMakerDefaults(&shader_maker, block, 0);
  dkShaderInitialize(out_shader, &shader_maker);
  if (!dkShaderIsValid(out_shader)) {
    dkMemBlockDestroy(block);
    return false;
  }
  *out_mem = block;
  return true;
}

bool CompileFsStage(bool vertex, const char* glsl, std::vector<uint8_t>& out_dksh,
                    std::string& out_log) {
  static constexpr uint64_t kVertexSalt = 0x9E3779B97F4A7C15ull;
  static constexpr uint64_t kFragmentSalt = 0xD1B54A32D192ED03ull;
  const std::string text(glsl);
  const uint64_t hash =
      ::gta4::deko3d::Deko3DShaderTranslator::HashString(text) ^
      (vertex ? kVertexSalt : kFragmentSalt);
  if (fs_dksh_cache && fs_dksh_cache->Lookup(hash, out_dksh)) return true;
  if (!CompileUamShader(vertex, text, out_dksh, out_log)) return false;
  if (fs_dksh_cache) fs_dksh_cache->Store(hash, out_dksh);
  return true;
}

bool EnsureFullscreenVs() {
  if (fs_vs_ready) return true;
  if (fs_vs_attempted) return false;
  fs_vs_attempted = true;
  std::vector<uint8_t> dksh;
  std::string log;
  if (!CompileFsStage(true, kFullscreenVs, dksh, log)) {
    REXLOG_ERROR("[gta4-deko3d] fullscreen vertex compile failed: {}", log);
    return false;
  }
  if (!MakeShaderFromDksh(dksh, &fs_vs_mem, &fs_vs)) return false;
  fs_vs_ready = true;
  fs_code_epoch++;
  return true;
}

FsPipeline* GetFsPipeline(FsKind kind) {
  const size_t index = size_t(kind);
  if (index >= fs_pipelines.size()) return nullptr;
  FsPipeline& pipeline = fs_pipelines[index];
  if (pipeline.ready) return &pipeline;
  if (pipeline.attempted) return nullptr;
  pipeline.attempted = true;
  if (!EnsureFullscreenVs()) return nullptr;
  const char* glsl = nullptr;
  switch (kind) {
    case FsKind::kClearColor: glsl = kClearColorFs; break;
    case FsKind::kClearDepth: glsl = kClearDepthFs; break;
    case FsKind::kResolveColor: glsl = kResolveColorFs; break;
    case FsKind::kResolveDepth: glsl = kResolveDepthFs; break;
    case FsKind::kDepthHandoff: glsl = kDepthHandoffFs; break;
    case FsKind::kPresent: glsl = kPresentFs; break;
    default: return nullptr;
  }
  std::vector<uint8_t> dksh;
  std::string log;
  if (!CompileFsStage(false, glsl, dksh, log)) {
    REXLOG_ERROR("[gta4-deko3d] fullscreen fragment compile failed kind={}: {}", uint32_t(kind),
                 log);
    return nullptr;
  }
  if (!MakeShaderFromDksh(dksh, &pipeline.fs_mem, &pipeline.fs)) return nullptr;
  pipeline.ready = true;
  fs_code_epoch++;
  return &pipeline;
}

bool BindFsPipeline(DkCmdBuf cmd, FsKind kind, FsPipeline** out_pipeline) {
  FsPipeline* pipeline = GetFsPipeline(kind);
  if (!pipeline) return false;
  EnsureFsShaderBarrier(cmd);
  const DkShader* stages[2] = {&fs_vs, &pipeline->fs};
  dkCmdBufBindShaders(cmd, DkStageFlag_Vertex | DkStageFlag_Fragment, stages, 2);
  if (out_pipeline) *out_pipeline = pipeline;
  return true;
}

void BindDefaultDrawStates(DkCmdBuf cmd, bool blend, bool depth_write, bool depth_test,
                           bool stencil, DkCompareOp depth_op, DkCompareOp stencil_op,
                           DkStencilOp stencil_pass, uint8_t stencil_mask, bool cull_none) {
  DkRasterizerState rasterizer;
  dkRasterizerStateDefaults(&rasterizer);
  rasterizer.cullMode = cull_none ? DkFace_None : DkFace_Back;
  rasterizer.frontFace = DkFrontFace_CCW;
  rasterizer.polygonModeFront = DkPolygonMode_Fill;
  rasterizer.polygonModeBack = DkPolygonMode_Fill;
  rasterizer.depthClampEnable = 0;
  dkCmdBufBindRasterizerState(cmd, &rasterizer);
  DkMultisampleState multisample;
  dkMultisampleStateDefaults(&multisample);
  dkCmdBufBindMultisampleState(cmd, &multisample);
  DkColorState color_state;
  dkColorStateDefaults(&color_state);
  color_state.blendEnableMask = blend ? 0x0Fu : 0u;
  color_state.alphaCompareOp = DkCompareOp_Always;
  dkCmdBufBindColorState(cmd, &color_state);
  DkColorWriteState write_state;
  dkColorWriteStateDefaults(&write_state);
  dkCmdBufBindColorWriteState(cmd, &write_state);
  std::array<DkBlendState, 8> blend_states{};
  for (auto& state : blend_states) dkBlendStateDefaults(&state);
  dkCmdBufBindBlendStates(cmd, 0, blend_states.data(), 8);
  DkDepthStencilState ds;
  dkDepthStencilStateDefaults(&ds);
  ds.depthTestEnable = depth_test;
  ds.depthWriteEnable = depth_write;
  ds.depthCompareOp = depth_op;
  ds.stencilTestEnable = stencil;
  ds.stencilFrontCompareOp = stencil_op;
  ds.stencilBackCompareOp = stencil_op;
  ds.stencilFrontPassOp = stencil_pass;
  ds.stencilBackPassOp = stencil_pass;
  ds.stencilFrontFailOp = DkStencilOp_Keep;
  ds.stencilBackFailOp = DkStencilOp_Keep;
  ds.stencilFrontDepthFailOp = DkStencilOp_Keep;
  ds.stencilBackDepthFailOp = DkStencilOp_Keep;
  dkCmdBufBindDepthStencilState(cmd, &ds);
  dkCmdBufSetSampleMask(cmd, 1);
  dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, stencil_mask, 0xFF, 0xFF);
  std::array<DkVtxAttribState, 32> fixed_attributes{};
  for (auto& attribute : fixed_attributes) {
    std::memset(&attribute, 0, sizeof(attribute));
    attribute.isFixed = 1;
    attribute.size = DkVtxAttribSize_1x32;
    attribute.type = DkVtxAttribType_Float;
  }
  dkCmdBufBindVtxAttribState(cmd, fixed_attributes.data(), 32);
  std::array<DkVtxBufferState, 16> empty_buffers{};
  dkCmdBufBindVtxBufferState(cmd, empty_buffers.data(), 16);
}

bool EnsureFallbackTextures() {
  if (fallback_2d_tex && fallback_cube_tex) return true;
  if (!frame_open) return false;
  DkCmdBuf cmd = ring.cmd();
  auto make_fallback = [&](bool cube, std::unique_ptr<TextureResource>& out) -> bool {
    auto resource = std::make_unique<TextureResource>();
    resource->width = 1;
    resource->height = 1;
    resource->mip_levels = 1;
    resource->layers = cube ? 6u : 1u;
    resource->cube = cube;
    resource->format = DkImageFormat_RGBA8_Unorm;
    resource->type = cube ? DkImageType_Cubemap : DkImageType_2D;
    if (!CreateDkImage(dk_device, resource->type, resource->format, 1, 1, cube ? 6 : 0, 1, 0,
                       resource->mem, resource->image)) {
      return false;
    }
    dkImageViewDefaults(&resource->view, &resource->image);
    resource->descriptor_slot = pool.AcquireImageDescriptor(resource->view);
    if (resource->descriptor_slot == UINT32_MAX) {
      dkMemBlockDestroy(resource->mem);
      resource->mem = nullptr;
      return false;
    }
    auto slice = ring.AllocateScratch(256, 256);
    if (!slice) {
      dkMemBlockDestroy(resource->mem);
      resource->mem = nullptr;
      pool.ReleaseImageDescriptor(resource->descriptor_slot);
      resource->descriptor_slot = UINT32_MAX;
      return false;
    }
    std::memset(slice.cpu, 0, 256);
    DkCopyBuf copy{slice.gpu, 4, 4};
    const uint32_t layers = cube ? 6u : 1u;
    for (uint32_t layer = 0; layer < layers; ++layer) {
      DkImageView view;
      dkImageViewDefaults(&view, &resource->image);
      DkImageRect rect{0, 0, layer, 1, 1, 1};
      dkCmdBufCopyBufferToImage(cmd, &copy, &view, &rect, 0);
    }
    resource->valid = true;
    out = std::move(resource);
    return true;
  };
  if (!fallback_2d_tex && !make_fallback(false, fallback_2d_tex)) return false;
  if (!fallback_cube_tex && !make_fallback(true, fallback_cube_tex)) return false;
  dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
  return true;
}

Deko3DSurface* EnsureSurfaceInitialized(Deko3DSurface* surface) {
  if (!surface || !surface->valid) return nullptr;
  if (!surface->needs_init) return surface;
  if (!frame_open) return nullptr;
  DkCmdBuf cmd = ring.cmd();
  if (surface->desc.is_depth) {
    dkCmdBufBindRenderTargets(cmd, nullptr, 0, &surface->view);
    dkCmdBufClearDepthStencil(cmd, true, 0.0f, 0xFFu, 0u);
  } else {
    const DkImageView* views[1] = {&surface->view};
    dkCmdBufBindRenderTargets(cmd, views, 1, nullptr);
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 0.0f);
  }
  surface->needs_init = false;
  image_write_dirty = true;
  return surface;
}

Deko3DSurface* AcquireColorSurface(const SurfaceDescriptor& descriptor) {
  if (!descriptor.handle || !descriptor.width || !descriptor.height) return nullptr;
  uint32_t width = descriptor.width;
  uint32_t height = descriptor.height;
  if (auto it = virtuals.find(descriptor.handle);
      it != virtuals.end() && it->second.kind == VirtualResourceKind::kSurface &&
      it->second.logical_width == descriptor.width &&
      it->second.logical_height == descriptor.height) {
    if (it->second.physical_width) width = it->second.physical_width;
    if (it->second.physical_height) height = it->second.physical_height;
  }
  if (auto it = reflections.find(descriptor.handle); it != reflections.end()) {
    if (it->second.physical_width) width = it->second.physical_width;
    if (it->second.physical_height) height = it->second.physical_height;
  }
  if (!width || !height || width > 16384 || height > 16384) return nullptr;
  Deko3DSurfaceDesc surface_desc{};
  surface_desc.guest_address = descriptor.handle;
  surface_desc.width = width;
  surface_desc.height = height;
  surface_desc.logical_width = descriptor.width;
  surface_desc.logical_height = descriptor.height;
  surface_desc.levels = 1;
  surface_desc.samples = 1;
  surface_desc.format = SurfaceToDkFormat(descriptor.format, false);
  surface_desc.is_depth = false;
  surface_desc.is_render_target = true;
  Deko3DSurface* surface = pool.AcquireSurface(surface_desc, ring);
  if (!surface) return nullptr;
  if (surface->needs_init) EnsureSurfaceInitialized(surface);
  return surface;
}

Deko3DSurface* AcquireDepthSurface(const SurfaceDescriptor& descriptor) {
  if (!descriptor.handle || !descriptor.width || !descriptor.height) return nullptr;
  uint32_t width = descriptor.width;
  uint32_t height = descriptor.height;
  if (auto it = virtuals.find(descriptor.handle);
      it != virtuals.end() && it->second.kind == VirtualResourceKind::kSurface &&
      it->second.logical_width == descriptor.width &&
      it->second.logical_height == descriptor.height) {
    if (it->second.physical_width) width = it->second.physical_width;
    if (it->second.physical_height) height = it->second.physical_height;
  }
  if (auto it = reflections.find(descriptor.handle); it != reflections.end()) {
    if (it->second.physical_width) width = it->second.physical_width;
    if (it->second.physical_height) height = it->second.physical_height;
  }
  if (!width || !height || width > 16384 || height > 16384) return nullptr;
  Deko3DSurfaceDesc surface_desc{};
  surface_desc.guest_address = descriptor.handle;
  surface_desc.width = width;
  surface_desc.height = height;
  surface_desc.logical_width = descriptor.width;
  surface_desc.logical_height = descriptor.height;
  surface_desc.levels = 1;
  surface_desc.samples = 1;
  surface_desc.format = SurfaceToDkFormat(descriptor.format, true);
  surface_desc.is_depth = true;
  surface_desc.is_render_target = true;
  Deko3DSurface* surface = pool.AcquireSurface(surface_desc, ring);
  if (!surface) return nullptr;
  if (surface->needs_init) EnsureSurfaceInitialized(surface);
  return surface;
}

// ---------------------------------------------------------------------------
// Texture and buffer resource management.
// ---------------------------------------------------------------------------

static constexpr uint64_t kTextureMemoryBudget = 128ull * 1024ull * 1024ull;
static constexpr uint64_t kTextureMemoryTarget = 112ull * 1024ull * 1024ull;
static constexpr size_t kTextureCountLimit = 768;
static constexpr size_t kTextureCountTarget = 512;

void DeferredReleaseTexture(TextureResource* resource) {
  if (!resource) return;
  if (resource->mem_bytes) {
    texture_bytes = texture_bytes > resource->mem_bytes ? texture_bytes - resource->mem_bytes : 0;
    resource->mem_bytes = 0;
  }
  if (!resource->mem) return;
  DkMemBlock mem = resource->mem;
  const uint32_t slot = resource->descriptor_slot;
  resource->mem = nullptr;
  resource->descriptor_slot = UINT32_MAX;
  resource->valid = false;
  const uint64_t bytes = dkMemBlockGetSize(mem);
  // Only the current and previous frames can still reference the texture.
  const bool can_free_now = !frame_open || resource->last_used_frame + 2 <= frame_counter;
  if (can_free_now) {
    dkMemBlockDestroy(mem);
    if (slot != UINT32_MAX) pool.ReleaseImageDescriptor(slot);
    return;
  }
  pending_texture_bytes += bytes;
  ring.DeferDestroy([this, mem, slot, bytes]() {
    pending_texture_bytes = pending_texture_bytes > bytes ? pending_texture_bytes - bytes : 0;
    if (mem) dkMemBlockDestroy(mem);
    if (slot != UINT32_MAX) pool.ReleaseImageDescriptor(slot);
  });
}

void DestroyTexture(uint32_t handle) {
  auto it = textures.find(handle);
  if (it == textures.end()) return;
  if (it->second) DeferredReleaseTexture(it->second.get());
  textures.erase(it);
}

void EvictTextures(uint64_t target_bytes, size_t target_count, bool include_recent) {
  if (texture_bytes + pending_texture_bytes <= target_bytes && textures.size() <= target_count) {
    return;
  }
  std::vector<std::pair<uint64_t, uint32_t>> candidates;
  candidates.reserve(textures.size());
  for (const auto& [handle, resource] : textures) {
    if (!resource || !resource->valid) continue;
    // Never evict a texture referenced by the current frame.
    if (resource->last_used_frame >= frame_counter) continue;
    if (!include_recent && resource->last_used_frame + 2 > frame_counter) continue;
    if (dirty_textures.find(handle) != dirty_textures.end()) continue;
    // Virtual and reflection textures are host-owned or have no
    // reconstructible guest backing; keep their authoritative copies resident.
    if (virtuals.find(handle) != virtuals.end() ||
        reflections.find(handle) != reflections.end()) {
      continue;
    }
    candidates.emplace_back(resource->last_used, handle);
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  for (const auto& candidate : candidates) {
    if (texture_bytes + pending_texture_bytes <= target_bytes && textures.size() <= target_count) {
      break;
    }
    DestroyTexture(candidate.second);
    texture_evictions.fetch_add(1, std::memory_order_relaxed);
  }
}

void MaybeEvictTextures(bool aggressive = false) {
  if (aggressive) {
    EvictTextures(24ull * 1024ull * 1024ull, 192, true);
    return;
  }
  if (texture_bytes + pending_texture_bytes > kTextureMemoryBudget ||
      textures.size() > kTextureCountLimit) {
    EvictTextures(kTextureMemoryTarget, kTextureCountTarget, false);
  }
}

TextureResource* CreateResolvedTexture(uint32_t handle, const xenos::xe_gpu_texture_fetch_t& fetch,
                                       bool want_depth) {
  TextureInfo info{};
  if (!TextureInfo::Prepare(fetch, &info)) return nullptr;
  if (info.mip_min_level > info.mip_max_level || info.mip_max_level >= xenos::kTextureMaxMips) {
    return nullptr;
  }
  if (info.dimension != xenos::DataDimension::k2DOrStacked &&
      info.dimension != xenos::DataDimension::kCube) {
    return nullptr;
  }
  if (info.is_stacked) return nullptr;
  TextureFormatPlan plan;
  if (!GetTextureFormatPlan(info.format, plan)) return nullptr;
  if (plan.depth != want_depth) return nullptr;
  uint32_t width = info.width + 1;
  uint32_t height = info.height + 1;
  uint64_t virtual_lifetime = 0;
  if (auto it = virtuals.find(handle); it != virtuals.end()) {
    if (it->second.kind != VirtualResourceKind::kTexture ||
        it->second.logical_width != width || it->second.logical_height != height) {
      return nullptr;
    }
    virtual_lifetime = it->second.lifetime;
    if (it->second.physical_width) width = it->second.physical_width;
    if (it->second.physical_height) height = it->second.physical_height;
  }
  if (auto it = reflections.find(handle); it != reflections.end()) {
    if (it->second.physical_width) width = it->second.physical_width;
    if (it->second.physical_height) height = it->second.physical_height;
  }
  if (!width || !height || width > 16384 || height > 16384) return nullptr;
  const uint32_t mip_levels = std::max(1u, info.mip_max_level + 1u);
  const bool cube = info.dimension == xenos::DataDimension::kCube;
  const uint32_t layers = cube ? 6u : 1u;
  const DkImageType type = cube ? DkImageType_Cubemap : DkImageType_2D;
  if (auto existing = textures.find(handle); existing != textures.end() && existing->second &&
      existing->second->valid && existing->second->gpu_produced &&
      existing->second->depth == want_depth && existing->second->type == type &&
      existing->second->format == plan.dk_format && existing->second->width == width &&
      existing->second->height == height && existing->second->mip_levels == mip_levels) {
    existing->second->fetch = fetch;
    existing->second->info = info;
    existing->second->image_key = NativeTextureImageFetchKey(fetch);
    existing->second->raw_swizzle = plan.raw_swizzle;
    existing->second->virtual_lifetime = virtual_lifetime;
    existing->second->last_used = ++texture_clock;
    existing->second->last_used_frame = frame_counter;
    if (virtual_lifetime) {
      if (auto vit = virtuals.find(handle); vit != virtuals.end()) {
        vit->second.guest_write_conflict = false;
      }
    }
    return existing->second.get();
  }
  MaybeEvictTextures();
  auto resource = std::make_unique<TextureResource>();
  resource->handle = handle;
  resource->fetch = fetch;
  resource->info = info;
  resource->image_key = NativeTextureImageFetchKey(fetch);
  resource->format = plan.dk_format;
  resource->width = width;
  resource->height = height;
  resource->mip_levels = mip_levels;
  resource->layers = layers;
  resource->cube = cube;
  resource->depth = plan.depth;
  resource->gpu_produced = true;
  resource->virtual_lifetime = virtual_lifetime;
  resource->raw_swizzle = plan.raw_swizzle;
  resource->type = type;
  if (!CreateDkImage(dk_device, type, plan.dk_format, width, height, cube ? 6 : 0, mip_levels,
                     DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine, resource->mem,
                     resource->image)) {
    return nullptr;
  }
  dkImageViewDefaults(&resource->view, &resource->image);
  resource->descriptor_slot = pool.AcquireImageDescriptor(resource->view);
  if (resource->descriptor_slot == UINT32_MAX) {
    dkMemBlockDestroy(resource->mem);
    resource->mem = nullptr;
    return nullptr;
  }
  resource->valid = true;
  resource->mem_bytes = dkMemBlockGetSize(resource->mem);
  resource->last_used = ++texture_clock;
  resource->last_used_frame = frame_counter;
  texture_bytes += resource->mem_bytes;
  textures_created.fetch_add(1, std::memory_order_relaxed);
  TextureResource* raw = resource.get();
  // Replace only after the new image is fully ready, so a failed allocation
  // keeps the previous valid frontbuffer or render target.
  if (auto existing = textures.find(handle); existing != textures.end()) {
    if (existing->second) DeferredReleaseTexture(existing->second.get());
    existing->second = std::move(resource);
  } else {
    textures.emplace(handle, std::move(resource));
  }
  if (virtual_lifetime) {
    if (auto vit = virtuals.find(handle); vit != virtuals.end()) {
      vit->second.guest_write_conflict = false;
    }
  }
  return raw;
}

TextureResource* CreateCpuTexture(uint32_t handle, const xenos::xe_gpu_texture_fetch_t& fetch) {
  if (!memory || !frame_open) return nullptr;
  TextureInfo info{};
  if (!TextureInfo::Prepare(fetch, &info)) {
    texfail_prepare.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if (info.mip_min_level > info.mip_max_level || info.mip_max_level >= xenos::kTextureMaxMips) {
    texfail_mips.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if (info.dimension != xenos::DataDimension::k2DOrStacked &&
      info.dimension != xenos::DataDimension::k3D &&
      info.dimension != xenos::DataDimension::kCube) {
    texfail_block.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  TextureFormatPlan plan;
  if (!GetTextureFormatPlan(info.format, plan) || plan.depth) {
    ++debug_tex_format_fail[uint32_t(info.format)];
    return nullptr;
  }
  ++debug_tex_format_ok[uint32_t(info.format)];
  const uint32_t guest_block_bytes = plan.guest->bytes_per_block();
  const uint32_t host_block_bytes = plan.host->bytes_per_block();
  if (!guest_block_bytes || !host_block_bytes || !std::has_single_bit(guest_block_bytes) ||
      !std::has_single_bit(host_block_bytes)) {
    texfail_block.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  const uint32_t log2_guest_block = std::countr_zero(guest_block_bytes);
  const bool is_3d = info.dimension == xenos::DataDimension::k3D;
  const bool is_cube = info.dimension == xenos::DataDimension::kCube;
  const bool is_stacked = info.dimension == xenos::DataDimension::k2DOrStacked && info.is_stacked;
  const uint32_t layer_count =
      is_cube ? 6u : (is_stacked ? info.depth + 1u : 1u);
  const uint32_t width = info.width + 1;
  const uint32_t height = info.height + 1;
  const uint32_t depth_extent = info.depth + 1;
  const uint32_t levels = std::max(1u, info.mip_max_level + 1u);
  if (auto virtual_it = virtuals.find(handle); virtual_it != virtuals.end() &&
      virtual_it->second.kind == VirtualResourceKind::kTexture &&
      virtual_it->second.guest_backing_width && virtual_it->second.guest_backing_height &&
      (virtual_it->second.guest_backing_width < width ||
       virtual_it->second.guest_backing_height < height)) {
    // The host-owned placeholder backing is too small to reconstruct from.
    texfail_virtual_backing.fetch_add(1, std::memory_order_relaxed);
    if (debug_texfail_logged < 12) {
      ++debug_texfail_logged;
      std::fprintf(stderr,
                   "[gta4-deko3d] texfail handle=%08x reason=virtual-backing fmt=%d %ux%u "
                   "backing=%ux%u logical=%ux%u physical=%ux%u d3dfmt=%08x\n",
                   handle, int(info.format), width, height,
                   virtual_it->second.guest_backing_width,
                   virtual_it->second.guest_backing_height,
                   virtual_it->second.logical_width, virtual_it->second.logical_height,
                   virtual_it->second.physical_width, virtual_it->second.physical_height,
                   uint32_t(info.format));
    }
    return nullptr;
  }
  DkImageType image_type = DkImageType_2D;
  if (is_cube) image_type = DkImageType_Cubemap;
  else if (is_stacked) image_type = DkImageType_2DArray;
  else if (is_3d) image_type = DkImageType_3D;
  const uint32_t image_layers = is_cube ? 6u : (is_stacked ? layer_count : (is_3d ? depth_extent : 0u));
  if (width > 16384 || height > 16384) return nullptr;

  const texture_util::TextureGuestLayout guest_layout = texture_util::GetGuestTextureLayout(
      info.dimension, info.pitch >> 5, info.width + 1, info.height + 1, info.depth + 1,
      info.is_tiled, info.format, info.has_packed_mips, info.memory.base_address != 0,
      info.mip_max_level);

  struct Slice {
    uint32_t mip = 0;
    uint32_t layer = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 1;
    uint32_t row_pitch = 0;
    uint32_t host_rows = 1;
    uint32_t data_offset = 0;
    bool is_3d = false;
  };
  std::vector<Slice> slices;
  uint32_t staging_size = 0;
  for (uint32_t mip = info.mip_min_level; mip <= info.mip_max_level; ++mip) {
    uint32_t mip_width = 0, mip_height = 0;
    info.GetMipSize(mip, &mip_width, &mip_height);
    const uint32_t mip_depth = is_3d ? std::max(1u, depth_extent >> mip) : 1u;
    const TextureExtent guest_extent = info.GetMipExtent(mip, true);
    if (!guest_extent.block_pitch_h || !guest_extent.block_pitch_v) {
      texfail_block.fetch_add(1, std::memory_order_relaxed);
      return nullptr;
    }
    const uint32_t blocks_x = (mip_width + plan.guest->block_width - 1) / plan.guest->block_width;
    const uint32_t blocks_y = (mip_height + plan.guest->block_height - 1) / plan.guest->block_height;
    const uint32_t storage_width = plan.expand ? blocks_x * plan.guest->block_width : mip_width;
    const uint32_t storage_height = plan.expand ? blocks_y * plan.guest->block_height : mip_height;
    const uint32_t host_blocks_x =
        (storage_width + plan.host->block_width - 1) / plan.host->block_width;
    const uint32_t host_rows =
        (storage_height + plan.host->block_height - 1) / plan.host->block_height;
    const uint64_t row_pitch64 =
        AlignUp64(uint64_t(host_blocks_x) * host_block_bytes, 256);
    const uint64_t slice_bytes64 = row_pitch64 * host_rows * mip_depth;
    if (!row_pitch64 || !host_rows || !slice_bytes64 ||
        row_pitch64 > UINT32_MAX || slice_bytes64 > kMaxTexturePayloadBytes) {
      texfail_block.fetch_add(1, std::memory_order_relaxed);
      return nullptr;
    }
    const uint32_t row_pitch = uint32_t(row_pitch64);
    const uint32_t copies = is_3d ? 1u : layer_count;
    for (uint32_t layer = 0; layer < copies; ++layer) {
      staging_size = AlignUp32(staging_size, 256);
      if (uint64_t(staging_size) + slice_bytes64 > kMaxTexturePayloadBytes) {
        texfail_block.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
      }
      Slice slice{};
      slice.mip = mip;
      slice.layer = layer;
      slice.width = mip_width;
      slice.height = mip_height;
      slice.depth = mip_depth;
      slice.row_pitch = row_pitch;
      slice.host_rows = host_rows;
      slice.data_offset = staging_size;
      slice.is_3d = is_3d;
      slices.push_back(slice);
      staging_size += uint32_t(slice_bytes64);
    }
  }
  if (!staging_size) {
    texfail_block.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  auto staging = arena.Allocate(staging_size);
  if (!staging) {
    texfail_staging.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }

  auto fail_decode = [&]() {
    texfail_decode.fetch_add(1, std::memory_order_relaxed);
    arena.Release(staging.id, ring.completed_epoch());
    return static_cast<TextureResource*>(nullptr);
  };

  for (const Slice& slice : slices) {
    uint32_t packed_x = 0, packed_y = 0;
    const uint32_t mip_address = info.GetMipLocation(slice.mip, &packed_x, &packed_y, true);
    const uint8_t* source_base = memory->TranslatePhysical<const uint8_t*>(mip_address);
    if (!source_base) return fail_decode();
    const texture_util::TextureGuestLayout::Level& level_layout =
        slice.mip == 0 ? guest_layout.base : guest_layout.mips[slice.mip];
    const uint64_t layer_stride = level_layout.array_slice_stride_bytes;
    const uint64_t source_bounds = level_layout.level_data_extent_bytes;
    if (!source_bounds || source_bounds > kMaxTexturePayloadBytes) return fail_decode();
    const TextureExtent guest_extent = info.GetMipExtent(slice.mip, true);
    const uint32_t blocks_x =
        (slice.width + plan.guest->block_width - 1) / plan.guest->block_width;
    const uint32_t blocks_y =
        (slice.height + plan.guest->block_height - 1) / plan.guest->block_height;
    const uint32_t rows_per_image = slice.row_pitch * slice.host_rows;
    uint8_t* dst_base = static_cast<uint8_t*>(staging.cpu_ptr) + slice.data_offset;
    for (uint32_t z = 0; z < slice.depth; ++z) {
      for (uint32_t y = 0; y < blocks_y; ++y) {
        for (uint32_t x = 0; x < blocks_x; ++x) {
          const int32_t sx = int32_t(packed_x + x);
          const int32_t sy = int32_t(packed_y + y);
          int64_t block_offset;
          if (info.is_tiled) {
            block_offset =
                is_3d ? texture_util::GetTiledOffset3D(sx, sy, int32_t(z),
                                                       guest_extent.block_pitch_h,
                                                       guest_extent.block_pitch_v, log2_guest_block)
                      : texture_util::GetTiledOffset2D(sx, sy, guest_extent.block_pitch_h,
                                                       log2_guest_block);
          } else {
            block_offset = int64_t(((uint64_t(z) * guest_extent.block_pitch_v + uint64_t(sy)) *
                                        guest_extent.block_pitch_h +
                                    uint64_t(sx)) *
                                   guest_block_bytes);
          }
          if (block_offset < 0) return fail_decode();
          const uint64_t source_offset =
              uint64_t(slice.layer) * layer_stride + uint64_t(block_offset);
          if (source_offset + guest_block_bytes > source_bounds) return fail_decode();
          const uint8_t* input = source_base + source_offset;
          uint8_t* output =
              dst_base + size_t(z) * rows_per_image +
              (plan.expand
                   ? size_t(y) * plan.guest->block_height * slice.row_pitch +
                         size_t(x) * plan.guest->block_width * host_block_bytes
                   : size_t(y) * slice.row_pitch + size_t(x) * host_block_bytes);
          switch (plan.base) {
            case xenos::TextureFormat::k_CTX1:
              texture_conversion::ConvertTexelCTX1ToR8G8(info.endianness, output, input,
                                                         slice.row_pitch);
              break;
            case xenos::TextureFormat::k_DXN:
              texture_conversion::ConvertTexelDXNToR8G8(info.endianness, output, input,
                                                        slice.row_pitch);
              break;
            case xenos::TextureFormat::k_DXT5A:
              texture_conversion::ConvertTexelDXT5AToR8(info.endianness, output, input,
                                                        slice.row_pitch);
              break;
            case xenos::TextureFormat::k_DXT3A:
              DecodeDXT3AToR8(info.endianness, output, input, slice.row_pitch);
              break;
            case xenos::TextureFormat::k_5_6_5:
            case xenos::TextureFormat::k_1_5_5_5:
            case xenos::TextureFormat::k_4_4_4_4: {
              uint8_t swapped[8] = {};
              CopyGuestBlockSwapped(info.endianness, swapped, input, guest_block_bytes);
              DecodePackedTexelToRGBA8(plan.base, output, swapped, slice.row_pitch);
              break;
            }
            default:
              texture_conversion::CopySwapBlock(info.endianness, output, input, host_block_bytes);
              break;
          }
        }
      }
    }
  }

  auto resource = std::make_unique<TextureResource>();
  resource->handle = handle;
  resource->fetch = fetch;
  resource->info = info;
  resource->image_key = NativeTextureImageFetchKey(fetch);
  resource->format = plan.dk_format;
  resource->width = width;
  resource->height = height;
  resource->mip_levels = levels;
  resource->layers = is_cube ? 6u : (is_stacked ? layer_count : (is_3d ? depth_extent : 1u));
  resource->cube = is_cube;
  resource->depth = false;
  resource->gpu_produced = false;
  resource->type = image_type;
  MaybeEvictTextures();
  if (!CreateDkImage(dk_device, image_type, plan.dk_format, width, height, image_layers,
                     levels, 0, resource->mem, resource->image)) {
    texfail_image.fetch_add(1, std::memory_order_relaxed);
    if (debug_texfail_logged < 16) {
      ++debug_texfail_logged;
      std::fprintf(stderr,
                   "[gta4-deko3d] texfail handle=%08x reason=create-image fmt=%d %ux%u "
                   "levels=%u staging=%u\n",
                   handle, int(info.format), width, height, levels, staging_size);
    }
    arena.Release(staging.id, ring.completed_epoch());
    return nullptr;
  }
  dkImageViewDefaults(&resource->view, &resource->image);
  resource->descriptor_slot = pool.AcquireImageDescriptor(resource->view);
  if (resource->descriptor_slot == UINT32_MAX) {
    texfail_desc.fetch_add(1, std::memory_order_relaxed);
    dkMemBlockDestroy(resource->mem);
    resource->mem = nullptr;
    arena.Release(staging.id, ring.completed_epoch());
    return nullptr;
  }
  DkCmdBuf cmd = ring.cmd();
  for (const Slice& slice : slices) {
    DkImageView view;
    dkImageViewDefaults(&view, &resource->image);
    view.mipLevelOffset = slice.mip;
    DkCopyBuf copy{};
    copy.addr = staging.gpu_addr + slice.data_offset;
    copy.rowLength = slice.row_pitch;
    copy.imageHeight = slice.row_pitch * slice.host_rows;
    DkImageRect rect{};
    rect.x = 0;
    rect.y = 0;
    rect.z = slice.is_3d ? 0u : slice.layer;
    rect.width = slice.width;
    rect.height = slice.height;
    rect.depth = slice.depth;
    dkCmdBufCopyBufferToImage(cmd, &copy, &view, &rect, 0);
  }
  dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
  const uint64_t alloc_id = staging.id;
  ring.DeferDestroy([this, alloc_id]() { arena.Release(alloc_id, ring.completed_epoch()); });
  resource->valid = true;
  resource->mem_bytes = dkMemBlockGetSize(resource->mem);
  resource->last_used = ++texture_clock;
  resource->last_used_frame = frame_counter;
  resource->raw_swizzle = plan.raw_swizzle;
  texture_bytes += resource->mem_bytes;
  textures_created.fetch_add(1, std::memory_order_relaxed);
  texture_upload_bytes.fetch_add(staging_size, std::memory_order_relaxed);
  TextureResource* raw = resource.get();
  textures[handle] = std::move(resource);
  return raw;
}

TextureResource* CreateDeterministicVirtualTexture(uint32_t handle,
                                                    const xenos::xe_gpu_texture_fetch_t& fetch,
                                                    const VirtualResourceRecord& virtual_record) {
  if (!memory || !frame_open) return nullptr;
  TextureInfo info{};
  if (!TextureInfo::Prepare(fetch, &info)) {
    texfail_prepare.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if (info.mip_min_level > info.mip_max_level || info.mip_max_level >= xenos::kTextureMaxMips) {
    texfail_mips.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if ((info.dimension != xenos::DataDimension::k2DOrStacked &&
       info.dimension != xenos::DataDimension::kCube) ||
      info.is_stacked) {
    texfail_block.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  TextureFormatPlan plan;
  if (!GetTextureFormatPlan(info.format, plan)) {
    texfail_block.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  uint32_t width = info.width + 1;
  uint32_t height = info.height + 1;
  if (virtual_record.physical_width) width = virtual_record.physical_width;
  if (virtual_record.physical_height) height = virtual_record.physical_height;
  if (!width || !height || width > 16384 || height > 16384) return nullptr;
  const uint32_t mip_levels = std::max(1u, info.mip_max_level + 1u);
  const bool cube = info.dimension == xenos::DataDimension::kCube;
  const uint32_t layers = cube ? 6u : 1u;
  const DkImageType type = cube ? DkImageType_Cubemap : DkImageType_2D;
  MaybeEvictTextures();
  auto resource = std::make_unique<TextureResource>();
  resource->handle = handle;
  resource->fetch = fetch;
  resource->info = info;
  resource->image_key = NativeTextureImageFetchKey(fetch);
  resource->format = plan.dk_format;
  resource->width = width;
  resource->height = height;
  resource->mip_levels = mip_levels;
  resource->layers = layers;
  resource->cube = cube;
  resource->depth = plan.depth;
  resource->gpu_produced = true;
  resource->virtual_lifetime = virtual_record.lifetime;
  resource->raw_swizzle = plan.raw_swizzle;
  resource->type = type;
  if (!CreateDkImage(dk_device, type, plan.dk_format, width, height, cube ? 6 : 0, mip_levels,
                     DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine, resource->mem,
                     resource->image)) {
    texfail_image.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  dkImageViewDefaults(&resource->view, &resource->image);
  resource->descriptor_slot = pool.AcquireImageDescriptor(resource->view);
  if (resource->descriptor_slot == UINT32_MAX) {
    texfail_desc.fetch_add(1, std::memory_order_relaxed);
    dkMemBlockDestroy(resource->mem);
    resource->mem = nullptr;
    return nullptr;
  }
  DkCmdBuf cmd = ring.cmd();
  for (uint32_t level = 0; level < mip_levels; ++level) {
    for (uint32_t slice = 0; slice < layers; ++slice) {
      DkImageView target_view;
      MakeTextureTargetView(*resource, level, slice, &target_view);
      if (plan.depth) {
        dkCmdBufBindRenderTargets(cmd, nullptr, 0, &target_view);
        dkCmdBufClearDepthStencil(cmd, true, 0.0f, 0xFFu, 0u);
      } else {
        const DkImageView* views[1] = {&target_view};
        dkCmdBufBindRenderTargets(cmd, views, 1, nullptr);
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 0.0f);
      }
    }
  }
  image_write_dirty = true;
  resource->initialized_levels =
      mip_levels >= 64 ? ~uint64_t(0) : ((uint64_t(1) << mip_levels) - 1);
  resource->valid = true;
  resource->mem_bytes = dkMemBlockGetSize(resource->mem);
  resource->last_used = ++texture_clock;
  resource->last_used_frame = frame_counter;
  texture_bytes += resource->mem_bytes;
  textures_created.fetch_add(1, std::memory_order_relaxed);
  TextureResource* raw = resource.get();
  if (auto existing = textures.find(handle); existing != textures.end()) {
    if (existing->second) DeferredReleaseTexture(existing->second.get());
    existing->second = std::move(resource);
  } else {
    textures.emplace(handle, std::move(resource));
  }
  if (debug_texfail_logged < 16) {
    ++debug_texfail_logged;
    std::fprintf(stderr,
                 "[gta4-deko3d] vhost handle=%08x lifetime=%llu %ux%u fmt=%d depth=%d\n",
                 handle, static_cast<unsigned long long>(virtual_record.lifetime), width, height,
                 int(info.format), plan.depth ? 1 : 0);
  }
  return raw;
}

TextureResource* AcquireGuestTexture(uint32_t handle, const xenos::xe_gpu_texture_fetch_t& fetch) {
  if (!handle || !frame_open) return nullptr;
  if (dirty_textures.erase(handle) > 0) {
    DestroyTexture(handle);
  }
  TextureInfo requested{};
  if (!TextureInfo::Prepare(fetch, &requested)) {
    texfail_prepare.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if (requested.mip_min_level > requested.mip_max_level ||
      requested.mip_max_level >= xenos::kTextureMaxMips) {
    texfail_mips.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  auto existing = textures.find(handle);
  TextureResource* resource =
      existing != textures.end() && existing->second ? existing->second.get() : nullptr;
  if (auto virtual_it = virtuals.find(handle); virtual_it != virtuals.end() &&
      virtual_it->second.kind == VirtualResourceKind::kTexture) {
    VirtualResourceRecord& virtual_record = virtual_it->second;
    const uint32_t logical_width = requested.width + 1;
    const uint32_t logical_height = requested.height + 1;
    if (virtual_record.logical_width != logical_width ||
        virtual_record.logical_height != logical_height) {
      texfail_virtual_backing.fetch_add(1, std::memory_order_relaxed);
      if (debug_texfail_logged < 16) {
        ++debug_texfail_logged;
        std::fprintf(stderr,
                     "[gta4-deko3d] texfail handle=%08x reason=virtual-shape logical=%ux%u "
                     "request=%ux%u\n",
                     handle, virtual_record.logical_width, virtual_record.logical_height,
                     logical_width, logical_height);
      }
      return nullptr;
    }
    const bool host_generation_matches =
        resource && resource->valid && resource->gpu_produced &&
        resource->virtual_lifetime == virtual_record.lifetime &&
        !virtual_record.guest_write_conflict && resource->info.dimension == requested.dimension &&
        resource->info.format == requested.format && resource->info.width == requested.width &&
        resource->info.height == requested.height && resource->info.depth == requested.depth;
    if (host_generation_matches) {
      resource->last_used = ++texture_clock;
      resource->last_used_frame = frame_counter;
      return resource;
    }
    if (!virtual_record.guest_write_conflict) {
      return CreateDeterministicVirtualTexture(handle, fetch, virtual_record);
    }
    const bool guest_backing_complete =
        virtual_record.guest_backing_width == virtual_record.logical_width &&
        virtual_record.guest_backing_height == virtual_record.logical_height;
    if (guest_backing_complete) {
      if (resource && resource->valid && !resource->gpu_produced &&
          resource->image_key == NativeTextureImageFetchKey(fetch)) {
        resource->last_used = ++texture_clock;
        resource->last_used_frame = frame_counter;
        return resource;
      }
      DestroyTexture(handle);
      return CreateCpuTexture(handle, fetch);
    }
    texfail_virtual_backing.fetch_add(1, std::memory_order_relaxed);
    if (debug_texfail_logged < 16) {
      ++debug_texfail_logged;
      std::fprintf(stderr,
                   "[gta4-deko3d] texfail handle=%08x reason=virtual-conflict-backing "
                   "backing=%ux%u logical=%ux%u\n",
                   handle, virtual_record.guest_backing_width,
                   virtual_record.guest_backing_height, virtual_record.logical_width,
                   virtual_record.logical_height);
    }
    return nullptr;
  }
  if (existing != textures.end() && existing->second) {
    if (resource->valid) {
      if (resource->gpu_produced) {
        const bool shape_matches =
            resource->info.dimension == requested.dimension &&
            resource->info.format == requested.format &&
            resource->info.width == requested.width &&
            resource->info.height == requested.height &&
            resource->info.depth == requested.depth;
        if (shape_matches) {
          resource->last_used = ++texture_clock;
          resource->last_used_frame = frame_counter;
          return resource;
        }
        texfail_gpumismatch.fetch_add(1, std::memory_order_relaxed);
        if (debug_texfail_logged < 16) {
          ++debug_texfail_logged;
          std::fprintf(stderr,
                       "[gta4-deko3d] texfail handle=%08x reason=gpu-shape-mismatch "
                       "stored=%d/%d/%ux%u/%u want=%d/%d/%ux%u/%u\n",
                       handle, int(resource->info.format), int(resource->info.dimension),
                       resource->width, resource->height, resource->info.depth + 1,
                       int(requested.format), int(requested.dimension), requested.width + 1,
                       requested.height + 1, requested.depth + 1);
        }
      } else if (resource->image_key == NativeTextureImageFetchKey(fetch)) {
        resource->last_used = ++texture_clock;
        resource->last_used_frame = frame_counter;
        return resource;
      }
    }
    DestroyTexture(handle);
  }
  return CreateCpuTexture(handle, fetch);
}

uint32_t AcquireSamplerSlot(const xenos::xe_gpu_texture_fetch_t& fetch, uint32_t image_mips) {
  const DkSampler sampler = BuildDkSampler(fetch, image_mips);
  std::string key(reinterpret_cast<const char*>(&sampler), sizeof(sampler));
  if (auto it = sampler_cache.find(key); it != sampler_cache.end()) {
    return it->second;
  }
  uint32_t slot = pool.AcquireSamplerDescriptor(sampler);
  if (slot == UINT32_MAX) {
    // Sampler heap is full: evict one descriptor slot in round-robin order.
    for (uint32_t attempt = 0; attempt < 1023; ++attempt) {
      const uint32_t candidate = sampler_evict_cursor;
      sampler_evict_cursor = sampler_evict_cursor >= 1023 ? 1 : sampler_evict_cursor + 1;
      auto slot_it = sampler_keys_by_slot.find(candidate);
      if (slot_it == sampler_keys_by_slot.end()) continue;
      sampler_cache.erase(slot_it->second);
      sampler_keys_by_slot.erase(slot_it);
      pool.ReleaseSamplerDescriptor(candidate);
      slot = pool.AcquireSamplerDescriptor(sampler);
      break;
    }
    if (slot == UINT32_MAX) {
      if (!logged_sampler_exhausted) {
        logged_sampler_exhausted = true;
        REXLOG_WARN("[gta4-deko3d] sampler descriptor heap exhausted; using default sampler");
      }
      return 0;
    }
  }
  sampler_keys_by_slot.emplace(slot, key);
  sampler_cache.emplace(std::move(key), slot);
  return slot;
}

CapturedBuffer CaptureBuffer(uint32_t handle) const {
  CapturedBuffer buffer{};
  buffer.handle = handle;
  if (!handle || !memory) return buffer;
  const uint8_t* object = memory->TranslateVirtual<const uint8_t*>(handle);
  if (!object) return buffer;
  const uint32_t flags = GuestWord(object, 0);
  const uint32_t address_word = GuestWord(object, 24);
  const uint32_t size_word = GuestWord(object, 28);
  const auto metadata = DecodeNativeBufferMetadata(flags, address_word, size_word);
  if (!metadata) return buffer;
  if (!metadata->HasValidPayload(kMaxBufferPayloadBytes)) return buffer;
  buffer.flags = flags;
  buffer.guest_address = metadata->guest_address;
  buffer.guest_size = metadata->guest_size;
  buffer.locked = metadata->guest_locked;
  return buffer;
}

bool GetOrCreateVertexBuffer(uint32_t buffer_handle, const CapturedBuffer& buffer,
                             const VertexDeclaration& declaration, uint64_t declaration_key,
                             uint64_t shader_hash, const Deko3DStageShaderMeta& vertex_meta,
                             uint32_t stream, uint32_t stream_offset, uint32_t stride,
                             Deko3DBufferArena::Allocation* out_alloc) {
  if (!out_alloc || !buffer.handle || !buffer.guest_size || !stride ||
      stream_offset >= buffer.guest_size) {
    return false;
  }
  const uint8_t* source = memory->TranslateVirtual<const uint8_t*>(buffer.guest_address);
  if (!source) return false;
  auto& entries = vertex_cache[buffer_handle];
  if (!buffer.locked) {
    for (const auto& entry : entries) {
      if (entry && entry->flags == buffer.flags &&
          entry->guest_address == buffer.guest_address &&
          entry->guest_size == buffer.guest_size && entry->declaration_key == declaration_key &&
          entry->shader_hash == shader_hash && entry->stream == stream &&
          entry->stream_offset == stream_offset && entry->stride == stride) {
        entry->last_used_frame = frame_counter;
        *out_alloc = entry->alloc;
        return true;
      }
    }
  }
  std::vector<uint8_t> converted(buffer.guest_size);
  ConvertVertexPayloadForDeko(converted.data(), source, converted.size(), declaration,
                              vertex_meta, stream, stream_offset, stride);
  auto alloc = arena.Allocate(converted.size());
  if (!alloc) return false;
  std::memcpy(alloc.cpu_ptr, converted.data(), converted.size());
  vertex_conversions.fetch_add(1, std::memory_order_relaxed);
  vertex_conversion_bytes.fetch_add(converted.size(), std::memory_order_relaxed);
  if (buffer.locked) {
    // Locked guest buffers may change before the next unlock; never cache
    // them, just release the temporary copy once the frame's GPU work ends.
    const uint64_t id = alloc.id;
    ring.DeferDestroy([this, id]() { arena.Release(id, ring.completed_epoch()); });
    *out_alloc = alloc;
    return true;
  }
  auto entry = std::make_unique<VertexCacheEntry>();
  entry->flags = buffer.flags;
  entry->guest_address = buffer.guest_address;
  entry->guest_size = buffer.guest_size;
  entry->declaration_key = declaration_key;
  entry->shader_hash = shader_hash;
  entry->stream = stream;
  entry->stream_offset = stream_offset;
  entry->stride = stride;
  entry->last_used_frame = frame_counter;
  entry->alloc = alloc;
  *out_alloc = alloc;
  entries.push_back(std::move(entry));
  vertex_cache_bytes += buffer.guest_size;
  TrimVertexCache();
  return true;
}

bool GetOrCreateIndexBuffer(uint32_t buffer_handle, const CapturedBuffer& buffer, bool index32,
                            Deko3DBufferArena::Allocation* out_alloc) {
  if (!out_alloc || !buffer.handle || !buffer.guest_size) return false;
  auto& entries = index_cache[buffer_handle];
  for (const auto& entry : entries) {
    if (!buffer.locked && entry && entry->flags == buffer.flags &&
        entry->guest_address == buffer.guest_address &&
        entry->guest_size == buffer.guest_size) {
      entry->last_used_frame = frame_counter;
      *out_alloc = entry->alloc;
      return true;
    }
  }
  const uint8_t* source = memory->TranslateVirtual<const uint8_t*>(buffer.guest_address);
  if (!source) return false;
  auto alloc = arena.Allocate(buffer.guest_size);
  if (!alloc) return false;
  auto* dst = static_cast<uint8_t*>(alloc.cpu_ptr);
  const size_t element_size = index32 ? sizeof(uint32_t) : sizeof(uint16_t);
  size_t offset = 0;
  while (buffer.guest_size - offset >= element_size) {
    if (index32) {
      uint32_t value = 0;
      std::memcpy(&value, source + offset, sizeof(value));
      value = __builtin_bswap32(value) & xenos::kVertexIndexMask;
      std::memcpy(dst + offset, &value, sizeof(value));
    } else {
      uint16_t value = 0;
      std::memcpy(&value, source + offset, sizeof(value));
      value = __builtin_bswap16(value);
      std::memcpy(dst + offset, &value, sizeof(value));
    }
    offset += element_size;
  }
  if (offset != buffer.guest_size) {
    std::memcpy(dst + offset, source + offset, buffer.guest_size - offset);
  }
  index_conversions.fetch_add(1, std::memory_order_relaxed);
  auto entry = std::make_unique<IndexCacheEntry>();
  entry->flags = buffer.flags;
  entry->guest_address = buffer.guest_address;
  entry->guest_size = buffer.guest_size;
  entry->last_used_frame = frame_counter;
  entry->alloc = alloc;
  *out_alloc = alloc;
  entries.push_back(std::move(entry));
  index_cache_bytes += buffer.guest_size;
  TrimIndexCache();
  return true;
}

bool TrimVertexCache() {
  static constexpr uint64_t kBudget = 16ull * 1024ull * 1024ull;
  static constexpr uint64_t kTarget = 12ull * 1024ull * 1024ull;
  if (vertex_cache_bytes <= kBudget) return false;
  std::vector<VertexCacheEntry*> candidates;
  for (auto& [handle, entries] : vertex_cache) {
    (void)handle;
    for (auto& entry : entries) {
      if (entry && entry->last_used_frame < frame_counter) candidates.push_back(entry.get());
    }
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const VertexCacheEntry* a, const VertexCacheEntry* b) {
              return a->last_used_frame < b->last_used_frame;
            });
  std::unordered_set<VertexCacheEntry*> dead;
  for (VertexCacheEntry* entry : candidates) {
    if (vertex_cache_bytes <= kTarget) break;
    if (entry->alloc.id) {
      const uint64_t id = entry->alloc.id;
      ring.DeferDestroy([this, id]() { arena.Release(id, ring.completed_epoch()); });
    }
    vertex_cache_bytes =
        vertex_cache_bytes > entry->guest_size ? vertex_cache_bytes - entry->guest_size : 0;
    dead.insert(entry);
  }
  if (!dead.empty()) {
    for (auto& [handle, entries] : vertex_cache) {
      (void)handle;
      std::erase_if(entries, [&](const std::unique_ptr<VertexCacheEntry>& entry) {
        return entry && dead.contains(entry.get());
      });
    }
  }
  return true;
}

bool TrimIndexCache() {
  static constexpr uint64_t kBudget = 4ull * 1024ull * 1024ull;
  static constexpr uint64_t kTarget = 2ull * 1024ull * 1024ull;
  if (index_cache_bytes <= kBudget) return false;
  std::vector<IndexCacheEntry*> candidates;
  for (auto& [handle, entries] : index_cache) {
    (void)handle;
    for (auto& entry : entries) {
      if (entry && entry->last_used_frame < frame_counter) candidates.push_back(entry.get());
    }
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const IndexCacheEntry* a, const IndexCacheEntry* b) {
              return a->last_used_frame < b->last_used_frame;
            });
  std::unordered_set<IndexCacheEntry*> dead;
  for (IndexCacheEntry* entry : candidates) {
    if (index_cache_bytes <= kTarget) break;
    if (entry->alloc.id) {
      const uint64_t id = entry->alloc.id;
      ring.DeferDestroy([this, id]() { arena.Release(id, ring.completed_epoch()); });
    }
    index_cache_bytes =
        index_cache_bytes > entry->guest_size ? index_cache_bytes - entry->guest_size : 0;
    dead.insert(entry);
  }
  if (!dead.empty()) {
    for (auto& [handle, entries] : index_cache) {
      (void)handle;
      std::erase_if(entries, [&](const std::unique_ptr<IndexCacheEntry>& entry) {
        return entry && dead.contains(entry.get());
      });
    }
  }
  return true;
}

void ReleaseCachedHandle(uint32_t handle) {
  if (!frame_open) return;
  auto release_entry = [this](Deko3DBufferArena::Allocation alloc) {
    if (!alloc.id) return;
    const uint64_t id = alloc.id;
    ring.DeferDestroy([this, id]() { arena.Release(id, ring.completed_epoch()); });
  };
  if (auto it = vertex_cache.find(handle); it != vertex_cache.end()) {
    for (auto& entry : it->second) {
      if (entry) {
        release_entry(entry->alloc);
        vertex_cache_bytes =
            vertex_cache_bytes > entry->guest_size ? vertex_cache_bytes - entry->guest_size : 0;
      }
    }
    vertex_cache.erase(it);
  }
  if (auto it = index_cache.find(handle); it != index_cache.end()) {
    for (auto& entry : it->second) {
      if (entry) {
        release_entry(entry->alloc);
        index_cache_bytes =
            index_cache_bytes > entry->guest_size ? index_cache_bytes - entry->guest_size : 0;
      }
    }
    index_cache.erase(it);
  }
}

// ---------------------------------------------------------------------------
// Fullscreen passes: clears, resolves, depth handoff and present.
// ---------------------------------------------------------------------------

int32_t ScaleCoordFloor(int32_t value, uint32_t logical, uint32_t physical) {
  if (!logical) return 0;
  return int32_t(std::floor(double(value) * double(physical) / double(logical)));
}
int32_t ScaleCoordCeil(int32_t value, uint32_t logical, uint32_t physical) {
  if (!logical) return 0;
  return int32_t(std::ceil(double(value) * double(physical) / double(logical)));
}

bool ScaleClearRect(int32_t left, int32_t top, int32_t right, int32_t bottom,
                    uint32_t logical_w, uint32_t logical_h, uint32_t physical_w,
                    uint32_t physical_h, int32_t& out_left, int32_t& out_top,
                    int32_t& out_right, int32_t& out_bottom) {
  if (!logical_w || !logical_h || !physical_w || !physical_h) return false;
  left = std::clamp(left, 0, int32_t(logical_w));
  top = std::clamp(top, 0, int32_t(logical_h));
  right = std::clamp(right, left, int32_t(logical_w));
  bottom = std::clamp(bottom, top, int32_t(logical_h));
  out_left = std::clamp(ScaleCoordFloor(left, logical_w, physical_w), 0, int32_t(physical_w));
  out_top = std::clamp(ScaleCoordFloor(top, logical_h, physical_h), 0, int32_t(physical_h));
  out_right = std::clamp(ScaleCoordCeil(right, logical_w, physical_w), 0, int32_t(physical_w));
  out_bottom = std::clamp(ScaleCoordCeil(bottom, logical_h, physical_h), 0, int32_t(physical_h));
  return out_right > out_left && out_bottom > out_top;
}

void ClearColorSurface(Deko3DSurface* surface, int32_t left, int32_t top, int32_t right,
                       int32_t bottom, const float color[4]) {
  if (!surface || !surface->valid) return;
  const uint32_t physical_w = surface->desc.width;
  const uint32_t physical_h = surface->desc.height;
  const uint32_t logical_w = surface->desc.logical_width ? surface->desc.logical_width : physical_w;
  const uint32_t logical_h =
      surface->desc.logical_height ? surface->desc.logical_height : physical_h;
  int32_t l = 0, t = 0, r = 0, b = 0;
  if (!ScaleClearRect(left, top, right, bottom, logical_w, logical_h, physical_w, physical_h, l, t,
                      r, b)) {
    return;
  }
  DkCmdBuf cmd = ring.cmd();
  const DkImageView* views[1] = {&surface->view};
  dkCmdBufBindRenderTargets(cmd, views, 1, nullptr);
  const bool full = l == 0 && t == 0 && uint32_t(r) == physical_w && uint32_t(b) == physical_h;
  if (full) {
    dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, color[0], color[1], color[2], color[3]);
    image_write_dirty = true;
    return;
  }
  if (!BindFsPipeline(cmd, FsKind::kClearColor, nullptr)) return;
  const DkViewport viewport{0.0f, 0.0f, float(physical_w), float(physical_h), 0.0f, 1.0f};
  dkCmdBufSetViewports(cmd, 0, &viewport, 1);
  const DkScissor scissor{uint32_t(l), uint32_t(t), uint32_t(r - l), uint32_t(b - t)};
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);
  BindDefaultDrawStates(cmd, false, false, false, false, DkCompareOp_Always, DkCompareOp_Always,
                        DkStencilOp_Keep, 0, true);
  DkColorWriteState write_state{};
  write_state.masks = SurfaceDkColorMask(surface->desc.format);
  dkCmdBufBindColorWriteState(cmd, &write_state);
  FsParamBlock params{};
  std::memcpy(params.v, color, 16);
  uint32_t ubo_size = 0;
  DkGpuAddr ubo_gpu = 0;
  if (!UploadUbo(params.v, 16, &ubo_size, &ubo_gpu)) return;
  dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 0, ubo_gpu, ubo_size);
  EnsureDescriptorBarrier(cmd);
  dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
  image_write_dirty = true;
}

void ClearDepthSurface(Deko3DSurface* surface, int32_t left, int32_t top, int32_t right,
                       int32_t bottom, bool clear_depth, bool clear_stencil, float depth,
                       uint8_t stencil) {
  if (!surface || !surface->valid || (!clear_depth && !clear_stencil)) return;
  const uint32_t physical_w = surface->desc.width;
  const uint32_t physical_h = surface->desc.height;
  const uint32_t logical_w = surface->desc.logical_width ? surface->desc.logical_width : physical_w;
  const uint32_t logical_h =
      surface->desc.logical_height ? surface->desc.logical_height : physical_h;
  int32_t l = 0, t = 0, r = 0, b = 0;
  if (!ScaleClearRect(left, top, right, bottom, logical_w, logical_h, physical_w, physical_h, l, t,
                      r, b)) {
    return;
  }
  DkCmdBuf cmd = ring.cmd();
  dkCmdBufBindRenderTargets(cmd, nullptr, 0, &surface->view);
  const bool full = l == 0 && t == 0 && uint32_t(r) == physical_w && uint32_t(b) == physical_h;
  if (full) {
    dkCmdBufClearDepthStencil(cmd, clear_depth, depth, clear_stencil ? 0xFFu : 0u, stencil);
    image_write_dirty = true;
    return;
  }
  if (!BindFsPipeline(cmd, FsKind::kClearDepth, nullptr)) return;
  const DkViewport viewport{0.0f, 0.0f, float(physical_w), float(physical_h), 0.0f, 1.0f};
  dkCmdBufSetViewports(cmd, 0, &viewport, 1);
  const DkScissor scissor{uint32_t(l), uint32_t(t), uint32_t(r - l), uint32_t(b - t)};
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);
  BindDefaultDrawStates(cmd, false, clear_depth, clear_depth, clear_stencil, DkCompareOp_Always,
                        DkCompareOp_Always, DkStencilOp_Replace, clear_stencil ? 0xFFu : 0u, true);
  dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, clear_stencil ? 0xFFu : 0u, stencil, 0xFFu);
  FsParamBlock params{};
  params.v[0] = std::bit_cast<int32_t>(depth);
  uint32_t ubo_size = 0;
  DkGpuAddr ubo_gpu = 0;
  if (!UploadUbo(params.v, 16, &ubo_size, &ubo_gpu)) return;
  dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 0, ubo_gpu, ubo_size);
  EnsureDescriptorBarrier(cmd);
  dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
  image_write_dirty = true;
}

void MakeTextureTargetView(const TextureResource& texture, uint32_t level, uint32_t slice,
                           DkImageView* out_view) {
  dkImageViewDefaults(out_view, &texture.image);
  out_view->mipLevelOffset = static_cast<uint8_t>(std::min(level, 255u));
  if (texture.type == DkImageType_Cubemap || texture.type == DkImageType_2DArray) {
    out_view->type = DkImageType_2D;
    out_view->layerOffset = static_cast<uint16_t>(slice);
    out_view->layerCount = 1;
  }
}

void HandleResolve(const ResolveCommand& command) {
  if (!BeginFrameIfNeeded() || !memory) return;
  ResolveCommand resolve = command;
  const uint32_t resolve_raw_flags = resolve.flags;
  resolve.flags = NormalizeResolveSampleFlags(resolve.flags, resolve.source.sample_type);
  const bool depth = (resolve.flags & 7u) == 4u;
  if ((resolve.flags & 7u) > 4u || !resolve.source.handle || !resolve.destination_texture) {
    resolve_failures.fetch_add(1, std::memory_order_relaxed);
    REXLOG_WARN("[gta4-deko3d] resolve rejected flags={:#x} src={:08x} dst={:08x}",
                resolve.flags, resolve.source.handle, resolve.destination_texture);
    return;
  }
  Deko3DSurface* source =
      depth ? AcquireDepthSurface(resolve.source) : AcquireColorSurface(resolve.source);
  if (!source || source->descriptor_slot == UINT32_MAX) {
    resolve_failures.fetch_add(1, std::memory_order_relaxed);
    REXLOG_WARN("[gta4-deko3d] resolve source missing handle={:08x} depth={}",
                resolve.source.handle, depth);
    return;
  }
  xenos::xe_gpu_texture_fetch_t fetch{};
  static_assert(sizeof(fetch) == sizeof(resolve.destination_fetch));
  std::memcpy(&fetch, resolve.destination_fetch, sizeof(fetch));
  TextureResource* destination = CreateResolvedTexture(resolve.destination_texture, fetch, depth);
  if (!destination || !destination->valid) {
    resolve_destination_failures.fetch_add(1, std::memory_order_relaxed);
    resolve_failures.fetch_add(1, std::memory_order_relaxed);
    REXLOG_WARN("[gta4-deko3d] resolve destination unavailable handle={:08x} depth={}",
                resolve.destination_texture, depth);
    return;
  }
  const uint32_t level = resolve.destination_level;
  if (level >= destination->mip_levels) return;
  const uint32_t slice = resolve.destination_slice_or_face;
  if (destination->cube && slice >= 6) return;
  const uint32_t src_logical_w =
      source->desc.logical_width ? source->desc.logical_width : resolve.source.width;
  const uint32_t src_logical_h =
      source->desc.logical_height ? source->desc.logical_height : resolve.source.height;
  const uint32_t src_physical_w = source->desc.width;
  const uint32_t src_physical_h = source->desc.height;
  const uint32_t dst_logical_w = std::max(1u, (destination->info.width + 1u) >> level);
  const uint32_t dst_logical_h = std::max(1u, (destination->info.height + 1u) >> level);
  const uint32_t dst_physical_w = std::max(1u, destination->width >> level);
  const uint32_t dst_physical_h = std::max(1u, destination->height >> level);
  if (!src_logical_w || !src_logical_h || !src_physical_w || !src_physical_h) return;
  const int32_t dx = resolve.destination_point_valid ? resolve.destination_point.x : 0;
  const int32_t dy = resolve.destination_point_valid ? resolve.destination_point.y : 0;
  if (dx < 0 || dy < 0 || uint32_t(dx) >= dst_logical_w || uint32_t(dy) >= dst_logical_h) return;
  ResolveRectangle requested = resolve.source_rectangle_valid
                                   ? resolve.source_rectangle
                                   : ResolveRectangle{0, 0, int32_t(src_logical_w),
                                                      int32_t(src_logical_h)};
  requested.left = std::clamp(requested.left, 0, int32_t(src_logical_w));
  requested.top = std::clamp(requested.top, 0, int32_t(src_logical_h));
  requested.right = std::clamp(requested.right, requested.left, int32_t(src_logical_w));
  requested.bottom = std::clamp(requested.bottom, requested.top, int32_t(src_logical_h));
  const uint32_t copy_w =
      std::min(uint32_t(requested.right - requested.left), dst_logical_w - uint32_t(dx));
  const uint32_t copy_h =
      std::min(uint32_t(requested.bottom - requested.top), dst_logical_h - uint32_t(dy));
  if (!copy_w || !copy_h) return;
  requested.right = requested.left + int32_t(copy_w);
  requested.bottom = requested.top + int32_t(copy_h);
  int32_t src_x = ScaleCoordFloor(requested.left, src_logical_w, src_physical_w);
  int32_t src_y = ScaleCoordFloor(requested.top, src_logical_h, src_physical_h);
  int32_t src_r = ScaleCoordCeil(requested.right, src_logical_w, src_physical_w);
  int32_t src_b = ScaleCoordCeil(requested.bottom, src_logical_h, src_physical_h);
  src_x = std::clamp(src_x, 0, int32_t(src_physical_w));
  src_y = std::clamp(src_y, 0, int32_t(src_physical_h));
  src_r = std::clamp(src_r, src_x, int32_t(src_physical_w));
  src_b = std::clamp(src_b, src_y, int32_t(src_physical_h));
  const uint32_t src_w = uint32_t(src_r - src_x);
  const uint32_t src_h = uint32_t(src_b - src_y);
  if (!src_w || !src_h) return;
  int32_t dst_left = ScaleCoordFloor(dx, dst_logical_w, dst_physical_w);
  int32_t dst_top = ScaleCoordFloor(dy, dst_logical_h, dst_physical_h);
  int32_t dst_right = ScaleCoordCeil(dx + int32_t(copy_w), dst_logical_w, dst_physical_w);
  int32_t dst_bottom = ScaleCoordCeil(dy + int32_t(copy_h), dst_logical_h, dst_physical_h);
  dst_left = std::clamp(dst_left, 0, int32_t(dst_physical_w));
  dst_top = std::clamp(dst_top, 0, int32_t(dst_physical_h));
  dst_right = std::clamp(dst_right, dst_left, int32_t(dst_physical_w));
  dst_bottom = std::clamp(dst_bottom, dst_top, int32_t(dst_physical_h));
  const uint32_t dst_w = uint32_t(dst_right - dst_left);
  const uint32_t dst_h = uint32_t(dst_bottom - dst_top);
  if (!dst_w || !dst_h) return;
  const bool full_dst = dst_left == 0 && dst_top == 0 && uint32_t(dst_right) == dst_physical_w &&
                        uint32_t(dst_bottom) == dst_physical_h;
  const uint64_t resolve_index = resolve_count.load(std::memory_order_relaxed) + 1;
  if (resolve_index <= 16 || resolve_index % 500 == 0) {
    std::fprintf(stderr,
                 "[gta4-deko3d] resolve #%llu raw=%x flags=%x depth=%d src=%08x sfmt=%08x %ux%u "
                 "st=%u s->fmt=%d dst=%08x dfmt=%d dim=%d dkfmt=%d %ux%u->phys=%ux%u lvl=%u sl=%u "
                 "rect=%d,%d,%d,%d point=%d,%d,%d copy=%ux%u init=%x\n",
                 static_cast<unsigned long long>(resolve_index), resolve_raw_flags, resolve.flags,
                 depth ? 1 : 0, resolve.source.handle, resolve.source.format, resolve.source.width,
                 resolve.source.height, resolve.source.sample_type, int32_t(source->desc.format),
                 resolve.destination_texture, int32_t(destination->info.format),
                 int32_t(destination->info.dimension), int32_t(destination->format),
                 dst_logical_w, dst_logical_h, dst_physical_w, dst_physical_h, level, slice,
                 requested.left, requested.top, requested.right, requested.bottom,
                 resolve.destination_point_valid ? 1 : 0, dx, dy, copy_w, copy_h,
                 destination->initialized_levels);
  }
  DkCmdBuf cmd = ring.cmd();
  DkImageView target_view;
  MakeTextureTargetView(*destination, level, slice, &target_view);
  const uint64_t level_bit = uint64_t(1) << (level & 63u);
  if ((destination->initialized_levels & level_bit) == 0 && !full_dst) {
    if (depth) {
      dkCmdBufBindRenderTargets(cmd, nullptr, 0, &target_view);
      dkCmdBufClearDepthStencil(cmd, true, 0.0f, 0xFFu, 0u);
    } else {
      const DkImageView* views[1] = {&target_view};
      dkCmdBufBindRenderTargets(cmd, views, 1, nullptr);
      dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, 0.0f, 0.0f, 0.0f, 0.0f);
    }
    image_write_dirty = true;
  }
  EnsureImageReadBarrier(cmd);
  EnsureDescriptorBarrier(cmd);
  if (!BindFsPipeline(cmd, depth ? FsKind::kResolveDepth : FsKind::kResolveColor, nullptr)) return;
  if (depth) {
    dkCmdBufBindRenderTargets(cmd, nullptr, 0, &target_view);
  } else {
    const DkImageView* views[1] = {&target_view};
    dkCmdBufBindRenderTargets(cmd, views, 1, nullptr);
  }
  const DkViewport viewport{0.0f, 0.0f, float(dst_physical_w), float(dst_physical_h), 0.0f, 1.0f};
  dkCmdBufSetViewports(cmd, 0, &viewport, 1);
  const DkScissor scissor{uint32_t(dst_left), uint32_t(dst_top), dst_w, dst_h};
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);
  if (depth) {
    BindDefaultDrawStates(cmd, false, true, true, false, DkCompareOp_Always, DkCompareOp_Always,
                          DkStencilOp_Keep, 0, true);
  } else {
    BindDefaultDrawStates(cmd, false, false, false, false, DkCompareOp_Always, DkCompareOp_Always,
                          DkStencilOp_Keep, 0, true);
    DkColorWriteState write_state{};
    write_state.masks = SurfaceDkColorMask(destination->format);
    dkCmdBufBindColorWriteState(cmd, &write_state);
  }
  FsParamBlock params{};
  params.v[0] = src_x;
  params.v[1] = src_y;
  params.v[2] = int32_t(src_w);
  params.v[3] = int32_t(src_h);
  params.v[4] = dst_left;
  params.v[5] = dst_top;
  params.v[6] = int32_t(dst_w);
  params.v[7] = int32_t(dst_h);
  params.v[8] = depth ? 0 : NativeResolveExponent(resolve.flags);
  params.v[9] = (src_w != dst_w || src_h != dst_h) ? 1 : 0;
  params.v[10] = (!depth && (destination->format == DkImageFormat_RGBA16_Float ||
                             destination->format == DkImageFormat_RG16_Float))
                     ? 1
                     : 0;
  uint32_t ubo_size = 0;
  DkGpuAddr ubo_gpu = 0;
  if (!UploadUbo(params.v, sizeof(params.v), &ubo_size, &ubo_gpu)) return;
  dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 0, ubo_gpu, ubo_size);
  const DkResHandle texture_handle = dkMakeTextureHandle(source->descriptor_slot, 0);
  dkCmdBufBindTextures(cmd, DkStage_Fragment, 1, &texture_handle, 1);
  dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
  destination->initialized_levels |= level_bit;
  image_write_dirty = true;
  resolve_count.fetch_add(1, std::memory_order_relaxed);

  if ((resolve.flags & 0x300u) && !resolve.parameters_valid) {
    const uint8_t* snap = memory->TranslateVirtual<const uint8_t*>(resolve.device);
    if (snap) {
      std::array<float, 4> color{};
      for (size_t i = 0; i < color.size(); ++i) {
        color[i] = std::bit_cast<float>(resolve.clear_color_bits[i]);
      }
      const float clear_depth = float(std::bit_cast<double>(resolve.clear_depth_bits));
      if (resolve.flags & 0x100u) {
        const uint32_t index = resolve.flags & 7u;
        SurfaceDescriptor descriptor =
            index < kRenderTargetCount
                ? CaptureSurfaceDescriptor(memory,
                                           GuestWord(snap, kRenderTargetOffset + index * 4u))
                : resolve.source;
        if (!descriptor.handle) descriptor = resolve.source;
        Deko3DSurface* target = AcquireColorSurface(descriptor);
        if (target) {
          const ResolveRectangle rect =
              resolve.source_rectangle_valid
                  ? resolve.source_rectangle
                  : ResolveRectangle{0, 0, int32_t(descriptor.width), int32_t(descriptor.height)};
          ClearColorSurface(target, rect.left, rect.top, rect.right, rect.bottom, color.data());
        }
      }
      if (resolve.flags & 0x200u) {
        SurfaceDescriptor descriptor =
            CaptureSurfaceDescriptor(memory, GuestWord(snap, kDepthStencilOffset));
        Deko3DSurface* target = AcquireDepthSurface(descriptor);
        if (target) {
          const ResolveRectangle rect =
              resolve.source_rectangle_valid
                  ? resolve.source_rectangle
                  : ResolveRectangle{0, 0, int32_t(descriptor.width), int32_t(descriptor.height)};
          ClearDepthSurface(target, rect.left, rect.top, rect.right, rect.bottom, true, true,
                            clear_depth, uint8_t(resolve.clear_stencil));
        }
      }
    }
  }
}

void HandleDepthHandoff(const DepthSurfaceHandoffCommand& command) {
  if (!BeginFrameIfNeeded() || !memory) return;
  if (!IsValidForwardStencilHandoffPolicy(command.stencil_policy) || !command.source_texture ||
      !command.destination.handle || command.source.handle == command.destination.handle) {
    REXLOG_WARN("[gta4-deko3d] depth handoff rejected");
    return;
  }
  Deko3DSurface* destination = AcquireDepthSurface(command.destination);
  if (!destination || destination->descriptor_slot == UINT32_MAX) return;
  uint32_t source_slot = UINT32_MAX;
  uint32_t source_w = 0, source_h = 0;
  if (auto it = textures.find(command.source_texture);
      it != textures.end() && it->second && it->second->valid) {
    source_slot = it->second->descriptor_slot;
    source_w = it->second->width;
    source_h = it->second->height;
  } else if (auto it = textures.find(command.source.handle);
             it != textures.end() && it->second && it->second->valid) {
    source_slot = it->second->descriptor_slot;
    source_w = it->second->width;
    source_h = it->second->height;
  } else {
    Deko3DSurface* source = pool.FindByGuestAddress(command.source.handle);
    if (!source) source = AcquireDepthSurface(command.source);
    if (source && source->descriptor_slot != UINT32_MAX) {
      source_slot = source->descriptor_slot;
      source_w = source->desc.width;
      source_h = source->desc.height;
    }
  }
  if (source_slot == UINT32_MAX) {
    REXLOG_WARN("[gta4-deko3d] depth handoff source unavailable tex={:08x} surf={:08x}",
                command.source_texture, command.source.handle);
    return;
  }
  if (source_w != destination->desc.width || source_h != destination->desc.height) {
    REXLOG_WARN("[gta4-deko3d] depth handoff extent mismatch src={}x{} dst={}x{}", source_w,
                source_h, destination->desc.width, destination->desc.height);
    return;
  }
  DkCmdBuf cmd = ring.cmd();
  EnsureImageReadBarrier(cmd);
  EnsureDescriptorBarrier(cmd);
  if (!BindFsPipeline(cmd, FsKind::kDepthHandoff, nullptr)) return;
  const DkImageView* depth_view = &destination->view;
  const bool rebuild = command.stencil_policy == ForwardStencilHandoffPolicy::kRebuildSceneCoverage;
  dkCmdBufBindRenderTargets(cmd, nullptr, 0, depth_view);
  if (rebuild) {
    dkCmdBufClearDepthStencil(cmd, true, 0.0f, 0xFFu, 0x80u);
    image_write_dirty = true;
  }
  const DkViewport viewport{0.0f, 0.0f, float(destination->desc.width),
                            float(destination->desc.height), 0.0f, 1.0f};
  dkCmdBufSetViewports(cmd, 0, &viewport, 1);
  const DkScissor scissor{0, 0, destination->desc.width, destination->desc.height};
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);
  BindDefaultDrawStates(cmd, false, true, true, rebuild, DkCompareOp_Always, DkCompareOp_Always,
                        rebuild ? DkStencilOp_Replace : DkStencilOp_Keep, rebuild ? 0xFFu : 0u,
                        true);
  dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, rebuild ? 0xFFu : 0u, 0xFFu, 0xFFu);
  FsParamBlock params{};
  params.v[0] = rebuild ? 1 : 0;
  uint32_t ubo_size = 0;
  DkGpuAddr ubo_gpu = 0;
  if (!UploadUbo(params.v, sizeof(params.v), &ubo_size, &ubo_gpu)) return;
  dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 0, ubo_gpu, ubo_size);
  const DkResHandle texture_handle = dkMakeTextureHandle(source_slot, 0);
  dkCmdBufBindTextures(cmd, DkStage_Fragment, 1, &texture_handle, 1);
  dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
  destination->needs_init = false;
  image_write_dirty = true;
}

void HandlePresent(const PresentCommand& command) {
  if (!BeginFrameIfNeeded()) return;
  DkCmdBuf cmd = ring.cmd();
  TextureResource* source = nullptr;
  xenos::xe_gpu_texture_fetch_t fetch{};
  static_assert(sizeof(fetch) == sizeof(command.frontbuffer_fetch));
  std::memcpy(&fetch, command.frontbuffer_fetch, sizeof(fetch));
  if (command.frontbuffer_texture && memory) {
    if (auto existing = textures.find(command.frontbuffer_texture);
        existing != textures.end() && existing->second && existing->second->valid &&
        existing->second->gpu_produced && existing->second->descriptor_slot != UINT32_MAX) {
      source = existing->second.get();
      source->last_used = ++texture_clock;
      source->last_used_frame = frame_counter;
    }
    if (!source) {
      const auto fetch_key = NativeTextureImageFetchKey(fetch);
      for (auto& [handle, candidate] : textures) {
        (void)handle;
        if (candidate && candidate->valid && candidate->gpu_produced &&
            candidate->descriptor_slot != UINT32_MAX && candidate->image_key == fetch_key) {
          source = candidate.get();
          source->last_used = ++texture_clock;
          source->last_used_frame = frame_counter;
          break;
        }
      }
    }
  }
  bool presented = false;
  if (presenter && source && source->valid && command.width && command.height) {
    const uint32_t out_w = command.width;
    const uint32_t out_h = command.height;
    const uint32_t display_w = command.display_width ? command.display_width : command.width;
    const uint32_t display_h = command.display_height ? command.display_height : command.height;
    ui::GuestOutputProvenance provenance{};
    provenance.selected_generation = source->gpu_produced ? 1 : 0;
    provenance.submitted_frame = command.submitted_frame;
    provenance.selected_texture = command.frontbuffer_texture;
    provenance.guest_caller = command.diagnostic_guest_caller;
    provenance.title_present_id = command.diagnostic_present_id;
    presented = presenter->RefreshGuestOutput(
        out_w, out_h, display_w, display_h,
        [&](ui::Presenter::GuestOutputRefreshContext& context) -> bool {
          auto& dk_ctx =
              static_cast<ui::deko3d::Deko3DGuestOutputRefreshContext&>(context);
          DkCmdBuf present_cmd = ring.cmd();
          DkImageView dst_view;
          dkImageViewDefaults(&dst_view, &dk_ctx.dk_image());
          const uint32_t dst_w = dk_ctx.width();
          const uint32_t dst_h = dk_ctx.height();
          if (!dst_w || !dst_h) return false;
          EnsureImageReadBarrier(present_cmd);
          EnsureDescriptorBarrier(present_cmd);
          if (!BindFsPipeline(present_cmd, FsKind::kPresent, nullptr)) return false;
          const DkImageView* views[1] = {&dst_view};
          dkCmdBufBindRenderTargets(present_cmd, views, 1, nullptr);
          const DkViewport viewport{0.0f, 0.0f, float(dst_w), float(dst_h), 0.0f, 1.0f};
          dkCmdBufSetViewports(present_cmd, 0, &viewport, 1);
          const DkScissor scissor{0, 0, dst_w, dst_h};
          dkCmdBufSetScissors(present_cmd, 0, &scissor, 1);
          BindDefaultDrawStates(present_cmd, false, false, false, false, DkCompareOp_Always,
                                DkCompareOp_Always, DkStencilOp_Keep, 0, true);
          DkColorWriteState write_state{};
          write_state.masks = DkColorMask_RGBA;
          dkCmdBufBindColorWriteState(present_cmd, &write_state);
          FsParamBlock params{};
          params.v[0] = int32_t(source->width);
          params.v[1] = int32_t(source->height);
          params.v[2] = int32_t(dst_w);
          params.v[3] = int32_t(dst_h);
          // Map the source texture to the destination extent through texel or
          // normalized fetches depending on whether the sizes differ.
          params.v[4] = (source->width != dst_w || source->height != dst_h) ? 1 : 0;
          uint32_t ubo_size = 0;
          DkGpuAddr ubo_gpu = 0;
          if (!UploadUbo(params.v, sizeof(params.v), &ubo_size, &ubo_gpu)) return false;
          dkCmdBufBindUniformBuffer(present_cmd, DkStage_Fragment, 0, ubo_gpu, ubo_size);
          const DkResHandle texture_handle = dkMakeTextureHandle(source->descriptor_slot, 0);
          dkCmdBufBindTextures(present_cmd, DkStage_Fragment, 1, &texture_handle, 1);
          dkCmdBufDraw(present_cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
          image_write_dirty = true;
          return true;
        },
        provenance);
  }
  if (!presented && presenter && command.width && command.height) {
    present_failures.fetch_add(1, std::memory_order_relaxed);
    if (!logged_present_fail) {
      logged_present_fail = true;
      REXLOG_WARN("[gta4-deko3d] present refresh failed frontbuffer={:08x} source={} {}x{}",
                  command.frontbuffer_texture, source != nullptr, command.width, command.height);
    }
  }
  dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
  ring.SubmitFrame();
  frame_open = false;
  arena.TrimFreeBlocks(ring.completed_epoch());
  const uint64_t presented_count = present_count.fetch_add(1, std::memory_order_relaxed) + 1;
  if (presented_count <= 4 || !(presented_count % 300)) {
    REXLOG_INFO("[gta4-deko3d] present #{} frame={} frontbuffer={:08x} {}x{} source={} presented={} draws={}/{} resolves={}",
                presented_count, command.submitted_frame, command.frontbuffer_texture,
                command.width, command.height, source != nullptr, presented,
                draw_recorded.load(std::memory_order_relaxed),
                draw_attempts.load(std::memory_order_relaxed),
                resolve_count.load(std::memory_order_relaxed));
    std::fprintf(stderr,
                 "[gta4-deko3d] present #%llu frame=%u fb=%08x %ux%u src=%d presented=%d draws=%llu/%llu resolves=%llu\n",
                 static_cast<unsigned long long>(presented_count), command.submitted_frame,
                 command.frontbuffer_texture, command.width, command.height,
                 source != nullptr ? 1 : 0, presented ? 1 : 0,
                 static_cast<unsigned long long>(draw_recorded.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(draw_attempts.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(resolve_count.load(std::memory_order_relaxed)));
    DebugPresentProbe(presented_count, source, command);
  }
  debug_frame_draw_counts.clear();
  if (memory && command.device &&
      uint64_t(command.device) + kCompletedFrameOffset + 4 <= 0x100000000ull) {
    if (uint8_t* dst = memory->TranslateVirtual<uint8_t*>(command.device + kCompletedFrameOffset)) {
      uint32_t current_stored = 0;
      std::memcpy(&current_stored, dst, sizeof(current_stored));
      const uint32_t current = __builtin_bswap32(current_stored);
      if (int32_t(command.submitted_frame - current) > 0 || current == 0) {
        const uint32_t completed = __builtin_bswap32(command.submitted_frame);
        std::memcpy(dst, &completed, sizeof(completed));
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Draw path.
// ---------------------------------------------------------------------------

bool PrepareAndBindStageUbos(DkCmdBuf cmd, DkStage dk_stage, const Deko3DStageShaderMeta& meta,
                             const uint8_t* snap, const SharedConstants& shared,
                             const std::array<BoundTexture, 26>& bound_textures) {
  std::vector<uint8_t> converted;
  for (uint32_t bank = 0; bank < 3; ++bank) {
    if ((meta.ubo_bank_mask & (1u << bank)) == 0) continue;
    uint32_t size = 0;
    const uint8_t* data = nullptr;
    if (bank < 2) {
      const uint32_t offset = bank == 0 ? kVertexConstantsOffset : kPixelConstantsOffset;
      const uint32_t maximum = bank == 0 ? kVertexConstantsSize : kPixelConstantsSize;
      size = std::min(maximum, std::max(16u, AlignUp32(meta.bank_used_bytes[bank], 16)));
      if (!size) return false;
      converted.assign(size, 0);
      for (uint32_t i = 0; i + 4 <= size; i += 4) {
        const uint32_t value = GuestWord(snap, offset + i);
        std::memcpy(converted.data() + i, &value, sizeof(value));
      }
      data = converted.data();
    } else {
      size = std::min<uint32_t>(sizeof(SharedConstants),
                                std::max(16u, AlignUp32(meta.bank_used_bytes[2], 16)));
      if (!size) return false;
      data = reinterpret_cast<const uint8_t*>(&shared);
    }
    uint32_t ubo_size = 0;
    DkGpuAddr ubo_gpu = 0;
    if (!UploadUbo(data, size, &ubo_size, &ubo_gpu)) return false;
    dkCmdBufBindUniformBuffer(cmd, dk_stage, bank, ubo_gpu, ubo_size);
  }
  if (meta.ubo_bank_mask & (1u << 3)) {
    const uint32_t count_2d = meta.tex_2d_count;
    const uint32_t total = meta.tex_unit_count;
    const uint32_t size = std::max(16u, AlignUp32(total * 2u * 16u, 16));
    std::vector<uint32_t> data(size / 4u, 0u);
    for (uint32_t i = 0; i < total; ++i) {
      data[i * 4u + 0] = 1u;
      data[i * 4u + 1] = 1u;
      data[i * 4u + 2] = 1u;
      data[i * 4u + 3] = 1u;
    }
    for (uint32_t stage = 0; stage < kTextureStageCount; ++stage) {
      if (!bound_textures[stage].valid) continue;
      const uint8_t slot_2d = meta.stage_tex_2d[stage];
      if (slot_2d != 0xFF && slot_2d < total) {
        data[slot_2d * 4u + 0] = bound_textures[stage].width;
        data[slot_2d * 4u + 1] = bound_textures[stage].height;
        data[(total + slot_2d) * 4u + 0] = bound_textures[stage].swizzle;
      }
      const uint8_t slot_cube = meta.stage_tex_cube[stage];
      if (slot_cube != 0xFF && slot_cube >= count_2d && slot_cube < total) {
        data[slot_cube * 4u + 0] = bound_textures[stage].width;
        data[slot_cube * 4u + 1] = bound_textures[stage].height;
        data[(total + slot_cube) * 4u + 0] = bound_textures[stage].swizzle;
      }
    }
    uint32_t ubo_size = 0;
    DkGpuAddr ubo_gpu = 0;
    if (!UploadUbo(data.data(), size, &ubo_size, &ubo_gpu)) return false;
    dkCmdBufBindUniformBuffer(cmd, dk_stage, 3, ubo_gpu, ubo_size);
  }
  return true;
}

void BindStageTextures(DkCmdBuf cmd, DkStage dk_stage, const Deko3DStageShaderMeta& meta,
                       const std::array<BoundTexture, 26>& bound_textures) {
  for (uint32_t stage = 0; stage < kTextureStageCount; ++stage) {
    const BoundTexture& texture = bound_textures[stage];
    if (!texture.valid || texture.image_slot == UINT32_MAX) continue;
    const uint8_t slot_2d = meta.stage_tex_2d[stage];
    if (slot_2d != 0xFF) {
      const DkResHandle handle = dkMakeTextureHandle(texture.image_slot, texture.sampler_slot);
      dkCmdBufBindTextures(cmd, dk_stage, slot_2d, &handle, 1);
    }
    const uint8_t slot_cube = meta.stage_tex_cube[stage];
    if (slot_cube != 0xFF) {
      const DkResHandle handle = dkMakeTextureHandle(texture.image_slot, texture.sampler_slot);
      dkCmdBufBindTextures(cmd, dk_stage, slot_cube, &handle, 1);
    }
  }
}

struct DrawRequest {
  uint32_t device = 0;
  uint32_t primitive_type = 0;
  bool indexed = false;
  bool up = false;
  uint32_t start = 0;
  uint32_t count = 0;
  int32_t base_vertex = 0;
  bool primitive_restart = false;
  uint32_t restart_index = 0;
  uint32_t up_stride = 0;
  uint32_t up_address = 0;
  uint32_t up_size = 0;
};

void ExecuteDraw(const DrawRequest& request,
                 const std::array<uint8_t, kGuestDeviceSize>& snapshot) {
  draw_attempts.fetch_add(1, std::memory_order_relaxed);
  const uint64_t debug_attempt_index = draw_attempts.load(std::memory_order_relaxed);
  const bool debug_draw_log =
      debug_attempt_index <= 3 || debug_attempt_index % 100000 == 1;
  const uint8_t* snap = snapshot.data();
  auto device_it = devices.find(request.device);
  if (device_it == devices.end()) {
    SkipDraw(2);
    return;
  }
  const DeviceState& state = device_it->second;
  const auto vs_it = vertex_shader_hashes.find(state.vertex_shader);
  if (vs_it == vertex_shader_hashes.end()) {
    SkipDraw(3);
    return;
  }
  uint64_t ps_hash = 0;
  if (state.pixel_shader) {
    const auto ps_it = pixel_shader_hashes.find(state.pixel_shader);
    if (ps_it == pixel_shader_hashes.end()) {
      SkipDraw(4);
      return;
    }
    ps_hash = ps_it->second;
  }
  const uint64_t vs_hash = vs_it->second;
  const uint64_t declaration_key = (uint64_t(request.device) << 32) | state.vertex_declaration;
  auto declaration_it = declarations.find(declaration_key);
  if (declaration_it == declarations.end()) {
    SkipDraw(5);
    return;
  }
  const VertexDeclaration& declaration = declaration_it->second;
  const FixedFunctionState fixed =
      DecodeFixedState(std::span<const uint8_t>(snap, snapshot.size()));
  EnsureBackendInitialized();
  if (!backend) {
    SkipDraw(6);
    return;
  }
  DkCmdBuf cmd = ring.cmd();
  uint32_t specialization = 0;
  if (fixed.alpha_test_enable && fixed.alpha_function != 7u) {
    specialization = kSpecAlphaTestEnable | ((fixed.alpha_function & 7u) << kSpecAlphaTestFunctionShift);
  }
  EnsureBackendShaderBarrier(cmd);
  Deko3DBoundShaderInfo shader_info{};
  if (!backend->BindShadersAndState(cmd, vs_hash, ps_hash, specialization, &shader_info)) {
    if (!logged_shader_wait) {
      logged_shader_wait = true;
      REXLOG_INFO("[gta4-deko3d] waiting for shader pipeline vs={:016x} ps={:016x}",
                  vs_hash, ps_hash);
    }
    SkipDraw(7);
    return;
  }
  if (shader_info.code_epoch != bound_backend_code_epoch) {
    dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Shader);
    bound_backend_code_epoch = shader_info.code_epoch;
  }
  const Deko3DStageShaderMeta& vs_meta = shader_info.vertex;
  const Deko3DStageShaderMeta& fs_meta = shader_info.fragment;

  // Capture draw targets from the guest device snapshot.
  std::array<SurfaceDescriptor, kRenderTargetCount> color_desc{};
  uint32_t format_component_masks = 0;
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    color_desc[i] = CaptureSurfaceDescriptor(
        memory, GuestWord(snap, kRenderTargetOffset + i * sizeof(uint32_t)));
    format_component_masks |= SurfaceFormatComponentMask(color_desc[i].format, false) << (i * 4u);
  }
  const SurfaceDescriptor depth_desc =
      CaptureSurfaceDescriptor(memory, GuestWord(snap, kDepthStencilOffset));
  const uint32_t normalized_mask = NormalizeNativeColorWriteMask(
      fixed.color_write_mask, fs_meta.color_output_mask, format_component_masks);
  uint32_t active_color_mask = 0;
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if ((normalized_mask >> (i * 4u)) & 0xFu) active_color_mask |= 1u << i;
    if (color_desc[i].handle && color_desc[i].width && color_desc[i].height) {
      if (color_desc[i].format != core::kD3dFmtA8R8G8B8 &&
          color_desc[i].format != core::kD3dFmtA16B16G16R16F2 &&
          color_desc[i].format != core::kD3dFmtR32F &&
          color_desc[i].format != core::kD3dFmtG16R16F &&
          color_desc[i].format != core::kD3dFmtG16R16F2) {
        active_color_mask &= ~(1u << i);
      }
    } else {
      active_color_mask &= ~(1u << i);
    }
  }
  if ((active_color_mask & 1u) == 0 && fixed.color_write_mask) {
    // Only target 0 may fall back to the title presenter; keep other gaps inactive.
  }
  std::array<Deko3DSurface*, kRenderTargetCount> color_surfaces{};
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if ((active_color_mask & (1u << i)) == 0) continue;
    color_surfaces[i] = AcquireColorSurface(color_desc[i]);
    if (!color_surfaces[i] || color_surfaces[i]->descriptor_slot == UINT32_MAX) {
      active_color_mask &= ~(1u << i);
      color_surfaces[i] = nullptr;
    }
  }
  bool active_depth = (fixed.depth_enable || fixed.stencil_enable) && depth_desc.handle &&
                      depth_desc.width && depth_desc.height;
  Deko3DSurface* depth_surface = nullptr;
  if (active_depth) {
    depth_surface = AcquireDepthSurface(depth_desc);
    if (!depth_surface || depth_surface->descriptor_slot == UINT32_MAX) {
      active_depth = false;
      depth_surface = nullptr;
    }
  }
  if (!active_color_mask && !active_depth) {
    if (!logged_no_target) {
      logged_no_target = true;
      REXLOG_INFO("[gta4-deko3d] draw skipped: no active render target vs={:016x} ps={:016x}",
                  vs_hash, ps_hash);
    }
    SkipDraw(8);
    return;
  }
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if ((active_color_mask & (1u << i)) && color_surfaces[i]) {
      debug_last_rt_handle = color_desc[i].handle;
      debug_last_rt_format = color_desc[i].format;
      break;
    }
  }
  if (active_color_mask == 7u && color_surfaces[0]) {
    debug_last_mrt_handle = color_desc[0].handle;
    debug_last_mrt_format = color_desc[0].format;
  }
  Deko3DSurface* reference = nullptr;
  for (uint32_t i = 0; i < kRenderTargetCount && !reference; ++i) {
    if ((active_color_mask & (1u << i)) && color_surfaces[i]) reference = color_surfaces[i];
  }
  if (!reference && active_depth) reference = depth_surface;
  if (!reference) {
    SkipDraw(9);
    return;
  }
  const uint32_t physical_w = reference->desc.width;
  const uint32_t physical_h = reference->desc.height;
  const uint32_t logical_w =
      reference->desc.logical_width ? reference->desc.logical_width : physical_w;
  const uint32_t logical_h =
      reference->desc.logical_height ? reference->desc.logical_height : physical_h;
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    Deko3DSurface* surface = color_surfaces[i];
    if ((active_color_mask & (1u << i)) && surface &&
        (surface->desc.width != physical_w || surface->desc.height != physical_h)) {
      REXLOG_WARN("[gta4-deko3d] draw size mismatch rt{}={}x{} expected={}x{}", i,
                  surface->desc.width, surface->desc.height, physical_w, physical_h);
      SkipDraw(10);
      return;
    }
  }
  if (active_depth &&
      (depth_surface->desc.width != physical_w || depth_surface->desc.height != physical_h)) {
    SkipDraw(11);
    return;
  }
  const NativeCullRasterState cull = DecodeNativeCullRasterState(fixed.cull_mode);
  if (!cull.valid() || !fixed.depth_bias_representable) {
    SkipDraw(12);
    return;
  }
  std::array<float, 6> requested_viewport{};
  for (size_t i = 0; i < requested_viewport.size(); ++i) {
    requested_viewport[i] = std::bit_cast<float>(fixed.viewport_bits[i]);
    if (!std::isfinite(requested_viewport[i])) {
      SkipDraw(13);
      return;
    }
  }
  if (requested_viewport[2] <= 0.0f || requested_viewport[3] <= 0.0f) {
    SkipDraw(14);
    return;
  }
  const float scale_x = float(physical_w) / float(logical_w);
  const float scale_y = float(physical_h) / float(logical_h);
  const DkViewport viewport{requested_viewport[0] * scale_x, requested_viewport[1] * scale_y,
                            requested_viewport[2] * scale_x, requested_viewport[3] * scale_y,
                            std::clamp(requested_viewport[4], 0.0f, 1.0f),
                            std::clamp(requested_viewport[5], 0.0f, 1.0f)};
  const int32_t logical_left = std::clamp(fixed.scissor[0], 0, int32_t(logical_w));
  const int32_t logical_top = std::clamp(fixed.scissor[1], 0, int32_t(logical_h));
  const int32_t logical_right =
      std::clamp(fixed.scissor[2], logical_left, int32_t(logical_w));
  const int32_t logical_bottom = std::clamp(fixed.scissor[3], logical_top, int32_t(logical_h));
  const int32_t scissor_left =
      std::clamp(ScaleCoordFloor(logical_left, logical_w, physical_w), 0, int32_t(physical_w));
  const int32_t scissor_top =
      std::clamp(ScaleCoordFloor(logical_top, logical_h, physical_h), 0, int32_t(physical_h));
  const int32_t scissor_right = std::clamp(ScaleCoordCeil(logical_right, logical_w, physical_w),
                                           scissor_left, int32_t(physical_w));
  const int32_t scissor_bottom = std::clamp(ScaleCoordCeil(logical_bottom, logical_h, physical_h),
                                            scissor_top, int32_t(physical_h));
  if (scissor_right <= scissor_left || scissor_bottom <= scissor_top) {
    SkipDraw(15);
    return;
  }
  const DkScissor scissor{uint32_t(scissor_left), uint32_t(scissor_top),
                          uint32_t(scissor_right - scissor_left),
                          uint32_t(scissor_bottom - scissor_top)};
  const NativeSampleMaskSelection sample_mask = SelectNativeSampleMask(fixed.sample_mask, 1);
  if (sample_mask.representable && sample_mask.host_mask == 0) {
    SkipDraw(16);
    return;
  }

  // Fetch descriptors from the device snapshot.
  std::array<xenos::xe_gpu_texture_fetch_t, kTextureStageCount> fetches{};
  for (uint32_t stage = 0; stage < kTextureStageCount; ++stage) {
    const size_t offset = kTextureFetchBase + stage * kTextureFetchSize;
    auto& fetch = fetches[stage];
    fetch.dword_0 = GuestWord(snap, offset + 0);
    fetch.dword_1 = GuestWord(snap, offset + 4);
    fetch.dword_2 = GuestWord(snap, offset + 8);
    fetch.dword_3 = GuestWord(snap, offset + 12);
    fetch.dword_4 = GuestWord(snap, offset + 16);
    fetch.dword_5 = GuestWord(snap, offset + 20);
  }

  // Vertex attributes and cached buffers.
  std::array<DkVtxAttribState, 32> attributes{};
  for (auto& attribute : attributes) {
    std::memset(&attribute, 0, sizeof(attribute));
    attribute.isFixed = 1;
    attribute.size = DkVtxAttribSize_1x32;
    attribute.type = DkVtxAttribType_Float;
  }
  std::array<bool, 16> required_streams{};
  bool vertex_layout_ok = true;
  for (const auto& input : vs_meta.vertex_inputs) {
    if (input.location >= 32) {
      vertex_layout_ok = false;
      break;
    }
    const VertexElement* matching = nullptr;
    for (const VertexElement& element : declaration.elements) {
      if (core::ConvertVertexUsageToLocation(element.usage, element.usage_index) ==
          input.location) {
        matching = &element;
        break;
      }
    }
    if (!matching) continue;
    if (request.up && matching->stream != 0) {
      vertex_layout_ok = false;
      break;
    }
    if (matching->stream >= 16) continue;
    if (matching->offset >= 16384u) {
      vertex_layout_ok = false;
      break;
    }
    DkVtxAttribSize attrib_size = DkVtxAttribSize_1x32;
    DkVtxAttribType attrib_type = DkVtxAttribType_Float;
    bool bgra = false;
    if (!GetVertexElementDkFormat(matching->type, input.numeric_type, attrib_size, attrib_type,
                                  bgra)) {
      vertex_layout_ok = false;
      break;
    }
    DkVtxAttribState& attribute = attributes[input.location];
    std::memset(&attribute, 0, sizeof(attribute));
    attribute.isFixed = 0;
    attribute.bufferId = matching->stream;
    attribute.offset = matching->offset;
    attribute.size = attrib_size;
    attribute.type = attrib_type;
    attribute.isBgra = bgra ? 1 : 0;
    required_streams[matching->stream] = true;
  }
  if (!vertex_layout_ok) {
    if (!logged_stream_fail) {
      logged_stream_fail = true;
      REXLOG_INFO("[gta4-deko3d] draw skipped: vertex layout unsupported vs={:016x}", vs_hash);
    }
    SkipDraw(17);
    return;
  }

  std::array<DkBufExtents, 16> buffer_extents{};
  std::array<DkVtxBufferState, 16> buffer_states{};
  for (auto& extent : buffer_extents) extent = {0, 0};
  for (auto& state : buffer_states) state = {0, 0};
  uint32_t rectangle_list_count = 0;
  uint32_t up_quad_index_count = 0;
  uint64_t up_quad_index_gpu = 0;
  std::string debug_up_hex;

  if (request.up) {
    if (!memory || !request.up_stride || !request.up_size ||
        request.up_size > kMaxPrimitiveUpBytes ||
        uint64_t(request.count) * request.up_stride > request.up_size) {
      SkipDraw(18);
      return;
    }
    const uint8_t* vertex_data =
        memory->TranslateVirtual<const uint8_t*>(request.up_address);
    if (!vertex_data) {
      SkipDraw(19);
      return;
    }
    if (debug_draw_log) {
      char hx[140];
      int hp = 0;
      const uint32_t up_show = std::min<uint32_t>(48, std::min<uint32_t>(request.up_size, sizeof(hx) / 2));
      for (uint32_t bi = 0; bi < up_show && hp + 2 < int(sizeof(hx)); ++bi) {
        hp += std::snprintf(hx + hp, sizeof(hx) - hp, "%02x", vertex_data[bi]);
      }
      debug_up_hex = std::string(" upstride=") + std::to_string(request.up_stride) + " upsize=" +
                     std::to_string(request.up_size) + " upraw=" + hx;
    }
    std::vector<uint8_t> converted(request.up_size);
    ConvertVertexPayloadForDeko(converted.data(), vertex_data, converted.size(), declaration,
                                vs_meta, 0, 0, request.up_stride);
    if (request.primitive_type == 8) {
      if (request.count % 3 != 0) {
        SkipDraw(20);
        return;
      }
      const uint32_t rectangle_count = request.count / 3;
      const uint64_t expanded_size64 = uint64_t(rectangle_count) * 6ull * request.up_stride;
      if (!expanded_size64 || expanded_size64 > kMaxPrimitiveUpBytes) {
        SkipDraw(21);
        return;
      }
      const uint32_t expanded_size = uint32_t(expanded_size64);
      std::vector<uint8_t> expanded(expanded_size);
      const VertexElement* position_element = nullptr;
      for (const VertexElement& element : declaration.elements) {
        if (element.stream == 0 &&
            core::ConvertVertexUsageToLocation(element.usage, element.usage_index) == 0 &&
            GetFloat32VertexElementComponentCount(element.type) >= 2 &&
            element.offset + sizeof(float) * 2 <= request.up_stride) {
          position_element = &element;
          break;
        }
      }
      for (uint32_t rectangle = 0; rectangle < rectangle_count; ++rectangle) {
        std::array<const uint8_t*, 3> vertices = {
            converted.data() + size_t(rectangle * 3) * request.up_stride,
            converted.data() + size_t(rectangle * 3 + 1) * request.up_stride,
            converted.data() + size_t(rectangle * 3 + 2) * request.up_stride,
        };
        uint32_t first_corner = 0;
        if (position_element) {
          std::array<std::array<float, 2>, 3> positions{};
          for (uint32_t v = 0; v < 3; ++v) {
            std::memcpy(&positions[v][0], vertices[v] + position_element->offset, sizeof(float));
            std::memcpy(&positions[v][1], vertices[v] + position_element->offset + sizeof(float),
                        sizeof(float));
          }
          float longest_opposite_edge = -1.0f;
          for (uint32_t candidate = 0; candidate < 3; ++candidate) {
            const uint32_t edge_begin = (candidate + 1) % 3;
            const uint32_t edge_end = (candidate + 2) % 3;
            const float dx = positions[edge_end][0] - positions[edge_begin][0];
            const float dy = positions[edge_end][1] - positions[edge_begin][1];
            const float edge_length = dx * dx + dy * dy;
            if (edge_length > longest_opposite_edge) {
              longest_opposite_edge = edge_length;
              first_corner = candidate;
            }
          }
        }
        const uint8_t* corner_0 = vertices[first_corner];
        const uint8_t* corner_1 = vertices[(first_corner + 1) % 3];
        const uint8_t* corner_2 = vertices[(first_corner + 2) % 3];
        uint8_t* output = expanded.data() + size_t(rectangle * 6) * request.up_stride;
        const std::array<const uint8_t*, 6> corners = {corner_0, corner_1, corner_2,
                                                       corner_2, corner_1, corner_2};
        for (size_t vertex = 0; vertex < corners.size(); ++vertex) {
          std::memcpy(output + vertex * request.up_stride, corners[vertex], request.up_stride);
        }
        uint8_t* synthetic = output + size_t(request.up_stride) * 5;
        for (const VertexElement& element : declaration.elements) {
          if (element.stream != 0) continue;
          const uint32_t components = GetFloat32VertexElementComponentCount(element.type);
          if (!components ||
              element.offset + components * sizeof(float) > request.up_stride) {
            continue;
          }
          for (uint32_t component = 0; component < components; ++component) {
            const size_t component_offset =
                element.offset + size_t(component) * sizeof(float);
            float v0 = 0, v1 = 0, v2 = 0;
            std::memcpy(&v0, corner_0 + component_offset, sizeof(v0));
            std::memcpy(&v1, corner_1 + component_offset, sizeof(v1));
            std::memcpy(&v2, corner_2 + component_offset, sizeof(v2));
            const float synthetic_value = v1 - v0 + v2;
            std::memcpy(synthetic + component_offset, &synthetic_value, sizeof(synthetic_value));
          }
        }
      }
      auto slice = ring.AllocateScratch(expanded_size, 256);
      if (!slice) {
        SkipDraw(22);
        return;
      }
      std::memcpy(slice.cpu, expanded.data(), expanded_size);
      buffer_extents[0] = {slice.gpu, expanded_size};
      buffer_states[0].stride = request.up_stride;
      rectangle_list_count = rectangle_count;
    } else {
      auto slice = ring.AllocateScratch(request.up_size, 256);
      if (!slice) {
        SkipDraw(23);
        return;
      }
      std::memcpy(slice.cpu, converted.data(), request.up_size);
      buffer_extents[0] = {slice.gpu, request.up_size};
      buffer_states[0].stride = request.up_stride;
      if (request.primitive_type == 13) {
        if (request.count % 4 != 0) {
          SkipDraw(24);
          return;
        }
        up_quad_index_count = (request.count / 4) * 6;
        if (!up_quad_index_count) return;
        const uint32_t bytes = up_quad_index_count * sizeof(uint32_t);
        auto index_slice = ring.AllocateScratch(bytes, 256);
        if (!index_slice) {
          SkipDraw(25);
          return;
        }
        auto* index_out = static_cast<uint32_t*>(index_slice.cpu);
        for (uint32_t quad = 0; quad < request.count / 4; ++quad) {
          const uint32_t vertex = quad * 4;
          *index_out++ = vertex;
          *index_out++ = vertex + 1;
          *index_out++ = vertex + 2;
          *index_out++ = vertex;
          *index_out++ = vertex + 2;
          *index_out++ = vertex + 3;
        }
        up_quad_index_gpu = index_slice.gpu;
      }
    }
  } else {
    for (uint32_t stream = 0; stream < 16; ++stream) {
      if (!required_streams[stream]) continue;
      const VertexStreamState& stream_state = state.streams[stream];
      if (!stream_state.buffer || !stream_state.stride ||
          stream_state.offset >= 0xFFFFFFFFu) {
        if (!logged_stream_fail) {
          logged_stream_fail = true;
          REXLOG_INFO("[gta4-deko3d] draw skipped: stream {} invalid buffer={:08x} stride={}",
                      stream, stream_state.buffer, stream_state.stride);
        }
        SkipDraw(26);
        return;
      }
      const CapturedBuffer buffer = CaptureBuffer(stream_state.buffer);
      if (!buffer.guest_address || !buffer.guest_size ||
          stream_state.offset >= buffer.guest_size) {
        SkipDraw(27);
        return;
      }
      if (!request.indexed) {
        const uint64_t required_end =
            uint64_t(stream_state.offset) +
            (uint64_t(request.start) + uint64_t(request.count)) * uint64_t(stream_state.stride);
        if (required_end > buffer.guest_size) {
          SkipDraw(28);
          return;
        }
      }
      Deko3DBufferArena::Allocation allocation{};
      if (!GetOrCreateVertexBuffer(stream_state.buffer, buffer, declaration, declaration_key,
                                   vs_hash, vs_meta, stream, stream_state.offset,
                                   stream_state.stride, &allocation)) {
        SkipDraw(29);
        return;
      }
      if (allocation.size <= stream_state.offset) {
        SkipDraw(30);
        return;
      }
      buffer_extents[stream] = {allocation.gpu_addr + stream_state.offset,
                                uint32_t(allocation.size - stream_state.offset)};
      buffer_states[stream].stride = stream_state.stride;
    }
  }

  // Index buffer preparation.
  bool indexed_draw = false;
  DkPrimitive primitive = ToDkPrimitiveForDirect(request.primitive_type);
  DkIdxFormat index_format = DkIdxFormat_Uint16;
  uint64_t index_buffer_gpu = 0;
  uint32_t first_index = 0;
  uint32_t index_count = 0;
  int32_t vertex_offset = request.base_vertex;
  bool primitive_restart = false;
  uint32_t primitive_restart_index = 0;
  bool direct_quad_list = false;
  uint32_t direct_quad_index_count = 0;
  uint64_t direct_quad_index_gpu = 0;
  if (request.indexed) {
    if (!state.index_buffer) {
      SkipDraw(31);
      return;
    }
    const CapturedBuffer buffer = CaptureBuffer(state.index_buffer);
    if (!buffer.guest_address || !buffer.guest_size) {
      SkipDraw(32);
      return;
    }
    const bool index32 = (buffer.flags & kIndex32Flag) != 0;
    const uint64_t element_size = index32 ? sizeof(uint32_t) : sizeof(uint16_t);
    const uint64_t required_bytes =
        (uint64_t(request.start) + request.count) * element_size;
    if (!request.count || required_bytes > buffer.guest_size) {
      SkipDraw(33);
      return;
    }
    Deko3DBufferArena::Allocation index_alloc{};
    if (!GetOrCreateIndexBuffer(state.index_buffer, buffer, index32, &index_alloc)) {
      SkipDraw(34);
      return;
    }
    if (request.primitive_type == 13) {
      if (request.count % 4 != 0) {
        SkipDraw(35);
        return;
      }
      const uint32_t expanded_count = (request.count / 4) * 6;
      const uint32_t bytes = expanded_count * sizeof(uint32_t);
      auto slice = ring.AllocateScratch(bytes, 256);
      if (!slice) {
        SkipDraw(36);
        return;
      }
      const uint8_t* source = static_cast<const uint8_t*>(index_alloc.cpu_ptr) +
                              size_t(request.start) * element_size;
      auto read_index = [&](uint32_t i) -> uint32_t {
        if (index32) {
          uint32_t v = 0;
          std::memcpy(&v, source + size_t(i) * 4, 4);
          return v;
        }
        uint16_t v = 0;
        std::memcpy(&v, source + size_t(i) * 2, 2);
        return v;
      };
      auto* out = static_cast<uint32_t*>(slice.cpu);
      for (uint32_t quad = 0; quad < request.count / 4; ++quad) {
        const uint32_t a = read_index(quad * 4);
        const uint32_t b = read_index(quad * 4 + 1);
        const uint32_t c = read_index(quad * 4 + 2);
        const uint32_t d = read_index(quad * 4 + 3);
        *out++ = a;
        *out++ = b;
        *out++ = c;
        *out++ = a;
        *out++ = c;
        *out++ = d;
      }
      indexed_draw = true;
      primitive = DkPrimitive_Triangles;
      index_format = DkIdxFormat_Uint32;
      index_buffer_gpu = slice.gpu;
      first_index = 0;
      index_count = expanded_count;
      vertex_offset = request.base_vertex;
    } else {
      indexed_draw = true;
      index_format = index32 ? DkIdxFormat_Uint32 : DkIdxFormat_Uint16;
      index_buffer_gpu = index_alloc.gpu_addr;
      first_index = request.start;
      index_count = request.count;
      vertex_offset = request.base_vertex;
      if (request.primitive_restart &&
          (primitive == DkPrimitive_LineStrip || primitive == DkPrimitive_TriangleStrip) &&
          (index32 || request.restart_index <= 0xFFFFu)) {
        primitive_restart = true;
        primitive_restart_index =
            index32 ? request.restart_index : (request.restart_index & 0xFFFFu);
      }
    }
  } else if (!request.up) {
    if (!request.count) {
      SkipDraw(37);
      return;
    }
    if (request.primitive_type == 13) {
      if (request.count % 4 != 0) {
        SkipDraw(38);
        return;
      }
      const uint32_t expanded_count = (request.count / 4) * 6;
      const uint32_t bytes = expanded_count * sizeof(uint32_t);
      auto slice = ring.AllocateScratch(bytes, 256);
      if (!slice) {
        SkipDraw(39);
        return;
      }
      auto* out = static_cast<uint32_t*>(slice.cpu);
      for (uint32_t quad = 0; quad < request.count / 4; ++quad) {
        const uint32_t v = quad * 4;
        *out++ = v;
        *out++ = v + 1;
        *out++ = v + 2;
        *out++ = v;
        *out++ = v + 2;
        *out++ = v + 3;
      }
      direct_quad_list = true;
      direct_quad_index_count = expanded_count;
      direct_quad_index_gpu = slice.gpu;
    }
  }

  // Textures.
  if (!EnsureFallbackTextures()) {
    SkipDraw(40);
    return;
  }
  auto meta_uses_stage = [](const Deko3DStageShaderMeta& meta, uint32_t stage) {
    return meta.stage_tex_2d[stage] != 0xFF || meta.stage_tex_cube[stage] != 0xFF;
  };
  std::array<BoundTexture, kTextureStageCount> bound_textures{};
  std::string debug_textures;
  if (debug_draw_log) {
    char db[256];
    int off = std::snprintf(db, sizeof(db), " decl(%)");
    for (size_t ei = 0; ei < declaration.elements.size() && off < 230; ++ei) {
      const VertexElement& e = declaration.elements[ei];
      off += std::snprintf(db + off, sizeof(db) - off, " %u.%u:t%x:s%u:o%u", e.usage, e.usage_index,
                           e.type, e.stream, e.offset);
    }
    debug_textures += db;
    for (const auto& in : vs_meta.vertex_inputs) {
      if (debug_textures.size() > 900) break;
      char ib[48];
      std::snprintf(ib, sizeof(ib), " in%u:n%u:c%u", in.location, uint32_t(in.numeric_type),
                    uint32_t(in.component_count));
      debug_textures += ib;
    }
  }
  for (uint32_t stage = 0; stage < kTextureStageCount; ++stage) {
    if (!meta_uses_stage(vs_meta, stage) && !meta_uses_stage(fs_meta, stage)) continue;
    const uint32_t handle = GuestWord(snap, kTextureHandleBase + stage * sizeof(uint32_t));
    const xenos::xe_gpu_texture_fetch_t& fetch = fetches[stage];
    TextureInfo request_info{};
    const bool info_ok = TextureInfo::Prepare(fetch, &request_info);
    const bool fetch_cube = info_ok && request_info.dimension == xenos::DataDimension::kCube;
    const uint32_t logical_width = info_ok ? request_info.width + 1 : 1;
    const uint32_t logical_height = info_ok ? request_info.height + 1 : 1;
    bool bound = false;
    char source_kind = 'N';
    if (handle) {
      const bool vertex_sampled = meta_uses_stage(vs_meta, stage);
      if (vertex_sampled) {
        auto existing = textures.find(handle);
        if (existing != textures.end() && existing->second && existing->second->valid &&
            !existing->second->gpu_produced && existing->second->width <= 512 &&
            existing->second->height <= 512 && virtuals.find(handle) == virtuals.end()) {
          auto [frame_it, inserted] = vertex_texture_frame.try_emplace(handle, 0);
          (void)inserted;
          if (frame_it->second != frame_counter) {
            frame_it->second = frame_counter;
            DestroyTexture(handle);
            dirty_textures.erase(handle);
          }
        }
      }
      Deko3DSurface* surface = pool.FindByGuestAddress(handle);
      if (surface && surface->valid && surface->mem && surface->descriptor_slot != UINT32_MAX) {
        const uint32_t sampler = AcquireSamplerSlot(fetch, surface->desc.levels);
        bound_textures[stage].image_slot = surface->descriptor_slot;
        bound_textures[stage].sampler_slot = sampler;
        bound_textures[stage].width = logical_width;
        bound_textures[stage].height = logical_height;
        bound_textures[stage].swizzle =
            ComposeGuestSwizzle(fetch.swizzle, DkFormatRawSwizzle(surface->desc.format));
        bound_textures[stage].is_cube = fetch_cube;
        bound_textures[stage].valid = true;
        bound = true;
        source_kind = 'S';
      }
      if (!bound) {
        TextureResource* texture = AcquireGuestTexture(handle, fetch);
        if (texture && texture->valid && texture->descriptor_slot != UINT32_MAX) {
          const uint32_t sampler = AcquireSamplerSlot(fetch, texture->mip_levels);
          bound_textures[stage].image_slot = texture->descriptor_slot;
          bound_textures[stage].sampler_slot = sampler;
          bound_textures[stage].width =
              info_ok ? request_info.width + 1 : texture->info.width + 1;
          bound_textures[stage].height =
              info_ok ? request_info.height + 1 : texture->info.height + 1;
          bound_textures[stage].swizzle =
              ComposeGuestSwizzle(fetch.swizzle, texture->raw_swizzle);
          bound_textures[stage].is_cube = texture->cube;
          bound_textures[stage].valid = true;
          bound = true;
          source_kind = 'T';
        }
      }
    }
    if (!bound) {
      TextureResource* fallback =
          fetch_cube ? fallback_cube_tex.get() : fallback_2d_tex.get();
      if (fallback && fallback->descriptor_slot != UINT32_MAX) {
        bound_textures[stage].image_slot = fallback->descriptor_slot;
        bound_textures[stage].sampler_slot = AcquireSamplerSlot(fetch, fallback->mip_levels);
        bound_textures[stage].width = logical_width;
        bound_textures[stage].height = logical_height;
        bound_textures[stage].swizzle =
            ComposeGuestSwizzle(fetch.swizzle, fallback->raw_swizzle);
        bound_textures[stage].is_cube = fetch_cube;
        bound_textures[stage].valid = true;
        source_kind = 'F';
      }
    }
    if (!bound && !logged_texture_fail) {
      logged_texture_fail = true;
      REXLOG_INFO("[gta4-deko3d] texture fallback missing stage={} handle={:08x}", stage, handle);
    }
    if (debug_draw_log && debug_textures.size() < 700) {
      char tb[160];
      std::snprintf(tb, sizeof(tb),
                    " s%u:%c%08x ok=%d fmt=%d dim=%d %ux%u bnd=%d", stage, source_kind, handle,
                    info_ok ? 1 : 0, info_ok ? int32_t(request_info.format) : -1,
                    info_ok ? int32_t(request_info.dimension) : -1, logical_width, logical_height,
                    bound ? 1 : 0);
      debug_textures += tb;
    }
    if (source_kind == 'S') {
      bind_surface.fetch_add(1, std::memory_order_relaxed);
      ++debug_bind_surface;
    } else if (source_kind == 'T') {
      bind_cpu.fetch_add(1, std::memory_order_relaxed);
      ++debug_bind_cpu;
    } else if (source_kind == 'F') {
      bind_fallback.fetch_add(1, std::memory_order_relaxed);
      ++debug_bind_fallback;
      if (handle == 0) {
        bind_unbound.fetch_add(1, std::memory_order_relaxed);
      } else {
        bind_failed.fetch_add(1, std::memory_order_relaxed);
        if (debug_bindfail_logged < 12) {
          ++debug_bindfail_logged;
          std::fprintf(stderr,
                       "[gta4-deko3d] bindfail stage=%u handle=%08x fetch_fmt=%d dim=%d "
                       "%ux%u type=%d minmip=%u maxmip=%u swz=%x\n",
                       stage, handle, info_ok ? int(request_info.format) : -1,
                       info_ok ? int(request_info.dimension) : -1, logical_width, logical_height,
                       int(fetch.type), unsigned(fetch.mip_min_level),
                       unsigned(fetch.mip_max_level), unsigned(fetch.swizzle));
        }
      }
    } else {
      bind_none.fetch_add(1, std::memory_order_relaxed);
      ++debug_bind_none;
    }
    if (bound && bound_textures[stage].swizzle != kSwizzleRGBA) {
      texture_needs_swizzle.fetch_add(1, std::memory_order_relaxed);
    }
  }

  // Shared constants.
  SharedConstants shared{};
  for (uint32_t stage = 0; stage < kTextureStageCount; ++stage) {
    shared.texture_2d_indices[stage] = stage;
    shared.texture_2d_array_indices[stage] = stage;
    shared.texture_3d_indices[stage] = stage;
    shared.texture_cube_indices[stage] = stage;
    shared.sampler_indices[stage] = stage;
    shared.sampler_lod_bias[stage] = float(fetches[stage].lod_bias) * (1.0f / 32.0f);
  }
  for (uint32_t component = 0; component < 4; ++component) {
    shared.clip_plane[component] = std::bit_cast<float>(fixed.clip_plane_bits[component]);
    shared.color_output[component] =
        NativeColorOutput(color_desc[component].address,
                          (active_color_mask & (1u << component)) != 0);
  }
  shared.clip_plane_enabled = (fixed.user_clip_plane_enable_mask & 1u) != 0 ? 1 : 0;
  shared.alpha_threshold = fixed.alpha_reference;
  shared.alpha_test_state =
      (fixed.alpha_test_enable && fixed.alpha_function != 7u)
          ? (kSpecAlphaTestEnable | ((fixed.alpha_function & 7u) << kSpecAlphaTestFunctionShift))
          : 0u;
  shared.alpha_to_mask = fixed.alpha_to_mask;
  shared.alpha_to_mask_sample_count = 1;
  shared.booleans = PackNativeShaderBooleans(GuestWord(snap, 0x2780), GuestWord(snap, 0x2790));
  shared.half_pixel_offset_x = 1.0f / float(logical_w);
  shared.half_pixel_offset_y = -1.0f / float(logical_h);
  shared.fragment_coordinate_scale_x = float(logical_w) / float(physical_w);
  shared.fragment_coordinate_scale_y = float(logical_h) / float(physical_h);
  shared.motion_blur_time_scale = 1.0f;
  if (auto environment_it = environments.find(request.device); environment_it != environments.end()) {
    const EnvironmentalDataV2& environment = environment_it->second;
    shared.environmental_valid_fields = environment.valid_fields;
    shared.fog_parameters[0] = environment.fog_density;
    shared.fog_parameters[1] = environment.fog_height_falloff;
    shared.fog_parameters[2] = environment.fog_altitude_tweak;
    shared.fog_parameters[3] = environment.fog_power;
    std::copy(environment.camera_position.begin(), environment.camera_position.end(),
              shared.camera_position);
    std::copy(environment.view_inverse_matrix.begin(), environment.view_inverse_matrix.end(),
              shared.view_inverse_matrix);
    shared.projection_scale[0] = environment.projection_matrix[0];
    shared.projection_scale[1] = environment.projection_matrix[5];
    constexpr uint64_t kMotionFields =
        uint64_t(EnvironmentalField::kTimeStepSeconds) |
        uint64_t(EnvironmentalField::kDirectionalMotionBlurLength);
    if ((environment.valid_fields & kMotionFields) == kMotionFields &&
        std::isfinite(environment.time_step_seconds) && environment.time_step_seconds > 0.0f &&
        std::isfinite(environment.directional_motion_blur_length)) {
      const float reference = 1.0f / 30.0f;
      const float scale = reference / std::min(reference, environment.time_step_seconds);
      if (std::isfinite(scale) && scale >= 1.0f) shared.motion_blur_time_scale = scale;
    }
  }

  // Bind render targets, pipeline barriers and state.
  EnsureImageReadBarrier(cmd);
  EnsureDescriptorBarrier(cmd);
  uint32_t color_count = 0;
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if (active_color_mask & (1u << i)) color_count = i + 1;
  }
  Deko3DSurface* first_color = nullptr;
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if ((active_color_mask & (1u << i)) && color_surfaces[i]) {
      first_color = color_surfaces[i];
      break;
    }
  }
  std::array<const DkImageView*, kRenderTargetCount> color_views{};
  if (color_count) {
    if (!first_color) return;
    for (uint32_t i = 0; i < color_count; ++i) {
      if ((active_color_mask & (1u << i)) && color_surfaces[i]) {
        color_views[i] = &color_surfaces[i]->view;
      } else {
        color_views[i] = &first_color->view;
      }
    }
  }
  const DkImageView* depth_view = active_depth && depth_surface ? &depth_surface->view : nullptr;
  dkCmdBufBindRenderTargets(cmd, color_count ? color_views.data() : nullptr, color_count,
                            depth_view);
  dkCmdBufSetViewports(cmd, 0, &viewport, 1);
  dkCmdBufSetScissors(cmd, 0, &scissor, 1);

  DkRasterizerState rasterizer;
  dkRasterizerStateDefaults(&rasterizer);
  if (cull.cull_face == NativeCullFace::kFront) {
    rasterizer.cullMode = DkFace_Front;
  } else if (cull.cull_face == NativeCullFace::kBack) {
    rasterizer.cullMode = DkFace_Back;
  } else {
    rasterizer.cullMode = DkFace_None;
  }
  rasterizer.frontFace = cull.front_face_clockwise ? DkFrontFace_CW : DkFrontFace_CCW;
  const DkPolygonMode polygon_mode =
      fixed.polygon_mode == uint32_t(NativePolygonMode::kLine) ? DkPolygonMode_Line
                                                               : DkPolygonMode_Fill;
  rasterizer.polygonModeFront = polygon_mode;
  rasterizer.polygonModeBack = polygon_mode;
  rasterizer.depthClampEnable = fixed.depth_clamp_enable ? 1 : 0;
  rasterizer.depthBiasEnableMask = fixed.depth_bias_enable ? DkPolygonFlag_All : 0;
  dkCmdBufBindRasterizerState(cmd, &rasterizer);
  DkMultisampleState multisample;
  dkMultisampleStateDefaults(&multisample);
  dkCmdBufBindMultisampleState(cmd, &multisample);
  DkColorState color_state;
  dkColorStateDefaults(&color_state);
  uint32_t blend_enable_mask = 0;
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if ((active_color_mask & (1u << i)) && IsNativeBlendControlEnabled(fixed.blend_controls[i])) {
      blend_enable_mask |= 1u << i;
    }
  }
  color_state.blendEnableMask = blend_enable_mask;
  color_state.alphaCompareOp = DkCompareOp_Always;
  dkCmdBufBindColorState(cmd, &color_state);
  DkColorWriteState write_state{};
  uint32_t color_write_masks = 0;
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if (active_color_mask & (1u << i)) {
      color_write_masks |= ((normalized_mask >> (i * 4u)) & 0xFu) << (i * 4u);
    }
  }
  write_state.masks = color_write_masks;
  dkCmdBufBindColorWriteState(cmd, &write_state);
  std::array<DkBlendState, 8> blend_states{};
  for (auto& blend : blend_states) dkBlendStateDefaults(&blend);
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if ((active_color_mask & (1u << i)) == 0) continue;
    const NativeBlendControlState control = DecodeNativeBlendControl(fixed.blend_controls[i]);
    DkBlendState& blend = blend_states[i];
    blend.colorBlendOp = ToDkBlendOp(control.color_operation);
    blend.srcColorBlendFactor = ToDkBlendFactor(control.source_color);
    blend.dstColorBlendFactor = ToDkBlendFactor(control.destination_color);
    blend.alphaBlendOp = ToDkBlendOp(control.alpha_operation);
    blend.srcAlphaBlendFactor = ToDkBlendFactor(control.source_alpha);
    blend.dstAlphaBlendFactor = ToDkBlendFactor(control.destination_alpha);
  }
  dkCmdBufBindBlendStates(cmd, 0, blend_states.data(), 8);
  if (active_color_mask == 7u && debug_mrt_logged < 4) {
    ++debug_mrt_logged;
    std::fprintf(stderr,
                 "[gta4-deko3d] mrtlog #%u vs=%016llx ps=%016llx t0=%08x/fmt%x t1=%08x/fmt%x "
                 "t2=%08x/fmt%x ds=%08x/fmt%x den=%u dwr=%u dfunc=%u cullraw=%u cullpend=%d cw=%d "
                 "dtest=%d blend0=%08x/%02x alpha=%u/%u/%.3f nmask=%08x stencil=%u/%u vpz=%.2f/%.2f "
                 "counts=%u,%u,%u\n",
                 debug_mrt_logged, static_cast<unsigned long long>(vs_hash),
                 static_cast<unsigned long long>(ps_hash), color_desc[0].handle,
                 color_desc[0].format, color_desc[1].handle, color_desc[1].format,
                 color_desc[2].handle, color_desc[2].format, depth_desc.handle,
                 depth_desc.format, fixed.depth_enable ? 1u : 0u, fixed.depth_write_enable ? 1u : 0u,
                 fixed.depth_function, fixed.cull_mode,
                 cull.cull_face == NativeCullFace::kFront
                     ? 1
                     : (cull.cull_face == NativeCullFace::kBack ? 2 : 0),
                 cull.front_face_clockwise ? 1 : 0,
                 (active_depth && fixed.depth_enable != 0) ? 1 : 0,
                 fixed.blend_controls[0], blend_enable_mask, fixed.alpha_test_enable ? 1u : 0u,
                 fixed.alpha_function, double(fixed.alpha_reference), normalized_mask,
                 fixed.stencil_enable ? 1u : 0u, fixed.stencil_write_mask,
                 double(viewport.near), double(viewport.far), color_desc[0].width,
                 color_desc[0].height, color_desc[1].width);
  }
  DkDepthStencilState depth_state;
  dkDepthStencilStateDefaults(&depth_state);
  depth_state.depthTestEnable = active_depth && fixed.depth_enable != 0;
  depth_state.depthWriteEnable = depth_state.depthTestEnable && fixed.depth_write_enable != 0;
  depth_state.depthCompareOp = ToDkCompare(fixed.depth_function);
  depth_state.stencilTestEnable = active_depth && fixed.stencil_enable != 0;
  depth_state.stencilFrontFailOp = ToDkStencilOp(fixed.stencil_fail);
  depth_state.stencilFrontPassOp = ToDkStencilOp(fixed.stencil_pass);
  depth_state.stencilFrontDepthFailOp = ToDkStencilOp(fixed.stencil_depth_fail);
  depth_state.stencilFrontCompareOp = ToDkCompare(fixed.stencil_function);
  if (fixed.two_sided_stencil) {
    depth_state.stencilBackFailOp = ToDkStencilOp(fixed.ccw_stencil_fail);
    depth_state.stencilBackPassOp = ToDkStencilOp(fixed.ccw_stencil_pass);
    depth_state.stencilBackDepthFailOp = ToDkStencilOp(fixed.ccw_stencil_depth_fail);
    depth_state.stencilBackCompareOp = ToDkCompare(fixed.ccw_stencil_function);
  } else {
    depth_state.stencilBackFailOp = depth_state.stencilFrontFailOp;
    depth_state.stencilBackPassOp = depth_state.stencilFrontPassOp;
    depth_state.stencilBackDepthFailOp = depth_state.stencilFrontDepthFailOp;
    depth_state.stencilBackCompareOp = depth_state.stencilFrontCompareOp;
  }
  dkCmdBufBindDepthStencilState(cmd, &depth_state);
  if (active_depth && fixed.stencil_enable && fixed.two_sided_stencil) {
    dkCmdBufSetStencil(cmd, DkFace_Front, uint8_t(fixed.stencil_write_mask),
                       uint8_t(fixed.stencil_reference), uint8_t(fixed.stencil_mask));
    dkCmdBufSetStencil(cmd, DkFace_Back, uint8_t(fixed.back_stencil_write_mask),
                       uint8_t(fixed.back_stencil_reference), uint8_t(fixed.back_stencil_mask));
  } else {
    dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, uint8_t(fixed.stencil_write_mask),
                       uint8_t(fixed.stencil_reference), uint8_t(fixed.stencil_mask));
  }
  dkCmdBufSetBlendConst(cmd, fixed.blend_constants[0], fixed.blend_constants[1],
                        fixed.blend_constants[2], fixed.blend_constants[3]);
  dkCmdBufSetSampleMask(cmd, 1);
  dkCmdBufSetPrimitiveRestart(cmd, primitive_restart, primitive_restart_index);
  float depth_bias_constant = 0.0f;
  float depth_bias_slope = 0.0f;
  if (fixed.depth_bias_enable) {
    depth_bias_constant = std::bit_cast<float>(fixed.depth_bias_bits) *
                          draw_util::kD3D10PolygonOffsetFactorFloat24;
    depth_bias_slope = std::bit_cast<float>(fixed.slope_scaled_depth_bias_bits) *
                       xenos::kPolygonOffsetScaleSubpixelUnit * std::max(scale_x, scale_y);
  }
  dkCmdBufSetDepthBias(cmd, depth_bias_constant, 0.0f, depth_bias_slope);

  if (!PrepareAndBindStageUbos(cmd, DkStage_Vertex, vs_meta, snap, shared, bound_textures) ||
      !PrepareAndBindStageUbos(cmd, DkStage_Fragment, fs_meta, snap, shared, bound_textures)) {
    SkipDraw(41);
    return;
  }
  BindStageTextures(cmd, DkStage_Vertex, vs_meta, bound_textures);
  BindStageTextures(cmd, DkStage_Fragment, fs_meta, bound_textures);
  dkCmdBufBindVtxAttribState(cmd, attributes.data(), 32);
  dkCmdBufBindVtxBufferState(cmd, buffer_states.data(), 16);
  dkCmdBufBindVtxBuffers(cmd, 0, buffer_extents.data(), 16);

  if (debug_draw_log) {
    uint32_t bound_count = 0;
    for (const auto& t : bound_textures) bound_count += t.valid ? 1u : 0u;
    auto const_float = [&](size_t offset) {
      return double(std::bit_cast<float>(GuestWord(snap, offset)));
    };
    std::fprintf(stderr,
                 "[gta4-deko3d] draw a=%llu vs=%016llx ps=%016llx prim=%u count=%u idx=%d up=%d "
                 "cmask=%x active=%x nmask=%08x blend=%08x/%02x depth=%d/%d t0=%08x/fmt=%x/%ux%u "
                 "rtfmt=%d rt=%ux%u vp=%.0f,%.0f,%.0f,%.0f sc=%d,%d,%d,%d tex=%u co=%08x s=%.3g "
                 "vc=%.4g,%.4g,%.4g,%.4g,%.4g,%.4g,%.4g,%.4g "
                 "pc=%.4g,%.4g,%.4g,%.4g,%.4g,%.4g,%.4g,%.4g texinfo=%s%s\n",
                 static_cast<unsigned long long>(debug_attempt_index),
                 static_cast<unsigned long long>(vs_hash),
                 static_cast<unsigned long long>(ps_hash), request.primitive_type, request.count,
                 request.indexed ? 1 : 0, request.up ? 1 : 0, fixed.color_write_mask,
                 active_color_mask, normalized_mask, fixed.blend_controls[0],
                 blend_enable_mask, fixed.depth_enable ? 1 : 0, fixed.depth_write_enable ? 1 : 0,
                 color_desc[0].handle, color_desc[0].format, color_desc[0].width,
                 color_desc[0].height, reference ? uint32_t(reference->desc.format) : 0u,
                 reference ? reference->desc.width : 0u, reference ? reference->desc.height : 0u,
                 viewport.x, viewport.y, viewport.width, viewport.height, scissor_left,
                 scissor_top, scissor_right, scissor_bottom, bound_count,
                 color_desc[0].address, double(shared.color_output[0].scale[0]),
                 const_float(kVertexConstantsOffset), const_float(kVertexConstantsOffset + 4),
                 const_float(kVertexConstantsOffset + 8), const_float(kVertexConstantsOffset + 12),
                 const_float(kVertexConstantsOffset + 16), const_float(kVertexConstantsOffset + 20),
                 const_float(kVertexConstantsOffset + 24), const_float(kVertexConstantsOffset + 28),
                 const_float(kPixelConstantsOffset), const_float(kPixelConstantsOffset + 4),
                 const_float(kPixelConstantsOffset + 8), const_float(kPixelConstantsOffset + 12),
                 const_float(kPixelConstantsOffset + 16), const_float(kPixelConstantsOffset + 20),
                 const_float(kPixelConstantsOffset + 24), const_float(kPixelConstantsOffset + 28),
                 debug_textures.c_str(), debug_up_hex.c_str());
  }

  if (request.up) {
    if (request.primitive_type == 8) {
      if (!rectangle_list_count) return;
      dkCmdBufDraw(cmd, DkPrimitive_Triangles, rectangle_list_count * 6, 1, 0, 0);
    } else if (request.primitive_type == 13) {
      if (!up_quad_index_count) return;
      dkCmdBufBindIdxBuffer(cmd, DkIdxFormat_Uint32, up_quad_index_gpu);
      dkCmdBufDrawIndexed(cmd, DkPrimitive_Triangles, up_quad_index_count, 1, 0, 0, 0);
    } else {
      dkCmdBufDraw(cmd, primitive, request.count, 1, 0, 0);
    }
  } else if (indexed_draw) {
    dkCmdBufBindIdxBuffer(cmd, index_format, index_buffer_gpu);
    dkCmdBufDrawIndexed(cmd, primitive, index_count, 1, first_index, vertex_offset, 0);
  } else if (direct_quad_list) {
    dkCmdBufBindIdxBuffer(cmd, DkIdxFormat_Uint32, direct_quad_index_gpu);
    dkCmdBufDrawIndexed(cmd, DkPrimitive_Triangles, direct_quad_index_count, 1, 0,
                        int32_t(request.start), 0);
  } else {
    dkCmdBufDraw(cmd, primitive, request.count, 1, request.start, 0);
  }
  image_write_dirty = true;
  draw_recorded.fetch_add(1, std::memory_order_relaxed);
  debug_frame_draw_counts[color_desc[0].handle ? color_desc[0].handle
                                               : (active_depth ? depth_desc.handle : 0u)] += 1;
}

// ---------------------------------------------------------------------------
// Title command dispatch.
// ---------------------------------------------------------------------------

bool CaptureDeviceSnapshot(uint32_t device, std::array<uint8_t, kGuestDeviceSize>& out) {
  if (!memory || !device) return false;
  const uint8_t* source = memory->TranslateVirtual<const uint8_t*>(device);
  if (!source) return false;
  std::memcpy(out.data(), source, out.size());
  return true;
}

void HandleClear(const ClearCommand& clear) {
  if (!BeginFrameIfNeeded() || !memory) return;
  std::array<uint8_t, kGuestDeviceSize> snapshot{};
  if (!CaptureDeviceSnapshot(clear.device, snapshot)) return;
  const auto* snap = snapshot.data();
  const float color[4] = {
      std::bit_cast<float>(clear.color_bits[0]),
      std::bit_cast<float>(clear.color_bits[1]),
      std::bit_cast<float>(clear.color_bits[2]),
      std::bit_cast<float>(clear.color_bits[3]),
  };
  const float depth = float(std::bit_cast<double>(clear.depth_bits));
  ++debug_clear_index;
  const bool log_this_clear =
      debug_clear_logged < 12 ||
      (((clear.flags & 0x30u) != 0) && debug_depth_clear_logged < 16) ||
      (debug_clear_index % 1024 == 0);
  if (log_this_clear) {
    if (debug_clear_logged < 12) ++debug_clear_logged;
    else if ((clear.flags & 0x30u) != 0) ++debug_depth_clear_logged;
    const SurfaceDescriptor log_rt =
        CaptureSurfaceDescriptor(memory, GuestWord(snap, kRenderTargetOffset));
    const SurfaceDescriptor log_ds =
        CaptureSurfaceDescriptor(memory, GuestWord(snap, kDepthStencilOffset));
    std::fprintf(stderr,
                 "[gta4-deko3d] clear idx=%u flags=%x rect=%d,%d,%d,%d color=%.3f/%.3f/%.3f/%.3f "
                 "depth=%.3f stencil=%u rt=%08x fmt=%x %ux%u ds=%08x fmt=%x %ux%u\n",
                 debug_clear_index, clear.flags, clear.left, clear.top, clear.right, clear.bottom,
                 color[0], color[1], color[2], color[3], depth, clear.stencil, log_rt.handle,
                 log_rt.format, log_rt.width, log_rt.height, log_ds.handle, log_ds.format,
                 log_ds.width, log_ds.height);
  }
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if ((clear.flags & (1u << i)) == 0) continue;
    const SurfaceDescriptor descriptor = CaptureSurfaceDescriptor(
        memory, GuestWord(snap, kRenderTargetOffset + i * sizeof(uint32_t)));
    if (!descriptor.handle || !descriptor.width || !descriptor.height) continue;
    Deko3DSurface* surface = AcquireColorSurface(descriptor);
    if (!surface) continue;
    ClearColorSurface(surface, clear.left, clear.top, clear.right, clear.bottom, color);
  }
  const bool clear_depth = (clear.flags & 0x10u) != 0;
  const bool clear_stencil = (clear.flags & 0x20u) != 0;
  if (clear_depth || clear_stencil) {
    const SurfaceDescriptor descriptor =
        CaptureSurfaceDescriptor(memory, GuestWord(snap, kDepthStencilOffset));
    if (descriptor.handle && descriptor.width && descriptor.height) {
      Deko3DSurface* surface = AcquireDepthSurface(descriptor);
      if (surface) {
        ClearDepthSurface(surface, clear.left, clear.top, clear.right, clear.bottom, clear_depth,
                          clear_stencil, depth, uint8_t(clear.stencil));
      }
    }
  }
}

bool HandleTitleCommand(const void* command, size_t command_size, void* result,
                        size_t result_size) {
  if (!command || command_size < sizeof(CommandHeader)) return false;
  const auto* header = static_cast<const CommandHeader*>(command);
  if (!header->size || header->size > command_size || header->size < sizeof(CommandHeader)) {
    return false;
  }
  const CommandType type = header->type;
  if (type == CommandType::kDeviceCreated) {
    if (!InitializeDevice()) return false;
    return true;
  }
  if (type == CommandType::kPresent) {
    if (command_size < sizeof(PresentCommand)) return false;
    PresentCommand present{};
    std::memcpy(&present, command, sizeof(present));
    HandlePresent(present);
    return true;
  }
  if (type == CommandType::kRegisterVirtualResource) {
    if (command_size < sizeof(RegisterVirtualResourceCommand)) return false;
    RegisterVirtualResourceCommand registration{};
    std::memcpy(&registration, command, sizeof(registration));
    if (registration.resource) {
      auto existing = virtuals.find(registration.resource);
      if (existing != virtuals.end() && existing->second.HasSameIdentity(registration)) {
        return true;
      }
      if (existing != virtuals.end()) {
        DestroyTexture(registration.resource);
        dirty_textures.erase(registration.resource);
        ReleaseCachedHandle(registration.resource);
      }
      VirtualResourceRecord record{};
      record.kind = registration.kind;
      record.wrapper = registration.wrapper;
      record.companion = registration.companion;
      record.guest_backing_width = registration.guest_backing_width;
      record.guest_backing_height = registration.guest_backing_height;
      record.logical_width = registration.logical_width;
      record.logical_height = registration.logical_height;
      record.physical_width = registration.physical_width;
      record.physical_height = registration.physical_height;
      record.scale_domain = registration.scale_domain;
      record.constructor_caller = registration.constructor_caller;
      record.packed_depth_source = registration.packed_depth_source;
      record.lifetime = next_virtual_lifetime++;
      record.guest_write_conflict = false;
      if (existing != virtuals.end()) {
        existing->second = record;
      } else {
        virtuals.emplace(registration.resource, record);
      }
    }
    return true;
  }
  if (type == CommandType::kRegisterReflectionTarget) {
    if (command_size < sizeof(RegisterReflectionTargetCommand)) return false;
    RegisterReflectionTargetCommand registration{};
    std::memcpy(&registration, command, sizeof(registration));
    ReflectionRecord record{registration.physical_width, registration.physical_height,
                            registration.sample_count_override};
    if (registration.surface) reflections[registration.surface] = record;
    if (registration.texture) reflections[registration.texture] = record;
    return true;
  }
  if (type == CommandType::kUpdateEnvironmentalData) {
    if (command_size < sizeof(UpdateEnvironmentalDataCommand)) return false;
    UpdateEnvironmentalDataCommand update{};
    std::memcpy(&update, command, sizeof(update));
    environments[update.device] = update.data;
    return true;
  }
  if (type == CommandType::kRegisterShader) {
    if (command_size < sizeof(RegisterShaderCommand)) return false;
    RegisterShaderCommand shader{};
    std::memcpy(&shader, command, sizeof(shader));
    if (shader.stage == ShaderStage::kVertex) {
      vertex_shader_hashes[shader.shader] = shader.hash;
    } else {
      pixel_shader_hashes[shader.shader] = shader.hash;
    }
    if (!backend) backend = std::make_unique<Deko3DShaderBackend>();
    if (backend) backend->RegisterShader(shader.hash, shader.stage, nullptr, 0);
    return true;
  }
  if (type == CommandType::kRegisterVertexDeclaration) {
    if (command_size < sizeof(RegisterVertexDeclarationCommand)) return false;
    RegisterVertexDeclarationCommand declaration{};
    std::memcpy(&declaration, command, sizeof(declaration));
    VertexDeclaration stored{};
    stored.device = declaration.device;
    stored.declaration = declaration.declaration;
    stored.maximum_stream = declaration.maximum_stream;
    const uint32_t count = std::min<uint32_t>(declaration.element_count,
                                              kMaximumVertexElementCount);
    stored.elements.assign(declaration.elements, declaration.elements + count);
    const uint64_t key = (uint64_t(declaration.device) << 32) | declaration.declaration;
    declarations[key] = std::move(stored);
    return true;
  }
  if (type == CommandType::kSetRenderState) {
    return true;
  }
  if (type == CommandType::kSetPixelShader || type == CommandType::kSetVertexShader) {
    if (command_size < sizeof(SetShaderCommand)) return false;
    SetShaderCommand shader{};
    std::memcpy(&shader, command, sizeof(shader));
    DeviceState& state = devices[shader.device];
    if (type == CommandType::kSetPixelShader) state.pixel_shader = shader.shader;
    else state.vertex_shader = shader.shader;
    return true;
  }
  if (type == CommandType::kSetVertexDeclaration) {
    if (command_size < sizeof(SetVertexDeclarationCommand)) return false;
    SetVertexDeclarationCommand declaration{};
    std::memcpy(&declaration, command, sizeof(declaration));
    devices[declaration.device].vertex_declaration = declaration.declaration;
    return true;
  }
  if (type == CommandType::kSetTexture) {
    return true;
  }
  if (type == CommandType::kSetDepthStencil || type == CommandType::kSetRenderTarget) {
    return true;
  }
  if (type == CommandType::kSetVertexStream) {
    if (command_size < sizeof(SetVertexStreamCommand)) return false;
    SetVertexStreamCommand stream{};
    std::memcpy(&stream, command, sizeof(stream));
    if (stream.stream >= kVertexStreamCount) return false;
    auto& state = devices[stream.device].streams[stream.stream];
    state.buffer = stream.buffer;
    state.offset = stream.offset;
    state.stride = stream.stride;
    state.stride_words = stream.stride_words;
    return true;
  }
  if (type == CommandType::kSetIndexBuffer) {
    if (command_size < sizeof(SetIndexBufferCommand)) return false;
    SetIndexBufferCommand index{};
    std::memcpy(&index, command, sizeof(index));
    devices[index.device].index_buffer = index.buffer;
    return true;
  }
  if (type == CommandType::kDrawPrimitive) {
    if (command_size < sizeof(DrawPrimitiveCommand)) return false;
    DrawPrimitiveCommand draw{};
    std::memcpy(&draw, command, sizeof(draw));
    if (!draw.vertex_count || !BeginFrameIfNeeded() || !memory) return true;
    std::array<uint8_t, kGuestDeviceSize> snapshot{};
    if (!CaptureDeviceSnapshot(draw.device, snapshot)) return true;
    DrawRequest request{};
    request.device = draw.device;
    request.primitive_type = draw.primitive_type;
    request.start = draw.start_vertex;
    request.count = draw.vertex_count;
    ExecuteDraw(request, snapshot);
    return true;
  }
  if (type == CommandType::kDrawPrimitiveUp) {
    if (command_size < sizeof(DrawPrimitiveUpCommand)) return false;
    DrawPrimitiveUpCommand draw{};
    std::memcpy(&draw, command, sizeof(draw));
    if (!draw.vertex_count || !BeginFrameIfNeeded() || !memory) return true;
    std::array<uint8_t, kGuestDeviceSize> snapshot{};
    if (!CaptureDeviceSnapshot(draw.device, snapshot)) return true;
    DrawRequest request{};
    request.device = draw.device;
    request.primitive_type = draw.primitive_type;
    request.count = draw.vertex_count;
    request.up = true;
    request.up_stride = draw.stride;
    request.up_address = draw.vertex_data;
    request.up_size = draw.vertex_data_size;
    ExecuteDraw(request, snapshot);
    return true;
  }
  if (type == CommandType::kDrawIndexedPrimitive) {
    if (command_size < sizeof(DrawIndexedPrimitiveCommand)) return false;
    DrawIndexedPrimitiveCommand draw{};
    std::memcpy(&draw, command, sizeof(draw));
    if (!draw.index_count || !BeginFrameIfNeeded() || !memory) return true;
    std::array<uint8_t, kGuestDeviceSize> snapshot{};
    if (!CaptureDeviceSnapshot(draw.device, snapshot)) return true;
    DrawRequest request{};
    request.device = draw.device;
    request.primitive_type = draw.primitive_type;
    request.indexed = true;
    request.start = draw.start_index;
    request.count = draw.index_count;
    request.base_vertex = draw.base_vertex;
    request.primitive_restart = draw.primitive_restart_enabled != 0;
    request.restart_index = draw.primitive_restart_index;
    ExecuteDraw(request, snapshot);
    return true;
  }
  if (type == CommandType::kClear) {
    if (command_size < sizeof(ClearCommand)) return false;
    ClearCommand clear{};
    std::memcpy(&clear, command, sizeof(clear));
    HandleClear(clear);
    return true;
  }
  if (type == CommandType::kResolve) {
    if (command_size < sizeof(ResolveCommand)) return false;
    ResolveCommand resolve{};
    std::memcpy(&resolve, command, sizeof(resolve));
    HandleResolve(resolve);
    return true;
  }
  if (type == CommandType::kDepthSurfaceHandoff) {
    if (command_size < sizeof(DepthSurfaceHandoffCommand)) return false;
    DepthSurfaceHandoffCommand handoff{};
    std::memcpy(&handoff, command, sizeof(handoff));
    HandleDepthHandoff(handoff);
    return true;
  }
  if (type == CommandType::kResourceUnlock) {
    if (command_size < sizeof(ResourceUnlockCommand)) return false;
    ResourceUnlockCommand unlock{};
    std::memcpy(&unlock, command, sizeof(unlock));
    if (unlock.resource && unlock.access != ResourceUnlockAccess::kNoDirtyUpdate &&
        BeginFrameIfNeeded()) {
      auto virtual_it = virtuals.find(unlock.resource);
      if (virtual_it != virtuals.end()) {
        // A guest write to a virtualized resource invalidates host ownership.
        const uint32_t companion = virtual_it->second.companion;
        virtual_it->second.guest_write_conflict = true;
        DestroyTexture(unlock.resource);
        dirty_textures.erase(unlock.resource);
        ReleaseCachedHandle(unlock.resource);
        if (companion && companion != unlock.resource) {
          if (auto companion_it = virtuals.find(companion); companion_it != virtuals.end()) {
            companion_it->second.guest_write_conflict = true;
            DestroyTexture(companion);
            dirty_textures.erase(companion);
            ReleaseCachedHandle(companion);
          }
        }
      } else {
        ReleaseCachedHandle(unlock.resource);
        dirty_textures.insert(unlock.resource);
      }
    }
    return true;
  }
  if (type == CommandType::kReleaseResource) {
    if (command_size < sizeof(ReleaseResourceCommand)) return false;
    ReleaseResourceCommand release{};
    std::memcpy(&release, command, sizeof(release));
    if (release.resource && BeginFrameIfNeeded()) {
      DestroyTexture(release.resource);
      dirty_textures.erase(release.resource);
      vertex_texture_frame.erase(release.resource);
      ReleaseCachedHandle(release.resource);
      pool.ReleaseByGuestAddress(release.resource, ring);
      virtuals.erase(release.resource);
      reflections.erase(release.resource);
    }
    return true;
  }
  if (type == CommandType::kTextureLock) {
    if (result && result_size >= sizeof(TextureLockResult)) {
      TextureLockResult lock_result{};
      std::memcpy(result, &lock_result, sizeof(lock_result));
    }
    return true;
  }
  if (type == CommandType::kQueryDeviceCapabilities) {
    if (result && result_size >= sizeof(DeviceCapabilitiesResult)) {
      DeviceCapabilitiesResult capabilities{};
      capabilities.max_image_dimension_2d = 16384;
      capabilities.capabilities = 0;
      std::memcpy(result, &capabilities, sizeof(capabilities));
    }
    return true;
  }
  if (type == CommandType::kQueryTemporalUpscaler) {
    if (command_size < sizeof(QueryTemporalUpscalerCommand)) return false;
    if (result && result_size >= sizeof(TemporalUpscalerResult)) {
      QueryTemporalUpscalerCommand query{};
      std::memcpy(&query, command, sizeof(query));
      TemporalUpscalerResult answer{};
      if (!query.output_width || !query.output_height ||
          query.provider > TemporalUpscalerProvider::kDlss ||
          query.quality > TemporalUpscalerQuality::kUltraPerformance) {
        answer.status = TemporalUpscalerStatus::kInvalidRequest;
      } else {
        answer.status = TemporalUpscalerStatus::kUnsupportedDevice;
      }
      std::memcpy(result, &answer, sizeof(answer));
    }
    return true;
  }
  if (type == CommandType::kDeviceDestroyed) {
    if (initialized) {
      if (frame_open) {
        ring.SubmitFrame();
        frame_open = false;
      }
      ring.WaitIdle();
    }
    return true;
  }
  // Render phase markers, temporal commands and unknown future commands are no-ops.
  return true;
}

};  // struct Deko3DGraphicsSystem::Impl

Deko3DGraphicsSystem::Deko3DGraphicsSystem() : impl_(std::make_unique<Impl>()) {}

Deko3DGraphicsSystem::~Deko3DGraphicsSystem() { Shutdown(); }

X_STATUS Deko3DGraphicsSystem::SetupPresentation(ui::WindowedAppContext* app_context) {
  (void)app_context;
  std::lock_guard lock(impl_->mutex);
  if (impl_->presenter) return X_STATUS_SUCCESS;
  if (!impl_->InitializeDevice()) return X_STATUS_UNSUCCESSFUL;
  auto host_loss_cb = [](bool /*is_responsible*/, bool /*shutdown*/) {};
  impl_->presenter =
      ui::deko3d::Deko3DPresenter::Create(host_loss_cb, impl_->plume_device.get());
  if (!impl_->presenter) {
    REXLOG_ERROR("[gta4-deko3d] Deko3DPresenter::Create failed");
    return X_STATUS_UNSUCCESSFUL;
  }
  return X_STATUS_SUCCESS;
}

X_STATUS Deko3DGraphicsSystem::SetupGuestGpu(runtime::FunctionDispatcher* /*function_dispatcher*/,
                                             system::KernelState* kernel_state) {
  std::lock_guard lock(impl_->mutex);
  impl_->memory = kernel_state ? kernel_state->memory() : nullptr;
  if (!impl_->InitializeDevice()) return X_STATUS_UNSUCCESSFUL;
  return X_STATUS_SUCCESS;
}

bool Deko3DGraphicsSystem::has_presentation() const {
  return impl_ && impl_->presenter != nullptr;
}

ui::GraphicsProvider* Deko3DGraphicsSystem::provider() const { return nullptr; }

ui::Presenter* Deko3DGraphicsSystem::presenter() const {
  return impl_ ? impl_->presenter.get() : nullptr;
}

uint32_t Deko3DGraphicsSystem::GetTitleCommandAbi(uint32_t title_id) const {
  return title_id == gta4_native::kTitleId ? gta4_native::kTitleCommandAbi : 0;
}

bool Deko3DGraphicsSystem::SubmitTitleCommand(uint32_t title_id, uint32_t abi_version,
                                              const void* command, size_t command_size) {
  if (title_id != gta4_native::kTitleId || abi_version != gta4_native::kTitleCommandAbi) {
    return false;
  }
  if (!impl_) return false;
  std::lock_guard lock(impl_->mutex);
  return impl_->HandleTitleCommand(command, command_size, nullptr, 0);
}

bool Deko3DGraphicsSystem::ExecuteTitleCommand(uint32_t title_id, uint32_t abi_version,
                                               const void* command, size_t command_size,
                                               void* result, size_t result_size) {
  if (title_id != gta4_native::kTitleId || abi_version != gta4_native::kTitleCommandAbi) {
    return false;
  }
  if (!impl_) return false;
  std::lock_guard lock(impl_->mutex);
  return impl_->HandleTitleCommand(command, command_size, result, result_size);
}

void Deko3DGraphicsSystem::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                                   uint32_t title_id, bool blocking) {
  if (title_id != gta4_native::kTitleId || !impl_) return;
  {
    std::lock_guard lock(impl_->mutex);
    impl_->shader_cache_root = cache_root;
    if (impl_->backend && impl_->dk_device) impl_->EnsureBackendInitialized();
  }
  if (blocking) {
    impl_->RunShaderCachePrebuildWaitLoop();
  }
}

void Deko3DGraphicsSystem::Shutdown() {
  if (!impl_) return;
  std::lock_guard lock(impl_->mutex);
  impl_->Shutdown();
}

void Deko3DGraphicsSystem::SetShaderBackend(std::unique_ptr<IDeko3DShaderBackend> shader_backend) {
  if (!impl_) return;
  std::lock_guard lock(impl_->mutex);
  if (impl_->backend && impl_->backend_initialized) {
    impl_->backend->Shutdown();
  }
  impl_->backend = std::move(shader_backend);
  impl_->backend_initialized = false;
  impl_->backend_cache_root.clear();
  if (impl_->backend && impl_->dk_device) impl_->EnsureBackendInitialized();
}

}  // namespace rex::graphics::gta4_deko3d
