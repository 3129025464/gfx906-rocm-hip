#include "Image.hpp"
#include "Win32ImageDescriptors.hpp"
#include "platform/context.hpp"
#include "platform/memory.hpp"
// Each project defines a different scope guard macro. Keep the ROCr versions private to its headers.
#pragma push_macro("MAKE_SCOPE_GUARD_HELPER")
#pragma push_macro("MAKE_SCOPE_GUARD")
#undef MAKE_SCOPE_GUARD_HELPER
#undef MAKE_SCOPE_GUARD
#include "image/image_lut_kv.h"
#include "image/gfx9_image_srd.hpp"
#pragma pop_macro("MAKE_SCOPE_GUARD")
#pragma pop_macro("MAKE_SCOPE_GUARD_HELPER")

namespace Pal792Clr::Official {
namespace {
#include "device/rocm/rocimageformats.inl"

struct Gfx9Image : rocr::image::Image {};

bool translate(const amd::Image& source, Gfx9Image& output) {
  auto& desc = output.desc;
  desc.width = source.getWidth();
  desc.height = source.getHeight();
  desc.depth = 1;
  switch (source.getType()) {
    case CL_MEM_OBJECT_IMAGE1D_BUFFER: desc.geometry = HSA_EXT_IMAGE_GEOMETRY_1DB; break;
    case CL_MEM_OBJECT_IMAGE1D: desc.geometry = HSA_EXT_IMAGE_GEOMETRY_1D; break;
    case CL_MEM_OBJECT_IMAGE1D_ARRAY:
      desc.geometry = HSA_EXT_IMAGE_GEOMETRY_1DA;
      desc.array_size = desc.height;
      desc.height = 1;
      break;
    case CL_MEM_OBJECT_IMAGE2D: desc.geometry = HSA_EXT_IMAGE_GEOMETRY_2D; break;
    case CL_MEM_OBJECT_IMAGE2D_ARRAY:
      desc.geometry = HSA_EXT_IMAGE_GEOMETRY_2DA;
      desc.array_size = source.getDepth();
      break;
    case CL_MEM_OBJECT_IMAGE3D:
      desc.geometry = HSA_EXT_IMAGE_GEOMETRY_3D;
      desc.depth = source.getDepth();
      break;
    default: return false;
  }
  const auto& format = source.getImageFormat();
  auto order = std::find_if(std::begin(kChannelOrderMapping), std::end(kChannelOrderMapping),
                            [&](auto v) { return v.cl_channel_order == format.image_channel_order; });
  auto type = std::find_if(std::begin(kChannelTypeMapping), std::end(kChannelTypeMapping),
                           [&](auto v) { return v.cl_channel_type == format.image_channel_data_type; });
  if (order == std::end(kChannelOrderMapping) || type == std::end(kChannelTypeMapping)) return false;
  desc.format.channel_type = type->hsa_channel_type;
  desc.format.channel_order = order->hsa_channel_order;
  return true;
}
}
bool LinearImage::describeShared(const amd::Image& image, unsigned first, unsigned count) {
  Gfx9Image hardware;
  if (!shared || !shared->views || !translate(image, hardware) || !count ||
      first >= levels || count > levels - first ||
      image.getImageFormat().image_channel_order != CL_R ||
      image.getImageFormat().image_channel_data_type != CL_UNSIGNED_INT32) return false;
  if (shared->views->describe(first, count, false, descriptor.data()) != CL_SUCCESS) return false;
  elementBytes = sizeof(uint32_t);
  baseLevel = first;
  shared->levelCount = count;
  // AMD's image builtins consume these four ROCr metadata dwords after the hardware SRD.
  descriptor[8] = hardware.desc.format.channel_type;
  descriptor[9] = hardware.desc.format.channel_order;
  descriptor[10] = static_cast<uint32_t>(image.getWidth());
  descriptor[11] = levels;
  shared->surface = descriptor;
  // Storage views name exactly one mip.
  shared->surfaceAvailable = count == 1 &&
      shared->views->describe(first, 1, true, shared->surface.data()) == CL_SUCCESS;
  return true;
}
bool LinearImage::describe(const amd::Image& image, size_t inheritedPitch) {
  Gfx9Image hardware;
  if (!translate(image, hardware)) return false;
  const auto& d = hardware.desc;
  const rocr::image::ImageLutKv formats;
  const auto format = formats.MapFormat(d.format, d.geometry);
  elementBytes = format.element_size;
  if (!format.cap || !elementBytes || elementBytes != image.getImageFormat().getElementSize() ||
      !d.width || d.width > formats.GetMaxWidth(d.geometry) || !d.height || d.height > formats.GetMaxHeight(d.geometry) ||
      !d.depth || d.depth > formats.GetMaxDepth(d.geometry) || d.array_size > formats.GetMaxArraySize(d.geometry)) return false;
  const size_t rowBytes = d.width * elementBytes;
  const bool buffer = d.geometry == HSA_EXT_IMAGE_GEOMETRY_1DB;
  // AddrLib GFX9 linear: every mip of a slice uses the same 256-byte-aligned row pitch.
  rowPitch = inheritedPitch ? inheritedPitch : (buffer ? rowBytes : (rowBytes + 255) & ~size_t(255));
  if (rowPitch < rowBytes || rowPitch % elementBytes || (buffer ? rowBytes > UINT32_MAX :
      (rowPitch % 256 || rowPitch / elementBytes > (1u << SQ_IMG_RSRC_WORD4_PITCH_SIZE)))) return false;
  levels = (std::max)(image.getMipLevels(), 1u);
  if (levels > levelOffsets.size() || (buffer && (levels > 1 || rowPitch != rowBytes))) return false;
  size_t mipHeight = d.height;
  slicePitch = 0;
  for (uint32_t i = 0; i < levels; ++i) {
    levelOffsets[i] = slicePitch;
    slicePitch += rowPitch * mipHeight;
    // Gfx9Lib::ComputeSurfaceLinearPadding uses AddrLib RoundHalf, including for NPOT images.
    mipHeight = (mipHeight >> 1) + (mipHeight & 1);
  }
  bytes = slicePitch * (std::max)(d.depth, (std::max)(d.array_size, size_t(1)));
  lastByte = bytes - rowPitch + rowBytes;
  return true;
}
bool LinearImage::bind(const amd::Image& image, uint64_t address) {
  Gfx9Image hardware;
  if (!address || (address >> 48) || !translate(image, hardware)) return false;
  const auto& d = hardware.desc;
  if (d.geometry != HSA_EXT_IMAGE_GEOMETRY_1DB && (address & 255)) return false;
  const rocr::image::ImageLutKv formats;
  rocr::image::FillAiImageSrd(hardware, formats.MapFormat(d.format, d.geometry),
      reinterpret_cast<const void*>(address), formats.MapSwizzle(d.format.channel_order),
      formats.MapGeometry(d.geometry), sparse ? ADDR_SW_64KB_S_T : ADDR_SW_LINEAR, static_cast<uint32_t>(rowPitch / elementBytes), slicePitch);
  static_assert(sizeof(hardware.srd) == sizeof(descriptor));
  std::memcpy(descriptor.data(), hardware.srd, sizeof(descriptor));
  if (levels > 1) setMipRange(0, levels - 1);
  return true;
}
void LinearImage::setMipRange(uint32_t first, uint32_t last) {
  // GFX9 ImageManagerAi::PopulateMipmapSrd and PopulateMipLevelSrd use the parent base and extent.
  rocr::image::sq_img_rsrc_word3_u w3{};
  rocr::image::sq_img_rsrc_word5_u w5{};
  w3.val = descriptor[3];
  w5.val = descriptor[5];
  w3.f.base_level = first;
  w3.f.last_level = last;
  w5.f.max_mip = levels - 1;
  descriptor[3] = w3.val;
  descriptor[5] = w5.val;
  descriptor[11] = levels;
}
bool LinearImage::selectLevel(const amd::Image& image, const LinearImage& parent, size_t& offset) {
  Gfx9Image hardware;
  if (!translate(image, hardware) || elementBytes != parent.elementBytes) return false;
  const uint32_t first = parent.baseLevel + image.getBaseMipLevel();
  if (first >= parent.levels || levels > parent.levels - first) return false;
  const uint32_t last = first + levels - 1;
  offset = parent.levelOffsets[first] - parent.levelOffsets[parent.baseLevel];
  const auto& d = hardware.desc;
  const size_t slices = (std::max)(d.depth, (std::max)(d.array_size, size_t(1)));
  slicePitch = parent.slicePitch;
  bytes = (slices - 1) * slicePitch + rowPitch * d.height;
  lastByte = bytes - rowPitch + d.width * elementBytes;
  levels = parent.levels;
  baseLevel = first;
  levelOffsets = parent.levelOffsets;
  // Keep the new view's number format/channel swizzle. Use the parent's dimensions, base, and pitch.
  descriptor[0] = parent.descriptor[0];
  rocr::image::sq_img_rsrc_word1_u w1{}, p1{};
  w1.val = descriptor[1];
  p1.val = parent.descriptor[1];
  w1.f.base_address_hi = p1.f.base_address_hi;
  descriptor[1] = w1.val;
  descriptor[2] = parent.descriptor[2];
  rocr::image::sq_img_rsrc_word4_u w4{}, p4{};
  w4.val = descriptor[4];
  p4.val = parent.descriptor[4];
  w4.f.depth = p4.f.depth;
  w4.f.pitch = p4.f.pitch;
  descriptor[4] = w4.val;
  descriptor[10] = parent.descriptor[10];
  setMipRange(first, last);
  return true;
}
}
