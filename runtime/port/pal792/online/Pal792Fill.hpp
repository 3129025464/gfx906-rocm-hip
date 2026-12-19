#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>

namespace Pal792Clr {

// The PAL upload path stages up to 4 MiB per queue submission. Each HIP queue
// owns at most one slab. Small fills do not allocate or acquire the slab lock.
class FillStaging {
 public:
  static constexpr size_t SmallBytes = 16 * 1024;
  static constexpr size_t StageBytes = 4 * 1024 * 1024;

  static bool valid(size_t width, size_t bytes) {
    return width != 0 && width <= 128 && (width & (width - 1)) == 0 && bytes % width == 0;
  }

  template <typename Writer>
  bool write(size_t offset, size_t bytes, const void* pattern, size_t width, Writer&& writer) {
    if (!bytes) return true;
    std::array<unsigned char, SmallBytes> local;
    unsigned char* block = local.data();
    size_t capacity = local.size();
    size_t ready = 0;
    std::unique_lock<std::mutex> lock(mutex_, std::defer_lock);
    if (bytes > local.size()) {
      lock.lock();
      if (!large_) large_.reset(new (std::nothrow) unsigned char[StageBytes]);
      if (large_) {
        block = large_.get();
        capacity = StageBytes;
        if (cachedWidth_ == width && std::memcmp(block, pattern, width) == 0) ready = cachedBytes_;
      } else {
        lock.unlock();  // The bounded stack path remains usable under host-memory pressure.
      }
    }
    const size_t chunkBytes = (std::min)(bytes, capacity);
    if (ready < chunkBytes) {
      if (width == 1) {
        std::memset(block + ready, *static_cast<const unsigned char*>(pattern), chunkBytes - ready);
      } else {
        if (!ready) {
          std::memcpy(block, pattern, width);
          ready = width;
        }
        while (ready < chunkBytes) {
          const size_t add = (std::min)(ready, chunkBytes - ready);
          std::memcpy(block + ready, block, add);
          ready += add;
        }
      }
      if (block != local.data()) {
        cachedWidth_ = width;
        cachedBytes_ = chunkBytes;
      }
    }
    while (bytes) {
      const size_t count = (std::min)(bytes, chunkBytes);
      if (!writer(offset, block, count)) return false;
      offset += count;
      bytes -= count;
    }
    return true;
  }

  template <typename Reader, typename Writer>
  bool copy(size_t from, size_t to, size_t bytes, Reader&& read, Writer&& write) {
    std::array<unsigned char, SmallBytes> local;
    unsigned char* block = local.data();
    size_t capacity = local.size();
    std::unique_lock<std::mutex> lock(mutex_, std::defer_lock);
    if (bytes > local.size()) {
      lock.lock();
      if (!large_) large_.reset(new (std::nothrow) unsigned char[StageBytes]);
      if (large_) {
        block = large_.get();
        capacity = StageBytes;
        // A read changes the slab contents even when the subsequent write fails.
        cachedWidth_ = cachedBytes_ = 0;
      } else {
        lock.unlock();
      }
    }
    while (bytes) {
      const auto chunk = (std::min)(bytes, capacity);
      if (!read(from, block, chunk) || !write(to, block, chunk)) return false;
      from += chunk;
      to += chunk;
      bytes -= chunk;
    }
    return true;
  }

 private:
  std::mutex mutex_;
  std::unique_ptr<unsigned char[]> large_;
  size_t cachedWidth_ = 0;
  size_t cachedBytes_ = 0;
};

}  // namespace Pal792Clr
