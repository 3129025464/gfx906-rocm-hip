#pragma once

#include <cstdint>

namespace Pal792 {

// Identifies the verified private PAL interface layout, independently of the driver release.
enum class ProviderId { Unknown, LayoutA, LayoutB };
ProviderId ProviderForModule(std::uintptr_t module) noexcept;

} // namespace Pal792
