#pragma once
#include "Pal792Resources.h"

namespace Pal792Clr::Official {
int ReserveGpuVa(Pal792Session, uint32_t ordinal, uint64_t size, uint64_t alignment,
                 Pal792Buffer firstAdapter, uint64_t requestedAddress, Pal792Buffer*, uint64_t*);
int RemapGpuVa(Pal792Session, uint32_t ordinal, Pal792Buffer range, uint64_t rangeOffset,
               Pal792Buffer physical, uint64_t physicalOffset, uint64_t bytes);
uint64_t GpuVaGranularity(Pal792Session, uint32_t ordinal);
}
