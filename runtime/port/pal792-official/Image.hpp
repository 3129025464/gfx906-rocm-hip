#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace amd { class Image; }
namespace Pal792Clr::Official {
class Win32ImageDescriptors;
class Win32SharedImage;
struct SparseImageState;
struct SharedImageView {
  std::shared_ptr<Win32ImageDescriptors> views;
  std::shared_ptr<Win32SharedImage> transfers;
  alignas(16) std::array<uint32_t, 12> surface{};
  unsigned levelCount{};
  bool surfaceAvailable{};
};
struct LinearImage {
  alignas(16) std::array<uint32_t, 12> descriptor{};
  size_t elementBytes{}, rowPitch{}, slicePitch{}, bytes{}, lastByte{};
  std::array<size_t, 16> levelOffsets{};
  uint32_t levels{1}, baseLevel{};
  std::unique_ptr<SharedImageView> shared;
  std::shared_ptr<SparseImageState> sparse;
  bool describeShared(const amd::Image&, unsigned firstLevel, unsigned levelCount);
  bool describe(const amd::Image& image, size_t inheritedPitch = 0);
  bool bind(const amd::Image& image, uint64_t address);
  bool selectLevel(const amd::Image& image, const LinearImage& parent, size_t& offset);
  void setMipRange(uint32_t first, uint32_t last);
};
}
