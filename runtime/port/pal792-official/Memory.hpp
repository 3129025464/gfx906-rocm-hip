#pragma once
#include "Pal792Registration.hpp"
#include "OnlineModules.hpp"
#include "Image.hpp"
#include <memory>
#include <mutex>

namespace Pal792Clr::Official {
struct ManagedPolicy;
std::mutex& vmmMutex();
cl_int mapQueueVmm(const amd::Device&, void*, size_t, amd::Memory*, bool track);
class Memory final : public amd::device::Memory {
 public:
  static Memory* Create(const amd::Device&, const Session&, uint32_t ordinal, amd::Memory&);
  static Memory* CreatePrivate(const Session&, uint32_t ordinal, size_t bytes, size_t alignment);
  static Memory* CreateView(amd::Memory&, const Memory&);
  static Memory* CreateImage(amd::Image&, const Session&, uint32_t ordinal, const Memory* parent);
  static Memory* CreateSharedImage(amd::Image&, const Session&, uint32_t ordinal, const Memory* parent);
  const LinearImage* imageLayout() const { return image_.get(); }
  const address cpuSrd() const override {
    return image_ ? reinterpret_cast<address>(image_->descriptor.data()) : nullptr;
  }
  static Memory* AdoptGlobal(amd::Memory&, const Session&, const Pal792GlobalView&);
  static Memory* On(amd::Memory&, const amd::Device&);
  static Memory* ForTransfer(amd::Memory&, const amd::Device&);
  static bool AdviseManaged(const void*, size_t, amd::MemoryAdvice, const amd::Device&, int location);
  static bool QueryManaged(void**, size_t*, int*, size_t, const void*, size_t);
  static bool PrefetchManaged(const void*, size_t, const amd::Device* target, int location);
  bool contains(size_t offset, size_t length) const { return offset <= size() && length <= size() - offset; }
  int read(size_t offset, void* data, size_t bytes) const;
  int write(size_t offset, const void* data, size_t bytes) const;
  int copyTo(Memory& dst, size_t from, size_t to, size_t bytes) const;
  Pal792Session sessionHandle() const { return record_->session.handle(); }
  uint32_t ordinal() const { return record_->ordinal; }
  Pal792Buffer handle() const { return record_->id; }
  uint64_t offset() const { return offset_; }
  bool direct() const { return host_ != nullptr; }
  bool pinSystemMemory(void*, size_t) override { return false; }
  uint64_t virtualAddress() const override { return address_; }
  uint64_t originalDeviceAddress() const override { return address_; }
 private:
  struct Record {
    explicit Record(const Session& session) : session(session) {}
    ~Record();
    bool reserveAdapterVa(uint64_t address, uint64_t size);
    const Session& session;
    Pal792Buffer id = 0;
    uint32_t ordinal = 0;
    uint32_t vaAdapter = 0;
    uint64_t vaBase = 0, vaSize = 0;
    // All adapter views keep the first native mapping alive until after theirs is destroyed.
    std::shared_ptr<Record> root;
  };
  explicit Memory(amd::Memory& owner, std::shared_ptr<Record> record) : amd::device::Memory(owner), record_(std::move(record)) {}
  Memory(size_t bytes, std::shared_ptr<Record> record) : amd::device::Memory(bytes), record_(std::move(record)) {}
  bool isVaRange() const { return owner() && (owner()->getMemFlags() & CL_MEM_VA_RANGE_AMD); }
  std::shared_ptr<Record> record_;
  // Only the first device view owns range policy for the shared host allocation.
  std::shared_ptr<ManagedPolicy> managedPolicy_;
  std::unique_ptr<LinearImage> image_;
  uint64_t address_ = 0, offset_ = 0;
  unsigned char* host_ = nullptr;
};

void* AllocateSvm(const amd::Device&, amd::Context&, size_t bytes, size_t alignment, cl_svm_mem_flags flags, void* existing);
void FreeSvm(void* address);
amd::device::VirtualDevice* CreateQueue(amd::Device&);
}
