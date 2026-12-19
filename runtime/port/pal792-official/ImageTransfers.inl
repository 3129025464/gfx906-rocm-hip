// Image commands use texels for X. Buffer and host rectangles use bytes.
bool imageRect(const Memory& memory, const amd::Coord3D& origin, const amd::Coord3D& pixels,
               amd::BufferRect& rect, amd::Coord3D& bytes) {
  const auto* layout = memory.imageLayout();
  auto* image = memory.owner() ? memory.owner()->asImage() : nullptr;
  if (!image || !layout || layout->shared || layout->sparse) return false;
  amd::Coord3D dims = image->getRegion();
  rect.rowPitch_ = layout->rowPitch;
  rect.slicePitch_ = layout->slicePitch;
  if (image->getType() == CL_MEM_OBJECT_IMAGE1D_ARRAY && (origin[2] || pixels[2] > 1)) {
    // HIP 3D copies address a layered 1D image with Z. OpenCL uses Y.
    dims = {image->getWidth(), 1, image->getHeight()};
  }
  for (unsigned i = 0; i < 3; ++i)
    if (!pixels[i] || origin[i] > dims[i] || pixels[i] > dims[i] - origin[i]) return false;
  rect.start_ = rect.offset(origin[0] * layout->elementBytes, origin[1], origin[2]);
  bytes = {pixels[0] * layout->elementBytes, pixels[1], pixels[2]};
  return true;
}

bool linearRect(size_t start, size_t rowPitch, size_t slicePitch, const amd::Coord3D& bytes,
                amd::BufferRect& rect) {
  rect.start_ = start;
  rect.rowPitch_ = rowPitch ? rowPitch : bytes[0];
  if (!bytes[1] || rect.rowPitch_ < bytes[0] || rect.rowPitch_ > SIZE_MAX / bytes[1]) return false;
  const size_t minimum = rect.rowPitch_ * bytes[1];
  rect.slicePitch_ = slicePitch ? slicePitch : minimum;
  return bytes[2] == 1 || rect.slicePitch_ >= minimum;
}

template<class Move>
int hostImage(Memory& mem, const amd::Coord3D& origin, const amd::Coord3D& pixels, uintptr_t host,
              size_t rowPitch, size_t slicePitch, Move move) {
  amd::BufferRect image, buffer;
  amd::Coord3D bytes{0, 0, 0};
  if (!host || !imageRect(mem, origin, pixels, image, bytes) ||
      !linearRect(0, rowPitch, slicePitch, bytes, buffer)) return Pal792BadArgument;
  return transferRect(image, mem.size(), buffer, SIZE_MAX - host, bytes, move);
}

int transferStatus(cl_int result) {
  if (result == CL_SUCCESS) return Pal792Ok;
  if (result == CL_INVALID_VALUE) return Pal792BadArgument;
  if (result == CL_MEM_OBJECT_ALLOCATION_FAILURE || result == CL_OUT_OF_HOST_MEMORY) return Pal792OutOfMemory;
  return Pal792OperationFailed;
}
int readImage(Memory& image, const amd::Coord3D& o, const amd::Coord3D& n, unsigned char* host,
              size_t row, size_t slice) {
  const auto* layout = image.imageLayout();
  if (layout && layout->shared)
    return transferStatus(layout->shared->transfers->read(layout->baseLevel, o[0], o[1], o[2],
                          n[0], n[1], n[2], host, row, slice));
  return hostImage(image, o, n, reinterpret_cast<uintptr_t>(host), row, slice,
      [&](size_t from, size_t to, size_t bytes) { return image.read(from, host + to, bytes); });
}
int writeImage(Memory& image, const amd::Coord3D& o, const amd::Coord3D& n, const unsigned char* host,
               size_t row, size_t slice) {
  const auto* layout = image.imageLayout();
  if (layout && layout->shared)
    return transferStatus(layout->shared->transfers->write(layout->baseLevel, o[0], o[1], o[2],
                          n[0], n[1], n[2], host, row, slice));
  return hostImage(image, o, n, reinterpret_cast<uintptr_t>(host), row, slice,
      [&](size_t to, size_t from, size_t bytes) { return image.write(to, host + from, bytes); });
}

int copySharedImage(amd::CopyMemoryCommand& cmd, Memory& source, Memory& dest,
                    bool fromImage, bool toImage) {
  const auto& n = cmd.size();
  if (!n[0] || !n[1] || n[2] != 1 || n[0] > SIZE_MAX / sizeof(uint32_t)) return Pal792BadArgument;
  const size_t row = n[0] * sizeof(uint32_t);
  if (n[1] > SIZE_MAX / row) return Pal792BadArgument;
  const size_t byteCount = n[1] * row;
  const amd::Coord3D bytes(row, n[1], 1);
  auto fitsImage = [&](Memory& mem, const amd::Coord3D& origin) {
    auto* array = mem.owner() ? mem.owner()->asImage() : nullptr;
    if (!array || array->getImageFormat().getElementSize() != sizeof(uint32_t)) return false;
    const auto dims = array->getRegion();
    for (unsigned dim = 0; dim < 3; ++dim)
      if (origin[dim] >= dims[dim] || n[dim] > dims[dim] - origin[dim]) return false;
    return true;
  };
  amd::BufferRect src, dst;
  if (fromImage ? !fitsImage(source, cmd.srcOrigin())
                : !linearRect(cmd.srcOrigin()[0], cmd.srcRect().rowPitch_, cmd.srcRect().slicePitch_, bytes, src) ||
                  !rectFits(src, bytes, source.size())) return Pal792BadArgument;
  if (toImage ? !fitsImage(dest, cmd.dstOrigin())
              : !linearRect(cmd.dstOrigin()[0], cmd.dstRect().rowPitch_, cmd.dstRect().slicePitch_, bytes, dst) ||
                !rectFits(dst, bytes, dest.size())) return Pal792BadArgument;

  // D3D12's copy queue can address the tiled resource. Stage the logical rectangle when
  // the other endpoint is on a PAL queue or on a different adapter.
  std::unique_ptr<unsigned char[]> staging(new (std::nothrow) unsigned char[byteCount]);
  if (!staging) return Pal792OutOfMemory;
  int rc = Pal792Ok;
  if (fromImage) rc = readImage(source, cmd.srcOrigin(), n, staging.get(), row, 0);
  else for (size_t y = 0; rc == Pal792Ok && y < n[1]; ++y)
    rc = source.read(src.offset(0, y, 0), staging.get() + y * row, row);
  if (rc != Pal792Ok) return rc;
  if (toImage) return writeImage(dest, cmd.dstOrigin(), n, staging.get(), row, 0);
  for (size_t y = 0; rc == Pal792Ok && y < n[1]; ++y)
    rc = dest.write(dst.offset(0, y, 0), staging.get() + y * row, row);
  return rc;
}

template<class Move>
int copyImage(amd::CopyMemoryCommand& cmd, Memory& source, Memory& destination, Move move) {
  const auto type = cmd.type();
  const bool fromImage = type != CL_COMMAND_COPY_BUFFER_TO_IMAGE;
  const bool toImage = type != CL_COMMAND_COPY_IMAGE_TO_BUFFER;
  if ((fromImage && source.imageLayout() && source.imageLayout()->shared) ||
      (toImage && destination.imageLayout() && destination.imageLayout()->shared))
    return copySharedImage(cmd, source, destination, fromImage, toImage);
  amd::Coord3D fromBytes{0, 0, 0}, toBytes{0, 0, 0};
  amd::BufferRect src, dst;
  if (fromImage && !imageRect(source, cmd.srcOrigin(), cmd.size(), src, fromBytes)) return Pal792BadArgument;
  if (toImage && !imageRect(destination, cmd.dstOrigin(), cmd.size(), dst, toBytes)) return Pal792BadArgument;
  if (fromImage && toImage && fromBytes[0] != toBytes[0]) return Pal792BadArgument;
  const auto& bytes = fromImage ? fromBytes : toBytes;
  if (!fromImage && !linearRect(cmd.srcOrigin()[0], cmd.srcRect().rowPitch_, cmd.srcRect().slicePitch_, bytes, src))
    return Pal792BadArgument;
  if (!toImage && !linearRect(cmd.dstOrigin()[0], cmd.dstRect().rowPitch_, cmd.dstRect().slicePitch_, bytes, dst))
    return Pal792BadArgument;
  return transferRect(src, source.size(), dst, destination.size(), bytes, move);
}
