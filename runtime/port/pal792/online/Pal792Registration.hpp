#pragma once

#include "Pal792Resources.h"
#include "device/device.hpp"
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Pal792Clr {

// The owning CLR module must outlive this session and the operations table.
class Session final {
 public:
  static int Open(Pal792GetResources get_resources, std::shared_ptr<Session>& result);
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  std::span<const Pal792DeviceInfo> devices() const { return devices_; }
  const Pal792ResourceApi& operations() const { return api_; }
  Pal792Session handle() const { return handle_; }

 private:
  Session() = default;
  Pal792ResourceApi api_{};
  Pal792Session handle_{};
  std::vector<Pal792DeviceInfo> devices_;
};

// The session reference is destroyed after amd::Device and its derived resources.
class DeviceSession {
 protected:
  DeviceSession(std::shared_ptr<Session> session, uint32_t ordinal);
  const std::shared_ptr<Session> session_;
  const uint32_t ordinal_;
};

// Actual allocation, streams, copies and kernel dispatch belong to a concrete
// ROCclr device backend. This base deliberately retains its pure virtual methods.
class OnlineDevice : private DeviceSession, public amd::Device {
 public:
  // Takes ownership only after the existing CLR registration call succeeds.
  // Called during single-threaded CLR startup once for each selected device.
  static bool Publish(std::unique_ptr<OnlineDevice>& device);
  uint32_t ordinal() const { return ordinal_; }

 protected:
  OnlineDevice(std::shared_ptr<Session> session, uint32_t ordinal);
  bool InitializeIsa(const amd::Isa& isa);
  const Session& backend() const { return *session_; }

 private:
  enum class IsaState { fresh, attempted, ready };
  IsaState isa_state_ = IsaState::fresh;
};

}  // namespace Pal792Clr
