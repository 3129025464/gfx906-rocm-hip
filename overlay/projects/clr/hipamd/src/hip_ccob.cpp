// SPDX-License-Identifier: MIT
#include "hip_ccob.hpp"

#include <zlib.h>
#include <zstd.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>

namespace hip::ccob {
// CCOB fields are little-endian, as is the Windows AMD64 host. The byte copy
// also permits the unaligned bundle addresses in compiler registration records.
template <typename T> static T readField(const char* field) {
  T value;
  std::memcpy(&value, field, sizeof(value));
  return value;
}

// Pointer-only HIP loaders do not receive a byte count. A PE section or heap
// allocation may span different protections; never read a guard page, an
// adjacent allocation, or an execute-only page looking for a legacy stream end.
static size_t readableExtent(const void* address) {
  auto start = reinterpret_cast<uintptr_t>(address);
  auto current = start;
  void* allocation = nullptr;
  MEMORY_BASIC_INFORMATION region{};
  while (VirtualQuery(reinterpret_cast<const void*>(current), &region, sizeof(region))) {
    if (!allocation) allocation = region.AllocationBase;
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (region.AllocationBase != allocation || region.State != MEM_COMMIT ||
        (region.Protect & PAGE_GUARD) || !(region.Protect & readable)) break;
    const uintptr_t next = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
    if (next <= current) break;
    current = next;
  }
  return current - start;
}

bool readHeader(const void* image, size_t bound, Header& out, std::string& error) {
  const bool pointer_only = bound == (std::numeric_limits<size_t>::max)();
  if (pointer_only) bound = readableExtent(image);
  const auto* data = static_cast<const char*>(image);
  if (bound < 8 || std::memcmp(data, "CCOB", 4) != 0) {
    error = "truncated CCOB header";
    return false;
  }

  // llvm/Object/OffloadBundle.h: v1 stores decoded size, v2 adds a file size,
  // and v3 widens both sizes from 32 to 64 bits.
  const unsigned version = readField<uint16_t>(data + 4);
  const unsigned method = readField<uint16_t>(data + 6);
  const size_t header_bytes = version == 1 ? 20 : version == 2 ? 24 : version == 3 ? 32 : 0;
  if (header_bytes == 0 || bound < header_bytes || method > 1) {
    error = "unknown CCOB version, compression method, or truncated header";
    return false;
  }
  const size_t size = version == 1 ? bound : version == 2 ? readField<uint32_t>(data + 8)
                                                         : readField<uint64_t>(data + 8);
  const size_t decoded = version == 1 ? readField<uint32_t>(data + 8)
                         : version == 2 ? readField<uint32_t>(data + 12)
                                        : readField<uint64_t>(data + 16);
  if (size <= header_bytes || size > bound || !decoded ||
      decoded > static_cast<size_t>(PTRDIFF_MAX)) {
    error = "invalid CCOB file or decoded size";
    return false;
  }
  out = {size, header_bytes, decoded, method == 1, version == 1 && pointer_only};
  return true;
}

bool decompress(const void* image, Header& header, std::unique_ptr<char[]>& decoded,
                std::string& error) {
  const auto* payload = static_cast<const uint8_t*>(image) + header.payload_offset;
  size_t payload_size = header.size - header.payload_offset;
  if (header.zstd) {
    if (header.find_stream_end) {
      const size_t frame = ZSTD_findFrameCompressedSize(payload, payload_size);
      if (ZSTD_isError(frame)) {
        error = ZSTD_getErrorName(frame);
        return false;
      }
      payload_size = frame;
    }
    const auto size = ZSTD_getFrameContentSize(payload, payload_size);
    if (size == ZSTD_CONTENTSIZE_ERROR ||
        (size != ZSTD_CONTENTSIZE_UNKNOWN && size != header.decoded_size)) {
      error = "Zstandard frame size disagrees with CCOB header";
      return false;
    }
  }
  std::unique_ptr<char[]> buffer(new (std::nothrow) char[header.decoded_size]);
  if (!buffer) {
    error = "cannot allocate decoded CCOB";
    return false;
  }
  size_t written = header.decoded_size;
  auto* bytes = reinterpret_cast<uint8_t*>(buffer.get());
  if (header.zstd) {
    written = ZSTD_decompress(bytes, written, payload, payload_size);
    if (ZSTD_isError(written)) {
      error = ZSTD_getErrorName(written);
      return false;
    }
  } else {
    size_t consumed = payload_size;
    const int status = uncompress2_z(bytes, &written, payload, &consumed);
    if (status != Z_OK || (!header.find_stream_end && consumed != payload_size)) {
      error = status == Z_OK ? "extra bytes in zlib payload" : zError(status);
      return false;
    }
    payload_size = consumed;
  }
  if (written != header.decoded_size) {
    error = "decoded length differs from CCOB header";
    return false;
  }
  decoded = std::move(buffer);
  header.size = header.payload_offset + payload_size;
  return true;
}
}  // namespace hip::ccob
