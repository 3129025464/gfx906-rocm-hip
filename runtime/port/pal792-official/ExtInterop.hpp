#pragma once
#include "Pal792Resources.h"
#include <memory>

namespace amd { class Device; }
namespace Pal792Clr::Official {
int ImportExternalBuffer(Pal792Session, uint32_t ordinal, void* handle, bool ntHandle,
                         uint64_t bytes, Pal792Buffer*, uint64_t* address);
struct ExternalSemaphore;
std::shared_ptr<ExternalSemaphore> OpenExternalSemaphore(Pal792Session, uint32_t ordinal,
                                                         void* handle, bool ntHandle, bool timeline);
int SubmitExternalFence(const amd::Device&, const void* handle, uint64_t value, bool signal);
int RunExternalFence(const std::shared_ptr<ExternalSemaphore>&, uint64_t value, bool signal);
}
