#pragma once
#include "Pal792Module.h"

namespace amd { class Device; }
namespace amd::device { class VirtualDevice; }
namespace Pal792Clr::Official {
int PrepareDeviceHeap(const amd::Device& device, uint64_t& address);
int PrepareQueueHostcall(amd::device::VirtualDevice* queue, uint64_t& address);
}
extern "C" int strataPal792LaunchWithHeap(Pal792Session, const Pal792ModuleBatchItem&, uint64_t stack, uint64_t heap);
extern "C" int strataPal792LaunchWithServices(Pal792Session, const Pal792ModuleBatchItem&,
                                             uint64_t stack, uint64_t heap, uint64_t hostcall);
