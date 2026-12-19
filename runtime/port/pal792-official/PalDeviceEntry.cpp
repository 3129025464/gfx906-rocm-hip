// ROCclr's Windows PAL device entry points for the gfx906 engine.
#include "Pal792Online.hpp"
#include "device/device.hpp"
#include "utils/flags.hpp"
#include "utils/debug.hpp"

bool PalDeviceLoad() {
  if (AMD_DIRECT_DISPATCH) {
    LogError("The gfx906 PAL backend requires queued dispatch");
    return false;
  }
  const char* visible = amd::IS_HIP
      ? (HIP_VISIBLE_DEVICES[0] ? HIP_VISIBLE_DEVICES : CUDA_VISIBLE_DEVICES)
      : GPU_DEVICE_ORDINAL;
  return Pal792Clr::RegisterOnlineDevices(visible);
}

void PalDeviceUnload() {
  // ROCclr destroys the published devices first. Their shared Session owns the PAL handles.
}
