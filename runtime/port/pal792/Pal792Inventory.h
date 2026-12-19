#pragma once

#include "palDevice.h"
#include "palPlatform.h"

namespace Pal792 {

// Fields with independently checked offsets in the Windows 23.Q4 device record.
// This is an inventory, not a Pal::DeviceProperties or a compute device handle.
struct DeviceIdentity {
    Pal::uint32 vendor_id, device_id, revision_id;
    Pal::AsicRevision revision;
    Pal::GfxIpLevel gfx_level;
    Pal::uint32 gfx_stepping;
    char name[Pal::MaxDeviceName];
    Pal::uint32 compute_engines, dma_engines;
    Pal::int32 luid_high;
    Pal::uint32 luid_low;
};

Pal::Result InspectDevices(DeviceIdentity (&devices)[Pal::MaxDevices], Pal::uint32& count);

} // namespace Pal792
