"""Build-tree-only overlays for the pinned ROCclr HostQueue and Win32 PAL module encoder."""
import hashlib
import sys
from pathlib import Path


def read_pinned(path, expected):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f'Pinned source changed: {path}')
    return data.decode('utf-8').replace('\r\n', '\n')


def replace_one(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f'Expected one exact source anchor: {old!r}')
    return text.replace(old, new)


def update(path, data):
    payload = data.encode('utf-8')
    if not path.is_file() or path.read_bytes() != payload:
        path.write_bytes(payload)


def prepare(queue, module, resources, out):
    out.mkdir(parents=True, exist_ok=True)
    source = read_pinned(queue, '6f4253d473061a352b0a0c0885ccb8424a75ff9318fb115977b51f0d243d6aa2')
    source = replace_one(source, '#include "commandqueue.hpp"', '#include "platform/commandqueue.hpp"\n#include "Batch.hpp"')
    source = replace_one(source, '  Command* tail = NULL;\n  while (true)',
                         '  Command* tail = NULL;\n  Command* pending = nullptr;\n  while (true)')
    source = replace_one(source, '    Command* command = queue_.dequeue();',
                         '    Command* command = pending ? pending : queue_.dequeue();\n    pending = nullptr;')
    source = replace_one(source, '    command->retain();\n\n    // Process the command',
                         '#include "BatchDrain.inl"\n    command->retain();\n\n    // Process the command')
    source = replace_one(source, 'dependencyFailed |= !it->awaitCompletion();',
                         'dependencyFailed |= !command->awaitDependency(*it);')
    # Preserve the pinned upstream finish/retention implementation for implicit waits.
    # Explicit HIP synchronization uses its existing cleanup after an in-order error marker.
    source = replace_one(source, 'void HostQueue::finish(bool cpu_wait) {',
                         '#include "StreamFinish.inl"\nvoid HostQueue::finishImpl(bool cpu_wait, cl_int* status) {')
    source = replace_one(source, '    if (command == nullptr) {\n      ClPrint(LOG_DEBUG, LOG_CMD, "No command awaiting',
                         '    if (command == nullptr && (!status || streamErrors_.read(false) == CL_SUCCESS)) {\n      ClPrint(LOG_DEBUG, LOG_CMD, "No command awaiting')
    source = replace_one(source, '  if (nullptr == command || (batchSize != 0)|| vdev()->isFenceDirty()) {',
                         '  if (status || nullptr == command || (batchSize != 0) || vdev()->isFenceDirty()) {')
    source = replace_one(source, '    command = new Marker(*this, false, nullWaitList, nullptr, batchSize < minBatchSize);',
                         '    command = status ? static_cast<Command*>(new StreamErrorMarker(*this))\n'
                         '                     : new Marker(*this, false, nullWaitList, nullptr, batchSize < minBatchSize);')
    source = replace_one(source, '    if (command == NULL) {\n      return;\n    }\n    command->enqueue();',
                         '    if (command == NULL) {\n      if (status) *status = CL_OUT_OF_HOST_MEMORY;\n      return;\n    }\n    command->enqueue();')
    source = replace_one(source, '  if (cpu_wait || !device().IsHwEventReady(', '  if (status || cpu_wait || !device().IsHwEventReady(')
    source = replace_one(source, '    command->awaitCompletion();\n  }\n  if (IS_HIP)',
                         '    bool completed = command->awaitCompletion();\n'
                         '    if (status) *status = completed ? static_cast<StreamErrorMarker*>(command)->result()\n'
                         '                                    : (command->status() < CL_COMPLETE ? command->status() : CL_OUT_OF_RESOURCES);\n  }\n  if (IS_HIP)')
    source = replace_one(source, '    command->awaitCompletion();\n  }\n}\n\n#include "StreamFinish.inl"',
                         '    command->awaitCompletion();\n  }\n'
                         '  if (command->status() < CL_COMPLETE) streamErrors_.acknowledge(command->status(), command->streamErrorGeneration_);\n'
                         '}\n\n#include "StreamFinish.inl"')
    update(out/'commandqueue.cpp', source)

    source = read_pinned(module, 'dda8ec09b02d420f426111d31f4d5fc5b8395b9b1854bd34da386540d36e2fba')
    source = replace_one(source, '    info.maxOccupancyPerCu_ = 0;',
                         '    info.kernelMaxDynamicSharedSizeBytes_ = info.maxDynamicSharedSizeBytes_;\n'
                         '    info.maxOccupancyPerCu_ = 0;')
    source = replace_one(source, '#include "KernelHostTiming.hpp"',
                         '#include "KernelHostTiming.hpp"\n#include "Batch.hpp"\n#include "BatchSymbols.hpp"\n#include "Memory.hpp"\n#include "DeviceHeap.hpp"\n#include "platform/commandqueue.hpp"\n#include <atomic>\n#include <cstdio>')
    source = replace_one(source, '    setInternalKernelFlag(internal);',
                         '    setInternalKernelFlag(internal);\n'
                         '    for (uint32_t i = signature().numParameters(); i < signature().numParametersAll(); ++i) {\n'
                         '      const auto kind = signature().at(i).info_.oclObject_;\n'
                         '      if (kind == amd::KernelParameterDescriptor::HiddenHeap) needsHeap_ = true;\n'
                         '      if (kind == amd::KernelParameterDescriptor::HiddenHostcallBuffer) needsHostcall_ = true;\n    }')
    start = '  int Launch(const amd::NDRangeKernelCommand& cmd) const {'
    stop = ' private:\n  WaitFlagTrace PrepareWaitTrace'
    if source.count(start) != 1 or source.count(stop) != 1:
        raise ValueError('Unexpected ResidentKernel layout')
    source = source[:source.index(start)] + '#include "KernelLaunch.inl"\n\n' + source[source.index(stop):]
    source = replace_one(source, '    for (const auto& [name, metadata] : kernelMetadataMap_)',
                         '    const bool batchImage = Official::auditedBatchImage(image, bytes);\n    for (const auto& [name, metadata] : kernelMetadataMap_)')
    source = replace_one(source, '      if (!kernel->Initialize(uniform, internal))',
                         '      kernel->batchSafe_ = batchImage && Official::auditedBatchSymbol(name);\n      if (!kernel->Initialize(uniform, internal))')
    source = replace_one(source, '}  // namespace Pal792Clr', '#include "BatchSubmission.inl"\n}  // namespace Pal792Clr')
    update(out/'OnlineModules.cpp', source)

    source = read_pinned(resources, 'c2bdc1f536c6f939966e5f67c7898d782c52ade74b262115c3aa1db9b7f2c6a7')
    start = 'extern "C" int strataPal792CopyDeviceBuffers('
    stop = 'extern "C" int strataPal792QueryComputeProperties('
    if source.count(start) != 1 or source.count(stop) != 1:
        raise ValueError('Unexpected raw PAL copy entry points')
    source = source[:source.index(start)] + '#include "DeviceCopy.inl"\n\n' + source[source.index(stop):]
    source = replace_one(source, '    uint32_t references{1};',
                         '    uint8_t svmPairFlags{};\n    bool svmPeer{};\n    bool clientVram{};\n    uint32_t references{1};')
    source = replace_one(source, '    uint64_t gpu_va{}, requested{}, visible_charge{};',
                         '    uint64_t gpu_va{}, requested{}, visible_charge{}, allocation_size{};')
    source = replace_one(source, 'struct ResourceDevice {',
                         'struct ResourceDevice {\n    std::array<int8_t, Pal::MaxDevices> peerReadAccess{};')
    source = replace_one(source, '        *gpu_va = entry->second.gpu_va;',
                         '        entry->second.clientVram = true;\n        *gpu_va = entry->second.gpu_va;')
    source = replace_one(source, '    buffer.requested = requested;\n    buffer.device_index = ordinal;',
                         '    buffer.requested = requested;\n    buffer.allocation_size = physical_size;\n    buffer.device_index = ordinal;')
    source = replace_one(source, 'struct ResourceState {', '#include "HostPairTypes.inl"\nstruct ResourceState {\n    std::array<NativeHostPair, 4> hostPairs{};\n    std::shared_mutex hostcallRegistry;\n    unsigned activeHostcallLaunches{};')
    source = replace_one(source, '    std::map<Pal792Buffer, ResourceBuffer> buffers;',
                         '    std::map<Pal792Buffer, ResourceBuffer> buffers;\n'
                         '    std::array<ResourceBuffer, Pal::MaxDevices * 128> clientFree{};\n'
                         '    std::array<uint64_t, Pal::MaxDevices> clientFreeBytes{};\n'
                         '    size_t clientFreeCount{};')
    source = replace_one(source, 'int AllocateResource(Pal792Session session', '#include "HostcallLock.inl"\nint AllocateResource(Pal792Session session')
    source = replace_one(source, 'if (!out || !gpu_va || !bytes) return Pal792BadArgument;\n    return WithSession(session,', 'if (!out || !gpu_va || !bytes) return Pal792BadArgument;\n    return WithAllocationSession(session,')
    source = replace_one(source, 'return ReleaseWithSession(session, [&](ResourceState& state) { return ReleaseBufferLocked(state, id); });', 'if (RtlDllShutdownInProgress()) return Pal792Ok;\n    return WithAllocationSession(session, [&](ResourceState& state) { return ReleaseBufferLocked(state, id); });')
    source = replace_one(source, 'dev.visible_client_bytes -= buffer.visible_charge;', 'if (buffer.visible_charge) dev.visible_client_bytes -= buffer.visible_charge;')
    source = replace_one(source, 'constexpr uint64_t BufferAlignment =', '#include "HostPairRelease.inl"\n\nconstexpr uint64_t BufferAlignment =')
    source = replace_one(source, 'constexpr uint64_t BufferAlignment =',
                         '#include "ClientBufferCache.inl"\n\nconstexpr uint64_t BufferAlignment =')
    source = replace_one(source, '    for (auto& item : state.buffers) DropBuffer',
                         '    DestroyHostPairs(state);\n'
                         '    for (size_t i = 0; i < state.clientFreeCount; ++i)\n'
                         '        DropBuffer(state.devices[state.clientFree[i].device_index], state.clientFree[i]);\n'
                         '    state.clientFreeCount = 0;\n'
                         '    state.clientFreeBytes.fill(0);\n'
                         '    for (auto& item : state.buffers) DropBuffer')
    source = replace_one(source, '        auto& dev = state.devices[ordinal];\n        auto heap = Pal::GpuHeapLocal;',
                         '        auto& dev = state.devices[ordinal];\n'
                         '        if (TakeCachedClientBuffer(state, ordinal, bytes, entry->second)) {\n'
                         '            *out = id;\n'
                         '            *gpu_va = entry->second.gpu_va;\n'
                         '            return Pal792Ok;\n'
                         '        }\n'
                         '        auto heap = Pal::GpuHeapLocal;')
    source = replace_one(source, '    if (--it->second.references == 0) {\n        DropBuffer',
                         '    if (--it->second.references == 0) {\n'
                         '        if (ParkHostPairBuffer(state, it)) return Pal792Ok;\n'
                         '        if (ParkClientBuffer(state, it)) return Pal792Ok;\n'
                         '        DropBuffer')
    update(out/'RawResourceOperations.inl', source)


if __name__ == '__main__':
    prepare(*(Path(arg) for arg in sys.argv[1:]))
