// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <memory>
#include <string>

namespace hip::ccob {
struct Header {
  size_t size;
  size_t payload_offset;
  size_t decoded_size;
  bool zstd;
  bool find_stream_end;
};

bool readHeader(const void* image, size_t bound, Header& out, std::string& error);
bool decompress(const void* image, Header& header, std::unique_ptr<char[]>& decoded,
                std::string& error);
}  // namespace hip::ccob
