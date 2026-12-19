#pragma once
#include <hip/hip_runtime_api.h>

// Windows gfx906 port extension to HIP 7.17. Create a single-level R32_UINT
// 2D array one tile high, with width a multiple of 128. Tiles are 128x128
// texels (64 KiB). Bind one tile per hipMemMapArrayAsync on the owning stream.
// Sources are device-local tile pools. Unbound texture reads return zero.
#define hipArraySparse 0x40u
#define hipMemAllocationUsageTilePool 1u
