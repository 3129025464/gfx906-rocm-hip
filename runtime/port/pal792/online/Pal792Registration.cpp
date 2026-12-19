#include "Pal792Registration.hpp"
#include "platform/context.hpp"
#include "palPlatform.h"
#include <type_traits>
#include <utility>

namespace Pal792Clr {

static_assert(std::is_abstract_v<OnlineDevice>);

namespace {
bool IsSameAdapter(const Pal792DeviceInfo& a, const Pal792DeviceInfo& b) {
  return a.luid_low == b.luid_low && a.luid_high == b.luid_high;
}
}  // namespace

int Session::Open(Pal792GetResources get_resources, std::shared_ptr<Session>& result) {
  if (!get_resources || result) return Pal792BadArgument;
  auto session = std::shared_ptr<Session>(new Session());
  auto& api = session->api_;
  int status = get_resources(1, sizeof(api), &api);
  if (status != Pal792Ok) return status;
  if (!api.open || !api.describe || !api.allocate || !api.write || !api.read ||
      !api.affine || !api.release || !api.close) return Pal792BadArgument;
  uint32_t count = 0;
  status = api.open(&session->handle_, &count);
  if (status != Pal792Ok) return status;
  if (!session->handle_ || !count || count > Pal::MaxDevices) return Pal792BadDevice;
  session->devices_.reserve(count);
  for (uint32_t ordinal = 0; ordinal < count; ++ordinal) {
    Pal792DeviceInfo info{};
    status = api.describe(session->handle_, ordinal, &info);
    if (status != Pal792Ok) return status;
    if (info.vendor_id != 0x1002 || info.device_id != 0x66a1 || info.gfx_stepping != 6 ||
        (!info.luid_low && !info.luid_high) || (!info.cpu_visible_local_bytes && !info.invisible_local_bytes))
      return Pal792BadDevice;
    for (const auto& existing : session->devices_) {
      if (IsSameAdapter(info, existing)) return Pal792BadDevice;
    }
    session->devices_.push_back(info);
  }
  result = std::move(session);
  return Pal792Ok;
}

Session::~Session() {
  if (handle_) {
    const int status = api_.close(handle_);
    if (status != Pal792Ok) LogPrintfError("Unable to close PAL 792 resource session (%d)", status);
  }
}

DeviceSession::DeviceSession(std::shared_ptr<Session> session, uint32_t ordinal)
    : session_(std::move(session)), ordinal_(ordinal) {}

OnlineDevice::OnlineDevice(std::shared_ptr<Session> session, uint32_t ordinal)
    : DeviceSession(std::move(session), ordinal) {}

bool OnlineDevice::InitializeIsa(const amd::Isa& isa) {
  if (!session_ || ordinal_ >= session_->devices().size() || isa_state_ != IsaState::fresh) return false;
  const auto& info = session_->devices()[ordinal_];
  if (isa.versionMajor() != 9 || isa.versionMinor() != 0 ||
      isa.versionStepping() != info.gfx_stepping || !isa.runtimePalSupported()) return false;
  // Device::create can leave its VA cache lock allocated if the map allocation fails.
  // Only a fresh object may retry after that partial initialization.
  isa_state_ = IsaState::attempted;
  if (!amd::Device::create(isa)) return false;
  if (!ValidateComgr()) {
    LogPrintfError("Code object manager initialization failed for PAL device %s", isa.targetId());
    return false;
  }
  isa_state_ = IsaState::ready;
  return true;
}

bool OnlineDevice::Publish(std::unique_ptr<OnlineDevice>& device) {
  if (!device || device->isa_state_ != IsaState::ready || !device->isOnline() || !device->settings_ || !device->context_)
    return false;
  const auto& native = device->session_->devices()[device->ordinal_];
  const auto& info = device->info();
  const auto& members = device->context_->devices();
  if (!(info.type_ & CL_DEVICE_TYPE_GPU) || !info.available_ || !info.globalMemSize_ ||
      info.vendorId_ != native.vendor_id || info.luidLowPart_ != native.luid_low ||
      info.luidHighPart_ != native.luid_high || members.size() != 1 || members.front() != device.get())
    return false;
  for (auto* other : amd::Device::getDevices(CL_DEVICE_TYPE_GPU, false)) {
    if (other->info().luidLowPart_ == native.luid_low && other->info().luidHighPart_ == native.luid_high)
      return false;
  }
  device->registerDevice();
  (void)device.release();
  return true;
}

}  // namespace Pal792Clr
