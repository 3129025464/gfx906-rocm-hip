#include "OnlineModules.hpp"
#include "Pal792Registration.hpp"
#include "device/devkernel.hpp"
#include "device/devprogram.hpp"
#include "platform/command.hpp"
#include "platform/kernel.hpp"
#include "platform/memory.hpp"
#include "platform/program.hpp"
#include "utils/flags.hpp"
#include "KernelHostTiming.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace Pal792Clr {
namespace {
class ResidentKernel final : public amd::device::Kernel {
 public:
  ResidentKernel(const amd::Device& device, const std::string& name,
                 const amd::device::Program& program, const Session& session,
                 const Pal792ModuleApiV2& api, Pal792Function function, uint32_t ordinal)
      : Kernel(device, name, program), session_(session), api_(api), function_(function), ordinal_(ordinal),
        trace_op_(WaitFlagTrace::Select(name)) {}

  bool Initialize(bool uniform, bool internal) {
    if (!GetAttrCodePropMetadata() || !signature_) return false;
    if (codeObjectVer() < 5) setUniformWorkGroupSize(uniform);
    setInternalKernelFlag(internal);
    auto& info = workGroupInfo_;
    const auto& device_info = dev_.info();
    info.size_ = (std::min)(info.size_, device_info.maxWorkGroupSize_);
    info.wavefrontSize_ = device_info.wavefrontWidth_;
    info.preferredSizeMultiple_ = info.wavefrontSize_;
    info.localMemSize_ = info.usedLDSSize_ = WorkgroupGroupSegmentByteSize();
    info.availableLDSSize_ = device_info.localMemSizePerCU_;
    info.maxDynamicSharedSizeBytes_ = info.availableLDSSize_ - (std::min)(info.localMemSize_, info.availableLDSSize_);
    info.maxOccupancyPerCu_ = 0;
    return info.size_ != 0;
  }

  bool canDispatch() const { return function_ != 0; }

  int Launch(const amd::NDRangeKernelCommand& cmd) const {
    if (!canDispatch()) return Pal792UnsupportedKernel;
    const auto& sizes = cmd.sizes();
    const auto& sig = signature();
    if ((sig.numParameters() && !cmd.parameters()) || !sizes.dimensions() || sizes.dimensions() > 3 ||
        cmd.cooperativeGroups() || cmd.cooperativeMultiDeviceGroups()) return Pal792BadArgument;
    Pal792LaunchGeometry geometry{static_cast<uint32_t>(sizes.dimensions()), {1, 1, 1}, {1, 1, 1}, cmd.sharedMemBytes()};
    for (unsigned i = 0; i < geometry.dimensions; ++i) {
      if (!sizes.global()[i] || sizes.global()[i] > UINT32_MAX || !sizes.local()[i] ||
          sizes.local()[i] > UINT16_MAX || sizes.offset()[i]) return Pal792BadArgument;
      geometry.grid[i] = static_cast<uint32_t>(sizes.global()[i]);
      geometry.block[i] = static_cast<uint16_t>(sizes.local()[i]);
    }
    // All current Strata kernels fit inline. Larger signatures use metadata-sized storage.
    std::array<Pal792KernelArg, 24> inline_args{};
    std::unique_ptr<Pal792KernelArg[]> overflow;
    auto* args = inline_args.data();
    if (sig.numParameters() > inline_args.size()) {
      if (sig.numParameters() > 512) return Pal792UnsupportedKernel;
      overflow.reset(new (std::nothrow) Pal792KernelArg[sig.numParameters()]{});
      if (!overflow) return Pal792OutOfMemory;
      args = overflow.get();
    }
    const auto data = cmd.parameters();
    const auto memories = sig.numMemories() ? reinterpret_cast<amd::Memory* const*>(
        data + cmd.kernel().parameters().memoryObjOffset()) : nullptr;
    for (uint32_t i = 0; i < sig.numParameters(); ++i) {
      const auto& desc = sig.at(i);
      if (desc.offset_ > sig.paramsSize() || desc.size_ > sig.paramsSize() - desc.offset_) return Pal792BadArgument;
      const auto field = data + desc.offset_;
      auto& arg = args[i];
      if (desc.type_ != T_POINTER) {
        arg.value = field;
        arg.value_bytes = desc.size_;
        continue;
      }
      if (desc.size_ != sizeof(uintptr_t) || desc.addressQualifier_ == CL_KERNEL_ARG_ADDRESS_LOCAL ||
          desc.info_.arrayIndex_ >= sig.numMemories()) return Pal792BadArgument;
      uintptr_t pointer{};
      std::memcpy(&pointer, field, sizeof(pointer));
      if (!pointer) continue;
      auto* owner = memories[desc.info_.arrayIndex_];
      if (!owner || !ResolveKernelBuffer(dev_, *owner, pointer, arg)) return Pal792BadArgument;
    }
    const auto submit = [&] { return api_.launch(session_.handle(), function_, &geometry, args, sig.numParameters()); };
    auto* const timing = KernelHostTiming::Get();
    if (!timing && trace_op_ == WaitFlagTrace::Op::None) return submit();
    const auto trace = PrepareWaitTrace(data, memories, args);
    return trace.Measure(ordinal_, dev_.index(), submit, [&](auto begin, auto end, int status) {
      if (timing) timing->Record(timing_slot_, ordinal_, name(), begin, end, status);
    });
  }

 private:
  WaitFlagTrace PrepareWaitTrace(const void* data, amd::Memory* const* memories, const Pal792KernelArg* args) const {
    using Op = WaitFlagTrace::Op;
    WaitFlagTrace trace{trace_op_};
    if (trace_op_ == Op::None) return trace;
    const auto& sig = signature();
    const bool wait = trace_op_ == Op::Wait;
    const unsigned flag_index = wait ? 0u : 8u;
    const bool has_target = trace_op_ != Op::IncrementSeq;
    if (sig.numParameters() != flag_index + 1u + static_cast<unsigned>(has_target)) return trace;
    const auto& desc = sig.at(flag_index);
    if (desc.type_ != T_POINTER || desc.size_ != sizeof(uintptr_t) || !memories ||
        desc.info_.arrayIndex_ >= sig.numMemories()) return trace;
    if (has_target) {
      const auto& target = args[flag_index + 1];
      if (!target.value || target.value_bytes != sizeof(uint32_t)) return trace;
      std::memcpy(&trace.want.value, target.value, sizeof(trace.want.value));
      trace.want.unavailable = nullptr;
    }
    uintptr_t argument{};
    std::memcpy(&argument, static_cast<const unsigned char*>(data) + desc.offset_, sizeof(argument));
    trace.word = WaitFlagTrace::Word::Resolve(argument, 0, 0, 0, 0);
    if (!argument) return trace;
    // The normal argument loop has already verified this exact PAL allocation and its MemObjMap range.
    auto* owner = memories[desc.info_.arrayIndex_];
    auto* allocation = owner ? owner->getDeviceMemory(dev_, false) : nullptr;
    if (!allocation || allocation->owner() != owner) return trace;
    const uintptr_t gpu_base = static_cast<uintptr_t>(allocation->virtualAddress());
    uintptr_t host_base{};
    const auto flags = owner->getMemFlags();
    if (allocation->isHostMemDirectAccess() && owner->getType() == CL_MEM_OBJECT_BUFFER && !owner->parent() &&
        !(flags & ROCCLR_MEM_IO_MEMORY)) {
      if ((flags & CL_MEM_USE_HOST_PTR) && allocation->isHostMemoryRegistered()) {
        host_base = reinterpret_cast<uintptr_t>(owner->getHostMem()); // Allocation::PinHost
      } else if (!(flags & CL_MEM_USE_HOST_PTR) && (flags & CL_MEM_SVM_FINE_GRAIN_BUFFER) &&
                 !allocation->isHostMemoryRegistered() && reinterpret_cast<uintptr_t>(owner->getSvmPtr()) == gpu_base) {
        host_base = gpu_base; // Allocation::AllocateHost, including an adapter sharing the root SVM VA
      }
    }
    trace.word = WaitFlagTrace::Word::Resolve(argument, gpu_base, host_base,
                      (std::min)(owner->getSize(), allocation->size()), args[flag_index].span);
    return trace;
  }

  const Session& session_;
  const Pal792ModuleApiV2& api_;
  Pal792Function function_;
  const uint32_t ordinal_;
  const WaitFlagTrace::Op trace_op_;
  mutable size_t timing_slot_{};
};

class ModuleProgram final : public amd::device::Program {
 public:
  ModuleProgram(amd::Device& device, amd::Program& owner, const Session& session, uint32_t ordinal)
      : Program(device, owner), session_(session), ordinal_(ordinal) {
    isHIP_ = true;
  }
  ~ModuleProgram() override {
    if (handle_) {
      const int status = api_.v1.unload(session_.handle(), handle_);
      if (status != Pal792Ok) LogPrintfError("PAL 792 module unload returned %d", status);
    }
    releaseClBinary();
  }

 protected:
  bool createBinary(amd::option::Options*) override { return false; }
  bool createKernels(void* image, size_t bytes, bool uniform, bool internal) override {
    if (!isHIP() || handle_) return false;
    int status = strataPal792GetModuleInterface(2, sizeof(api_), &api_.v1);
    if (status == Pal792Ok) status = api_.v1.load(session_.handle(), ordinal_, image, bytes, &handle_);
    if (status != Pal792Ok) {
      buildLog_ += "PAL 792 module load returned " + std::to_string(status) + "\n";
      return false;
    }
    if (!FindGlobalVarSize(image, bytes)) return false;
    for (const auto& [name, metadata] : kernelMetadataMap_) {
      Pal792Function function{};
      status = api_.v1.function(session_.handle(), handle_, name.c_str(), &function);
      if (status == Pal792UnknownKernel) continue;
      if (status != Pal792Ok && status != Pal792UnsupportedKernel) {
        buildLog_ += "PAL 792 function lookup failed for " + name + ": " + std::to_string(status) + "\n";
        return false;
      }
      auto kernel = std::make_unique<ResidentKernel>(device(), name, *this, session_, api_, function, ordinal_);
      if (!kernel->Initialize(uniform, internal)) {
        buildLog_ += "PAL 792 kernel signature unavailable for " + name + "\n";
        return false;
      }
      addKernel(kernel.get());
      kernel.release();
    }
    return !kernels().empty();
  }
  bool setKernels(void* image, size_t bytes, amd::Os::FileDesc, size_t, std::string) override {
    const auto original = binary();
    return handle_ && !kernels().empty() && image == original.first && bytes == original.second;
  }
  bool createGlobalVarObj(amd::Memory** owner, void** address, size_t* bytes, const char* name) const override {
    if (!owner || !address || !bytes || !name || !handle_) return false;
    *owner = nullptr;
    *address = nullptr;
    *bytes = 0;
    Pal792GlobalView view{};
    if (strataPal792RetainGlobal(session_.handle(), handle_, name, &view) != Pal792Ok) return false;
    *owner = WrapGlobal(device(), session_, view);
    if (!*owner) {
      session_.operations().release(session_.handle(), view.buffer);
      return false;
    }
    *address = reinterpret_cast<void*>(view.gpu_address);
    *bytes = static_cast<size_t>(view.bytes);
    return true;
  }

 private:
  const Session& session_;
  uint32_t ordinal_;
  Pal792ModuleApiV2 api_{};
  Pal792Program handle_ = 0;
};
}  // namespace

amd::device::Program* CreateModuleProgram(amd::Device& device, amd::Program& owner,
                                         const Session& session, uint32_t ordinal) {
  // hipModuleLoadData wraps a precompiled code object in a Binary program.
  if (owner.language() != amd::Program::HIP &&
      !(owner.language() == amd::Program::Binary && amd::IS_HIP)) return nullptr;
  return new ModuleProgram(device, owner, session, ordinal);
}

bool CanLaunchModuleKernel(const amd::Device& device, const amd::Kernel& kernel) {
  const auto* resident = dynamic_cast<const ResidentKernel*>(kernel.getDeviceKernel(device));
  if (resident && !resident->canDispatch()) {
    LogPrintfError("PAL 792 kernel %s requires an unsupported dispatch capability", kernel.name().c_str());
  }
  return resident && resident->canDispatch();
}

void SubmitModuleKernel(const amd::Device& device, amd::NDRangeKernelCommand& command) {
  const auto* kernel = dynamic_cast<const ResidentKernel*>(command.kernel().getDeviceKernel(device));
  const int status = kernel ? kernel->Launch(command) : Pal792UnknownKernel;
  if (status != Pal792Ok) {
    LogPrintfError("PAL 792 launch of %s returned %d", command.kernel().name().c_str(), status);
    command.setStatus(status == Pal792UnsupportedKernel ? CL_INVALID_OPERATION :
                      status == Pal792BadArgument ? CL_INVALID_KERNEL_ARGS : CL_OUT_OF_RESOURCES);
  }
}
}  // namespace Pal792Clr
