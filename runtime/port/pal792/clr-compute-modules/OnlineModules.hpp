#pragma once

#include "Pal792Module.h"
#include <cstdint>

namespace amd {
class Device;
class Kernel;
class Memory;
class NDRangeKernelCommand;
class Program;
namespace device { class Program; }
}

namespace Pal792Clr {
class Session;

amd::device::Program* CreateModuleProgram(amd::Device& device, amd::Program& owner,
                                         const Session& session, uint32_t ordinal);
amd::Memory* WrapGlobal(const amd::Device& device, const Session& session, const Pal792GlobalView& view);
bool CanLaunchModuleKernel(const amd::Device& device, const amd::Kernel& kernel);
void SubmitModuleKernel(const amd::Device& device, amd::NDRangeKernelCommand& command);
bool ResolveKernelBuffer(const amd::Device& device, amd::Memory& owner, uintptr_t pointer,
                         Pal792KernelArg& argument);
}
