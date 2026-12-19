// Build the matching GPUOpen PAL format table against the CLR-facing headers.
#include "core/g_mergedFormatInfo.h"

static_assert(sizeof(Pal::Formats::FormatInfoTable) / sizeof(Pal::Formats::FormatInfo) ==
              static_cast<size_t>(Pal::ChNumFormat::Count));
