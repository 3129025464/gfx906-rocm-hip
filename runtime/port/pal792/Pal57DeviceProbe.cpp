#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "palCmdBuffer.h"
#include "palDevice.h"
#include "palGpuMemory.h"
#include "palLib.h"
#include "Pal57DispatchAql.h"
#include "Pal792DeviceRvas.h"
#include "Pal57KernelBarrier.h"
#include "Pal57ProbeKernel.h"
#include "clr-compute/Pal792Compute.h"
#ifdef STRATA_PAL792_PERSISTENT_RESOURCES
#include "clr-compute/Pal792Resources.h"
#include <map>
#include <type_traits>
#endif
#ifdef STRATA_PAL792_HSA_MODULES
#include "clr-compute-modules/Pal792Module.h"
#include "clr-compute-modules/QwenProgram.h"
#endif
#include "palPlatform.h"
#include "palQueue.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <utility>

namespace {

void TracePal(const char* format, ...) {
#ifdef STRATA_PAL792_CLR_COMPUTE
    // A client may use stdout for a token stream or JSON. Driver diagnostics belong on stderr.
    static const bool enabled = [] {
        char value[2]{};
        return GetEnvironmentVariableA("STRATA_PAL_TRACE", value, sizeof(value)) == 1 && value[0] == '1';
    }();
    if (!enabled) return;
    FILE* const output = stderr;
#else
    FILE* const output = stdout;
#endif
    va_list args;
    va_start(args, format);
    std::vfprintf(output, format, args);
    va_end(args);
}

constexpr std::size_t LegacyDevicePropertiesSize = 0xcc8;
namespace rva = Pal792::DeviceRvas;
constexpr std::uint64_t GiB = 1024ULL * 1024 * 1024;

enum class ProbeMode { Memory, EmptySubmission, Arithmetic };
struct TransformRequest {
    std::uint32_t ordinal;
    const float* input;
    float* output;
    std::uint32_t count;
};
struct SubmissionUnconfirmed {};

static_assert(PAL_CLIENT_INTERFACE_MAJOR_VERSION == 792);
static_assert(sizeof(Pal::GpuMemoryHeapProperties) == 0x18);
static_assert(Pal::GpuHeapCount == 4);
static_assert(sizeof(Pal::WorkStationCaps) == 4);
static_assert(sizeof(Pal::DeviceFinalizeInfo) == 0x58);
static_assert(offsetof(Pal::DeviceFinalizeInfo, requestedEngineCounts[Pal::EngineTypeCompute].engines) == 8);
static_assert(offsetof(Pal::DeviceFinalizeInfo, requestedEngineCounts[Pal::EngineTypeDma].engines) == 0xc);
static_assert(offsetof(Pal::DeviceProperties, engineProperties[Pal::EngineTypeCompute].engineCount) == 0x468);
static_assert(offsetof(Pal::DeviceProperties, engineProperties[Pal::EngineTypeDma].engineCount) == 0x584);

#ifndef STRATA_PAL792_CLR_COMPUTE
void PrintAddress(const char* label, DWORD64 address) {
    MEMORY_BASIC_INFORMATION image{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &image, sizeof(image)) &&
        image.Type == MEM_IMAGE) {
        std::array<char, MAX_PATH> path{};
        const auto module = static_cast<HMODULE>(image.AllocationBase);
        GetModuleFileNameA(module, path.data(), static_cast<DWORD>(path.size()));
        const char* filename = std::strrchr(path.data(), 0x5c);
        std::fprintf(stderr, "%s %s+0x%llx\n", label, filename ? filename + 1 : path.data(),
                     address - reinterpret_cast<DWORD64>(image.AllocationBase));
    } else {
        std::fprintf(stderr, "%s 0x%llx\n", label, address);
    }
}

LONG WINAPI ReportUnhandled(EXCEPTION_POINTERS* exception) {
    const auto& record = *exception->ExceptionRecord;
    std::fprintf(stderr, "Unhandled exception 0x%08lx\n", record.ExceptionCode);
    if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2) {
        std::fprintf(stderr, "Access operation=%llu address=0x%llx\n", record.ExceptionInformation[0],
                     record.ExceptionInformation[1]);
    }
    auto context = *exception->ContextRecord;
    for (unsigned i = 0; i < 10 && context.Rip; ++i) {
        PrintAddress("Frame", context.Rip);
        DWORD64 base = 0;
        auto* const entry = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
        if (!entry) {
            break;
        }
        void* handler_data{};
        DWORD64 frame{};
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, entry, &context, &handler_data, &frame, nullptr);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

struct LegacyDeviceProperties {
    template<typename T>
    T Read(std::size_t offset) const {
        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    }

    alignas(16) std::array<std::byte, LegacyDevicePropertiesSize> bytes{};
};
static_assert(sizeof(LegacyDeviceProperties) >= LegacyDevicePropertiesSize);

// The fields used by this probe follow the verified Windows PAL offsets. Zero the
// optional tail so unused image, sparse memory and private queue options stay off.
struct LegacyQueueCreateInfo {
    std::uint32_t queue_type = Pal::QueueTypeCompute;
    std::uint32_t engine_type = Pal::EngineTypeCompute;
    std::uint32_t engine_index = 0;
    std::array<std::byte, 8> priority_and_options{};
    // Windows 23.Q4 CLR sets bit zero for compute queues at RVA 0x46d3ea.
    std::uint32_t flags = 1;  // QueueCreateInfo::aqlQueue
    std::array<std::byte, 0x100 - 0x18> optional{};
};

struct LegacyGpuMemoryCreateInfo {
    std::uint64_t flags = 0;
    std::uint64_t size = 64 * 1024;
    std::uint64_t alignment = 64 * 1024;
    std::uint32_t va_range = static_cast<std::uint32_t>(Pal::VaRange::Default);
    std::uint32_t pad = 0;
    std::uint64_t address_or_owner = 0;
    std::uint32_t priority = 3;
    std::uint32_t priority_offset = 0;
    std::array<std::byte, 0x0c> platform_options{};
    std::uint32_t heap_access = 0;
    std::uint32_t heap_count = 1;
    std::array<std::uint32_t, 4> heaps{Pal::GpuHeapLocal};
    std::array<std::byte, 0x100 - 0x54> optional{};
};
static_assert(offsetof(LegacyQueueCreateInfo, engine_index) == 0x08);
static_assert(offsetof(LegacyQueueCreateInfo, flags) == 0x14);
static_assert(sizeof(LegacyQueueCreateInfo) == 0x100);
static_assert(offsetof(LegacyGpuMemoryCreateInfo, va_range) == 0x18);
static_assert(offsetof(LegacyGpuMemoryCreateInfo, address_or_owner) == 0x20);
static_assert(offsetof(LegacyGpuMemoryCreateInfo, heap_access) == 0x3c);
static_assert(offsetof(LegacyGpuMemoryCreateInfo, heap_count) == 0x40);
static_assert(offsetof(LegacyGpuMemoryCreateInfo, heaps) == 0x44);
// Match the three allocator records used by the Windows 23.Q4 CLR.
struct LegacyCmdAllocation {
    std::uint32_t heap;
    std::uint32_t padding = 0;
    std::uint64_t allocation_size;
    std::uint64_t chunk_size;
    std::uint64_t optional = 0;
};

struct LegacyCmdAllocatorCreateInfo {
    std::uint32_t flags = 1;
    std::uint32_t padding = 0;
    std::array<LegacyCmdAllocation, 3> allocations{{
        {Pal::GpuHeapGartUswc, 0, 0x50000, 0x14000},
        {Pal::GpuHeapGartUswc, 0, 0x40000, 0x10000},
        {Pal::GpuHeapInvisible, 0, 0x10000, 0x1000},
    }};
};

struct LegacyCmdBufferCreateInfo {
    void* allocator;
    std::uint32_t queue_type = Pal::QueueTypeCompute;
    std::uint32_t queue_priority = 0;
    std::uint32_t engine_type = Pal::EngineTypeCompute;
    std::uint32_t flags = 0;
};

static_assert(sizeof(LegacyCmdAllocation) == 0x20);
static_assert(offsetof(LegacyCmdAllocation, allocation_size) == 0x08);
static_assert(offsetof(LegacyCmdAllocation, chunk_size) == 0x10);
static_assert(offsetof(LegacyCmdAllocatorCreateInfo, allocations) == 0x08);
static_assert(sizeof(LegacyCmdAllocatorCreateInfo) == 0x68);
static_assert(offsetof(LegacyCmdBufferCreateInfo, queue_type) == 0x08);
static_assert(offsetof(LegacyCmdBufferCreateInfo, engine_type) == 0x10);
static_assert(sizeof(LegacyCmdBufferCreateInfo) == 0x18);
static_assert(sizeof(Pal::CmdBufferBuildInfo) == 0x30);
static_assert(sizeof(Pal::PerSubQueueSubmitInfo) == 0x18);
static_assert(offsetof(Pal::PerSubQueueSubmitInfo, ppCmdBuffers) == 0x08);
static_assert(sizeof(Pal::MultiSubmitInfo) == 0x78);
static_assert(offsetof(Pal::MultiSubmitInfo, pPerSubQueueInfo) == 0x00);
static_assert(offsetof(Pal::MultiSubmitInfo, perSubQueueInfoCount) == 0x08);
static_assert(offsetof(Pal::MultiSubmitInfo, fenceCount) == 0x48);
static_assert(offsetof(Pal::MultiSubmitInfo, ppFences) == 0x50);

// The Windows 23.Q4 fence initializer reads an event name at offset 0x08.
struct LegacyFenceCreateInfo {
    std::uint32_t flags = 0;
    std::uint32_t padding = 0;
    const wchar_t* event_name = nullptr;
};
static_assert(offsetof(LegacyFenceCreateInfo, event_name) == 0x08);
static_assert(sizeof(LegacyFenceCreateInfo) == 0x10);

struct DeviceCalls {
    using OutputCall = Pal::Result (*)(Pal::IDevice*, void*);
    using SettingsCall = std::byte* (*)(Pal::IDevice*);
    using CommitCall = Pal::Result (*)(Pal::IDevice*);
    using FinalizeCall = Pal::Result (*)(Pal::IDevice*, const Pal::DeviceFinalizeInfo&);

    using SizeCall = std::size_t (*)(Pal::IDevice*, const void*, Pal::Result*);
    using CreateCall = Pal::Result (*)(Pal::IDevice*, const void*, void*, void**);

    std::uintptr_t module{};
    OutputCall get_properties{};
    SettingsCall get_public_settings{};
    CommitCall commit_settings_and_init{};
    CommitCall cleanup{};
    FinalizeCall finalize{};
    OutputCall get_memory_heaps{};
    OutputCall get_work_station_caps{};
    SizeCall get_queue_size{};
    CreateCall create_queue{};
    SizeCall get_gpu_memory_size{};
    CreateCall create_gpu_memory{};
    SizeCall get_cmd_allocator_size{};
    CreateCall create_cmd_allocator{};
    SizeCall get_cmd_buffer_size{};
    CreateCall create_cmd_buffer{};
};

bool ReadDeviceCalls(Pal::IDevice& device, DeviceCalls& calls) {
    const std::uintptr_t* table{};
    std::memcpy(&table, &device, sizeof(table));
    MEMORY_BASIC_INFORMATION image{};
    if (table == nullptr || !VirtualQuery(table, &image, sizeof(image)) || image.Type != MEM_IMAGE ||
        image.State != MEM_COMMIT || image.AllocationBase == nullptr) {
        return false;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(image.AllocationBase);
    if (!rva::DeviceTable.Matches(base, reinterpret_cast<std::uintptr_t>(table)) ||
        reinterpret_cast<std::uintptr_t>(table + 125) >
            reinterpret_cast<std::uintptr_t>(image.BaseAddress) + image.RegionSize) {
        return false;
    }
    if (!rva::GetProperties.Matches(base, table[1]) || !rva::GetPublicSettings.Matches(base, table[3]) ||
        !rva::CommitSettingsAndInit.Matches(base, table[9]) || !rva::Finalize.Matches(base, table[11]) || !rva::Cleanup.Matches(base, table[12]) ||
        !rva::GetGpuMemoryHeapProperties.Matches(base, table[16]) || !rva::GetQueueSize.Matches(base, table[43]) ||
        !rva::CreateQueue.Matches(base, table[44]) || !rva::GetGpuMemorySize.Matches(base, table[47]) ||
        !rva::CreateGpuMemory.Matches(base, table[48]) || !rva::GetCmdAllocatorSize.Matches(base, table[108]) ||
        !rva::CreateCmdAllocator.Matches(base, table[109]) || !rva::GetCmdBufferSize.Matches(base, table[110]) ||
        !rva::CreateCmdBuffer.Matches(base, table[111]) || !rva::QueryWorkStationCaps.Matches(base, table[124])) {
        return false;
    }
    calls.module = base;
    calls.get_properties = reinterpret_cast<DeviceCalls::OutputCall>(table[1]);
    calls.get_public_settings = reinterpret_cast<DeviceCalls::SettingsCall>(table[3]);
    calls.commit_settings_and_init = reinterpret_cast<DeviceCalls::CommitCall>(table[9]);
    calls.finalize = reinterpret_cast<DeviceCalls::FinalizeCall>(table[11]);
    calls.cleanup = reinterpret_cast<DeviceCalls::CommitCall>(table[12]);
    calls.get_memory_heaps = reinterpret_cast<DeviceCalls::OutputCall>(table[16]);
    calls.get_work_station_caps = reinterpret_cast<DeviceCalls::OutputCall>(table[124]);
    calls.get_queue_size = reinterpret_cast<DeviceCalls::SizeCall>(table[43]);
    calls.create_queue = reinterpret_cast<DeviceCalls::CreateCall>(table[44]);
    calls.get_gpu_memory_size = reinterpret_cast<DeviceCalls::SizeCall>(table[47]);
    calls.create_gpu_memory = reinterpret_cast<DeviceCalls::CreateCall>(table[48]);
    calls.get_cmd_allocator_size = reinterpret_cast<DeviceCalls::SizeCall>(table[108]);
    calls.create_cmd_allocator = reinterpret_cast<DeviceCalls::CreateCall>(table[109]);
    calls.get_cmd_buffer_size = reinterpret_cast<DeviceCalls::SizeCall>(table[110]);
    calls.create_cmd_buffer = reinterpret_cast<DeviceCalls::CreateCall>(table[111]);
    return true;
}

template<typename T>
void SetSetting(std::byte* settings, std::size_t offset, T value) {
    std::memcpy(settings + offset, &value, sizeof(value));
}

bool ProbeDevice(Pal::IDevice& device, Pal::uint32 index, bool& initialized) {
    DeviceCalls calls;
    if (!ReadDeviceCalls(device, calls)) {
        TracePal("device[%u] Windows PAL ABI mismatch\n", index);
        return false;
    }
    LegacyDeviceProperties properties;
    const auto result = calls.get_properties(&device, properties.bytes.data());
    if (result != Pal::Result::Success) {
        TracePal("device[%u] GetProperties=%d\n", index, static_cast<int>(result));
        return false;
    }

    const auto vendor = properties.Read<std::uint32_t>(0);
    const auto pci = properties.Read<std::uint32_t>(4);
    const auto asic = properties.Read<std::uint32_t>(0x10);
    const auto gfx = properties.Read<std::uint32_t>(0x1c);
    const auto stepping = properties.Read<std::uint32_t>(0x38);
    const auto compute = properties.Read<std::uint32_t>(0x468);
    const auto dma = properties.Read<std::uint32_t>(0x584);
    const auto luid_high = properties.Read<std::uint32_t>(0xa74);
    const auto luid_low = properties.Read<std::uint32_t>(0xa78);
    TracePal("device[%u] PCI=%04x:%04x asic=%x gfxLevel=%u stepping=%u compute=%u dma=%u luid=%08x:%08x\n",
                index, vendor, pci, asic, gfx, stepping, compute, dma, luid_high, luid_low);
    if (vendor != 0x1002 || pci != 0x66a1 || asic != 0x1a || gfx != 5 || stepping != 6 ||
        compute == 0 || compute >= 32 || dma >= 32) {
        return false;
    }

    auto* const settings = calls.get_public_settings(&device);
    if (!settings) {
        return false;
    }
    // These four initial writes match the old CLR's PAL call site.
    SetSetting<std::uint32_t>(settings, 0xa4, 0xffffffffu); // cpDmaCmdCopyMemoryMaxBytes
    SetSetting<std::uint32_t>(settings, 0xac, 0u);        // cmdBufBatchedSubmitChainLimit
    SetSetting<std::uint8_t>(settings, 0x14, 1u);         // disableResourceProcessingManager
    SetSetting<std::uint8_t>(settings, 0xc5, 1u);         // longRunningSubmissions
    const auto commit = calls.commit_settings_and_init(&device);
    TracePal("device[%u] CommitSettingsAndInit=%d\n", index, static_cast<int>(commit));
    initialized = commit == Pal::Result::Success;
    if (!initialized) {
        return false;
    }

    std::array<Pal::GpuMemoryHeapProperties, Pal::GpuHeapCount> heaps{};
    const auto heap_result = calls.get_memory_heaps(&device, heaps.data());
    Pal::WorkStationCaps caps{};
    const auto caps_result = calls.get_work_station_caps(&device, &caps);
    TracePal("device[%u] GetGpuMemoryHeapProperties=%d QueryWorkStationCaps=%d\n",
                index, static_cast<int>(heap_result), static_cast<int>(caps_result));
    std::uint64_t vram = 0;
    for (std::size_t heap = 0; heap < heaps.size(); ++heap) {
        const auto& value = heaps[heap];
        TracePal("device[%u] heap[%zu] logical=%llu physical=%llu flags=0x%x\n",
                    index, heap, value.logicalSize, value.physicalSize, value.flags.u32All);
        if (heap == Pal::GpuHeapLocal || heap == Pal::GpuHeapInvisible) {
            vram += value.physicalSize;
        }
    }
    if (heap_result != Pal::Result::Success || caps_result != Pal::Result::Success || vram < 15 * GiB ||
        vram > 16 * GiB) {
        return false;
    }

    Pal::DeviceFinalizeInfo finalize{};
    finalize.requestedEngineCounts[Pal::EngineTypeCompute].engines = (1u << compute) - 1;
    finalize.requestedEngineCounts[Pal::EngineTypeDma].engines = (1u << dma) - 1;
    const auto finalized = calls.finalize(&device, finalize);
    TracePal("device[%u] Finalize=%d\n", index, static_cast<int>(finalized));
    return finalized == Pal::Result::Success;
}
using DestroyCall = void (*)(void*);

bool IsModuleCode(std::uintptr_t address, std::uintptr_t module) {
    MEMORY_BASIC_INFORMATION page{};
    if (!address || !VirtualQuery(reinterpret_cast<const void*>(address), &page, sizeof(page)) ||
        page.Type != MEM_IMAGE || page.State != MEM_COMMIT || (page.Protect & PAGE_GUARD) ||
        reinterpret_cast<std::uintptr_t>(page.AllocationBase) != module) {
        return false;
    }
    switch (page.Protect & 0xff) {
        case PAGE_EXECUTE:
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            return true;
        default:
            return false;
    }
}

std::uintptr_t ReadObjectMethod(const void* object, std::uintptr_t module, std::size_t slot_offset) {
    std::uintptr_t table{};
    std::memcpy(&table, object, sizeof(table));
    MEMORY_BASIC_INFORMATION image{};
    const auto* const slot = reinterpret_cast<const void*>(table + slot_offset);
    if (!table || !VirtualQuery(slot, &image, sizeof(image)) || image.Type != MEM_IMAGE ||
        image.State != MEM_COMMIT || (image.Protect & PAGE_GUARD) ||
        reinterpret_cast<std::uintptr_t>(image.AllocationBase) != module) {
        return 0;
    }
    const auto region_end = reinterpret_cast<std::uintptr_t>(image.BaseAddress) + image.RegionSize;
    if (reinterpret_cast<std::uintptr_t>(slot) > region_end - sizeof(std::uintptr_t)) {
        return 0;
    }
    std::uintptr_t address{};
    std::memcpy(&address, slot, sizeof(address));
    return IsModuleCode(address, module) ? address : 0;
}

using ResourceCheck = std::function<bool(void*, std::size_t)>;

template<typename SizeCall>
bool ProbeResource(Pal::IDevice& device, Pal::uint32 index, const char* name, std::uintptr_t module,
                   const rva::Pair& destroy_rva, const void* info, SizeCall get_size, DeviceCalls::CreateCall create,
                   const ResourceCheck& check = {}) {
    Pal::Result size_result = Pal::Result::ErrorUnknown;
    const auto bytes = get_size(&device, info, &size_result);
    TracePal("device[%u] Get%sSize=%d size=%zu\n", index, name, static_cast<int>(size_result), bytes);
    if (size_result != Pal::Result::Success || bytes == 0 || bytes > 4 * 1024 * 1024) {
        return false;
    }
    void* const placement = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!placement) {
        return false;
    }
    void* object{};
    const auto result = create(&device, info, placement, &object);
    TracePal("device[%u] Create%s=%d object=%s\n", index, name, static_cast<int>(result), object ? "yes" : "no");
    if (result != Pal::Result::Success || !object) {
        VirtualFree(placement, 0, MEM_RELEASE);
        return false;
    }
    const auto address = ReadObjectMethod(object, module, 0);
    if (!destroy_rva.Matches(module, address)) {
        TracePal("device[%u] %s Destroy ABI mismatch\n", index, name);
        return false;
    }
    const auto destroy = reinterpret_cast<DestroyCall>(address);
    TracePal("device[%u] %s Destroy RVA=0x%llx\n", index, name, reinterpret_cast<std::uintptr_t>(destroy) - module);
    const bool inspected = !check || check(object, bytes);
    destroy(object);
    TracePal("device[%u] %s Destroy complete\n", index, name);
    VirtualFree(placement, 0, MEM_RELEASE);
    return inspected;
}

using DispatchAqlCall = void (*)(void*, const pal57::DispatchAqlParams&);

DispatchAqlCall InspectDispatchAql(const void* cmd_buffer, std::size_t bytes, Pal::uint32 index,
                                   std::uintptr_t module) {
    std::uintptr_t address{};
    if (bytes < pal57::DispatchAqlFunctionOffset + sizeof(address)) {
        return nullptr;
    }
    std::memcpy(&address, static_cast<const std::byte*>(cmd_buffer) + pal57::DispatchAqlFunctionOffset,
                sizeof(address));
    if (!rva::CmdDispatchAql.Matches(module, address) || !IsModuleCode(address, module)) {
        TracePal("device[%u] CmdDispatchAql target differs from verified compute implementation\n", index);
        return nullptr;
    }
    TracePal("device[%u] CmdDispatchAql member +0x78 = amdhip64.dll+0x%llx\n", index, address - module);
    return reinterpret_cast<DispatchAqlCall>(address);
}

bool QueueResult(Pal::uint32 index, const char* operation, Pal::Result result) {
    if (result != Pal::Result::Success) {
        std::fprintf(stderr, "device[%u] %s failed (%d)\n", index, operation, static_cast<int>(result));
        return false;
    }
    TracePal("device[%u] %s=0\n", index, operation);
    return true;
}

bool IsWritableRange(void* address, std::size_t size) {
    MEMORY_BASIC_INFORMATION region{};
    if (!address || !VirtualQuery(address, &region, sizeof(region)) || region.State != MEM_COMMIT ||
        (region.Protect & PAGE_GUARD)) {
        return false;
    }
    const auto region_end = reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
    if (region_end - reinterpret_cast<std::uintptr_t>(address) < size) {
        return false;
    }
    switch (region.Protect & 0xff) {
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            return true;
        default:
            return false;
    }
}

struct MemoryCalls {
    using MapCall = Pal::Result (*)(void*, void**);
    using UnmapCall = Pal::Result (*)(void*);
    MapCall map{};
    UnmapCall unmap{};
};

MemoryCalls ReadMemoryCalls(void* object, Pal::uint32 index, std::uintptr_t module) {
    const auto map_address = ReadObjectMethod(object, module, 0x18);
    const auto unmap_address = ReadObjectMethod(object, module, 0x20);
    if (!rva::MapMemory.Matches(module, map_address) || !rva::UnmapMemory.Matches(module, unmap_address)) {
        TracePal("device[%u] GpuMemory Map/Unmap ABI mismatch\n", index);
        return {};
    }
    return {reinterpret_cast<MemoryCalls::MapCall>(map_address),
            reinterpret_cast<MemoryCalls::UnmapCall>(unmap_address)};
}

constexpr std::size_t ElementCount = 256;
struct KernelDispatchPacket {
    std::uint16_t header = 0x1502;  // KernelDispatch, barrier, system acquire/release.
    std::uint16_t setup = 1;
    std::uint16_t workgroup_size_x = 64;
    std::uint16_t workgroup_size_y = 1;
    std::uint16_t workgroup_size_z = 1;
    std::uint16_t reserved0 = 0;
    std::uint32_t grid_size_x = ElementCount;
    std::uint32_t grid_size_y = 1;
    std::uint32_t grid_size_z = 1;
    std::uint32_t private_segment_size = 0;
    std::uint32_t group_segment_size = 0;
    std::uint64_t kernel_object = 0;
    std::uint64_t kernarg_address = 0;
    std::uint64_t reserved2 = 0;
    std::uint64_t completion_signal = 0;
};
static_assert(sizeof(KernelDispatchPacket) == 64);
static_assert(offsetof(KernelDispatchPacket, workgroup_size_x) == 0x04);
static_assert(offsetof(KernelDispatchPacket, kernel_object) == 0x20);
static_assert(offsetof(KernelDispatchPacket, kernarg_address) == 0x28);

struct KernelArguments {
    std::uint64_t input;
    std::uint64_t output;
    std::uint32_t count;
};
static_assert(offsetof(KernelArguments, input) == 0);
static_assert(offsetof(KernelArguments, output) == 8);
static_assert(offsetof(KernelArguments, count) == 16);
static_assert(sizeof(Pal::GpuMemoryRef) == 16);
static_assert(offsetof(Pal::GpuMemoryRef, pGpuMemory) == 8);
static_assert(offsetof(Pal::MultiSubmitInfo, gpuMemRefCount) == 0x0c);
static_assert(offsetof(Pal::MultiSubmitInfo, pGpuMemoryRefs) == 0x10);

constexpr std::size_t KernelArgsOffset = 0x2000;
constexpr std::size_t KernelArgsStorageSize = 64;
constexpr std::size_t PacketOffset = KernelArgsOffset + KernelArgsStorageSize;
constexpr std::size_t InputOffset = 0x3000;
constexpr std::size_t OutputOffset = 0x4000;
constexpr std::size_t RequiredBytes = OutputOffset + ElementCount * sizeof(float);
constexpr std::uint64_t ProbeAllocationBytes = 64 * 1024;
static_assert(pal57::ProbeKernelDescriptorVa + pal57::ProbeKernelDescriptor.size() <= pal57::ProbeKernelCodeVa);
static_assert(pal57::ProbeKernelCodeVa + pal57::ProbeKernelCode.size() <= KernelArgsOffset);
static_assert(PacketOffset + sizeof(KernelDispatchPacket) <= InputOffset);
static_assert(InputOffset + ElementCount * sizeof(float) <= OutputOffset);
static_assert(RequiredBytes <= ProbeAllocationBytes);

struct DeviceBufferArguments {
    std::uint64_t input_va;
    std::uint64_t output_va;
    std::uint32_t count;
};

#if defined(STRATA_PAL792_HSA_MODULES) || defined(STRATA_PAL792_STAGED_VRAM)
// Keep each CPU dispatch packet, including the next one in an array, 64-byte aligned.
struct alignas(64) PreparedModuleDispatch {
    KernelDispatchPacket packet;
    const void* descriptor;
    uint32_t padded_arg_bytes;
    uint32_t scratch_vgprs{};
    uint64_t scratch_va{}, queue_va{};
    uint32_t scratch_bytes{};
    std::array<std::byte, 64 - sizeof(const void*) - 3 * sizeof(uint32_t) - 2 * sizeof(uint64_t)> padding{};
};
static_assert(offsetof(PreparedModuleDispatch, packet) == 0 && sizeof(PreparedModuleDispatch) == 128);
#endif
struct KernelMemory {
    void* object;
    MemoryCalls calls;
    std::uint64_t gpu_va;
    const TransformRequest* request;
    const DeviceBufferArguments* buffers = nullptr;
#if defined(STRATA_PAL792_HSA_MODULES) || defined(STRATA_PAL792_STAGED_VRAM)
    const PreparedModuleDispatch* module_dispatch = nullptr;
    uint32_t module_dispatch_count = 1;
#endif
};

bool InspectKernelMemory(void* object, Pal::uint32 index, std::uintptr_t module, const TransformRequest* request, KernelMemory& memory) {
    const auto calls = ReadMemoryCalls(object, index, module);
    if (!calls.map) {
        return false;
    }
    std::array<std::uint64_t, 2> va_and_size{};
    const auto* descriptor = static_cast<const std::byte*>(object) + 0x08;
    std::memcpy(va_and_size.data(), descriptor, sizeof(va_and_size));
    const auto [gpu_va, size] = va_and_size;
    if (!gpu_va || (gpu_va % ProbeAllocationBytes) != 0 || gpu_va >= (1ULL << 48) - ProbeAllocationBytes ||
        size != ProbeAllocationBytes) {
        std::fprintf(stderr, "device[%u] Invalid GPU memory descriptor VA=0x%llx size=%llu\n", index,
                     gpu_va, size);
        return false;
    }
    TracePal("device[%u] GPU memory descriptor VA=0x%llx size=%llu\n", index, gpu_va, size);
    memory = {object, calls, gpu_va, request};
    return true;
}

float InputValue(Pal::uint32 index, unsigned int attempt, std::size_t item) {
    return static_cast<float>(index * 1'000u + attempt * 100u + item * 3u);
}

bool PrepareKernel(const KernelMemory& memory, Pal::uint32 index, unsigned int attempt,
                   KernelDispatchPacket& packet) {
    packet.kernel_object = memory.gpu_va + pal57::ProbeKernelDescriptorVa;
    packet.kernarg_address = memory.gpu_va + KernelArgsOffset;
    const auto* const buffers = memory.buffers;
    const auto count = memory.request ? memory.request->count : static_cast<std::uint32_t>(ElementCount);
    const KernelArguments args = buffers
        ? KernelArguments{buffers->input_va, buffers->output_va, buffers->count}
        : KernelArguments{memory.gpu_va + InputOffset, memory.gpu_va + OutputOffset, count};
    std::array<float, ElementCount> input{}, initial_output{};
    initial_output.fill(-1.0f);
    if (memory.request) {
        std::copy_n(memory.request->input, count, input.begin());
    } else if (!buffers) {
        for (std::size_t item = 0; item < input.size(); ++item) {
            input[item] = InputValue(index, attempt, item);
        }
    }
    void* address{};
    if (!QueueResult(index, "Map kernel memory", memory.calls.map(memory.object, &address))) {
        return false;
    }
    const bool writable = IsWritableRange(address, RequiredBytes);
    if (writable) {
        auto* const bytes = static_cast<std::byte*>(address);
        std::memcpy(bytes + pal57::ProbeKernelDescriptorVa, pal57::ProbeKernelDescriptor.data(),
                    pal57::ProbeKernelDescriptor.size());
        std::memcpy(bytes + pal57::ProbeKernelCodeVa, pal57::ProbeKernelCode.data(), pal57::ProbeKernelCode.size());
        std::memset(bytes + KernelArgsOffset, 0, KernelArgsStorageSize);
        std::memcpy(bytes + KernelArgsOffset, &args, offsetof(KernelArguments, count) + sizeof(args.count));
        // PAL computes the dispatch packet address from the padded GPU kernarg region.
        std::memcpy(bytes + PacketOffset, &packet, sizeof(packet));
        if (!buffers) {
            std::memcpy(bytes + InputOffset, input.data(), sizeof(input));
            std::memcpy(bytes + OutputOffset, initial_output.data(), sizeof(initial_output));
        }
        MemoryBarrier();
    }
    return QueueResult(index, "Unmap kernel memory", memory.calls.unmap(memory.object)) && writable;
}

bool VerifyKernel(const KernelMemory& memory, Pal::uint32 index, unsigned int attempt) {
    void* address{};
    if (!QueueResult(index, "Map kernel output", memory.calls.map(memory.object, &address))) {
        return false;
    }
    std::size_t matches = 0;
    std::array<float, ElementCount> output{};
    const bool readable = IsWritableRange(address, RequiredBytes);
    if (readable) {
        std::memcpy(output.data(), static_cast<const std::byte*>(address) + OutputOffset, sizeof(output));
    }
    const bool unmapped = QueueResult(index, "Unmap kernel output", memory.calls.unmap(memory.object));
    if (!readable || !unmapped) return false;
    if (memory.request) {
        const auto count = memory.request->count;
        if (!std::all_of(output.begin() + count, output.end(), [](float v) { return v == -1.0f; })) {
            std::fprintf(stderr, "device[%u] kernel wrote past the requested vector\n", index);
            return false;
        }
        std::copy_n(output.begin(), count, memory.request->output);
        return true;
    }
    for (std::size_t item = 0; item < output.size(); ++item) {
        const float expected = 2.0f * InputValue(index, attempt, item) + 1.0f;
        if (output[item] == expected) {
            ++matches;
        } else if (item < 4) {
            std::fprintf(stderr, "device[%u] output[%zu]=%.9g expected %.9g\n", index, item,
                         static_cast<double>(output[item]), static_cast<double>(expected));
        }
    }
    TracePal("device[%u] AQL arithmetic matches=%zu/%zu\n", index, matches, ElementCount);
    return matches == ElementCount;
}

using FenceSizeCall = std::size_t (*)(const Pal::IDevice*, Pal::Result*);
struct FenceFactory {
    FenceSizeCall size{};
    DeviceCalls::CreateCall create{};
};

FenceFactory ReadFenceFactory(Pal::IDevice& device, std::uintptr_t module) {
    const auto size = ReadObjectMethod(&device, module, 0x328);
    const auto create = ReadObjectMethod(&device, module, 0x330);
    if (!rva::GetFenceSize.Matches(module, size) || !rva::CreateFence.Matches(module, create)) return {};
    return {reinterpret_cast<FenceSizeCall>(size), reinterpret_cast<DeviceCalls::CreateCall>(create)};
}

struct FencedQueueCalls {
    using ResetFences = Pal::Result (*)(const Pal::IDevice*, Pal::uint32, Pal::IFence* const*);
    using WaitFences = Pal::Result (*)(const Pal::IDevice*, Pal::uint32, const Pal::IFence* const*, bool, Pal::uint64);
    using Begin = Pal::Result (*)(void*, const Pal::CmdBufferBuildInfo&);
    using End = Pal::Result (*)(void*);
    using Reset = Pal::Result (*)(void*, Pal::ICmdAllocator*, bool);
    using Submit = Pal::Result (*)(void*, const Pal::MultiSubmitInfo&);
    ResetFences reset_queue_fence{};
    WaitFences wait_for_queue_fence{};
    Begin start_recording{};
    End end_recording{};
    Reset reset_buffer{};
    Submit queue_submit{};
    DispatchAqlCall dispatch{};
    pal57::ComputeBarrierCall kernel_barrier{};
};

FencedQueueCalls ReadQueueCalls(Pal::IDevice& device, void* cmd_buffer, std::size_t bytes,
                                void* queue, Pal::uint32 index, std::uintptr_t module) {
    const auto reset_fences = ReadObjectMethod(&device, module, 0x108);
    const auto wait_fences = ReadObjectMethod(&device, module, 0x110);
    const auto begin = ReadObjectMethod(cmd_buffer, module, 0x10);
    const auto end = ReadObjectMethod(cmd_buffer, module, 0x18);
    const auto reset = ReadObjectMethod(cmd_buffer, module, 0x20);
    const auto submit = ReadObjectMethod(queue, module, 0x10);
    const auto dispatch = InspectDispatchAql(cmd_buffer, bytes, index, module);
    if (!dispatch || !rva::ResetFences.Matches(module, reset_fences) || !rva::WaitForFences.Matches(module, wait_fences) ||
        !rva::BeginCmdBuffer.Matches(module, begin) || !rva::EndCmdBuffer.Matches(module, end) ||
        !rva::ResetCmdBuffer.Matches(module, reset) || !rva::QueueSubmit.Matches(module, submit)) {
        std::fprintf(stderr, "device[%u] Fence/command submission ABI mismatch\n", index);
        return {};
    }
    // Keep single submissions available even when the optional batch ABI is unavailable.
    // Verify the selected provider's compute table before recording a kernel barrier.
    pal57::ComputeBarrierCall barrier = nullptr;
#ifdef STRATA_PAL792_HSA_MODULES
    uintptr_t table{};
    std::memcpy(&table, cmd_buffer, sizeof(table));
    if (rva::ComputeBufferTable.Matches(module, table)) {
        const auto address = ReadObjectMethod(cmd_buffer, module, pal57::ComputeBarrierSlot);
        if (rva::CmdBarrier.Matches(module, address))
            barrier = reinterpret_cast<pal57::ComputeBarrierCall>(address);
    }
#endif
    return {reinterpret_cast<FencedQueueCalls::ResetFences>(reset_fences),
            reinterpret_cast<FencedQueueCalls::WaitFences>(wait_fences), reinterpret_cast<FencedQueueCalls::Begin>(begin),
            reinterpret_cast<FencedQueueCalls::End>(end), reinterpret_cast<FencedQueueCalls::Reset>(reset),
            reinterpret_cast<FencedQueueCalls::Submit>(submit), dispatch, barrier};
}

// Host time inside the individual PAL calls. QueueResult/TracePal, preparation,
// verification and contention for the outer PAL resource lock are outside the intervals.
enum class QueuePhase : size_t { Begin, Dispatch, End, ResetFence, Submit, Wait, ResetBuffer, Barrier, Count };
constexpr size_t QueuePhaseCount = static_cast<size_t>(QueuePhase::Count);
struct QueuePhaseCost { uint64_t ns{}, calls{}; };
using QueuePhaseCosts = std::array<QueuePhaseCost, QueuePhaseCount>;
using QueueHostClock = std::chrono::steady_clock;

void ReportQueueHost(Pal::uint32 index, const QueuePhaseCosts& call, bool complete) noexcept {
    struct DeviceTotals {
        QueuePhaseCosts phases{};
        uint64_t attempts{}, failures{}, max_wait_ns{};
        unsigned slow_samples{};
    };
    static std::array<DeviceTotals, Pal::MaxDevices> totals{};
    static SRWLOCK lock = SRWLOCK_INIT;
    if (index >= totals.size()) return;
    constexpr size_t wait = static_cast<size_t>(QueuePhase::Wait);
    uint64_t last_ns = 0;
    size_t peak = 0;
    for (size_t i = 0; i < call.size(); ++i) {
        last_ns += call[i].ns;
        if (call[i].ns > call[peak].ns) peak = i;
    }
    DeviceTotals snapshot;
    AcquireSRWLockExclusive(&lock);
    auto& device = totals[index];
    ++device.attempts;
    if (!complete) ++device.failures;
    for (size_t i = 0; i < call.size(); ++i) {
        device.phases[i].ns += call[i].ns;
        device.phases[i].calls += call[i].calls;
    }
    if (call[wait].ns > device.max_wait_ns) device.max_wait_ns = call[wait].ns;
    const bool slow = last_ns >= 10'000'000 && device.slow_samples < 4;
    if (slow) ++device.slow_samples;
    const bool report = device.attempts == 1 || device.attempts % 1024 == 0 || slow ||
                        (!complete && device.failures == 1);
    if (report) snapshot = device;
    ReleaseSRWLockExclusive(&lock);
    if (!report) return;

    const auto ms = [](uint64_t ns) { return static_cast<double>(ns) / 1'000'000.; };
    const auto phase = [&](QueuePhase p) -> const QueuePhaseCost& { return snapshot.phases[static_cast<size_t>(p)]; };
    const auto& begin = phase(QueuePhase::Begin);
    const auto& dispatch = phase(QueuePhase::Dispatch);
    const auto& end = phase(QueuePhase::End);
    const auto& reset_fence = phase(QueuePhase::ResetFence);
    const auto& submit = phase(QueuePhase::Submit);
    const auto& fence_wait = phase(QueuePhase::Wait);
    const auto& reset_buffer = phase(QueuePhase::ResetBuffer);
    const auto& barrier = phase(QueuePhase::Barrier);
    constexpr std::array<const char*, QueuePhaseCount> names{
        "begin", "dispatch", "end", "reset_fence", "submit", "wait", "reset_buffer", "barrier"};
    std::fprintf(stderr, "PAL792_QUEUE_HOST gpu=%u attempts=%llu failures=%llu record_ms=%.6f "
                 "begin_ms=%.6f dispatch_ms=%.6f end_ms=%.6f reset_fence_ms=%.6f submit_ms=%.6f "
                 "wait_ms=%.6f reset_buffer_ms=%.6f submit_calls=%llu wait_calls=%llu reset_buffer_calls=%llu "
                 "max_wait_ms=%.6f last_ms=%.6f last_wait_ms=%.6f last_peak=%s last_peak_ms=%.6f slow_sample=%u "
                 "dispatch_calls=%llu barrier_calls=%llu barrier_ms=%.6f\n",
                 index, snapshot.attempts, snapshot.failures, ms(begin.ns + dispatch.ns + barrier.ns + end.ns), ms(begin.ns),
                 ms(dispatch.ns), ms(end.ns), ms(reset_fence.ns), ms(submit.ns), ms(fence_wait.ns), ms(reset_buffer.ns),
                 submit.calls, fence_wait.calls, reset_buffer.calls, ms(snapshot.max_wait_ns), ms(last_ns),
                 ms(call[wait].ns), names[peak], ms(call[peak].ns), slow ? 1u : 0u, dispatch.calls, barrier.calls, ms(barrier.ns));
    std::fflush(stderr);
}

template<bool Timed> struct QueueHostAttempt {
    explicit QueueHostAttempt(Pal::uint32 index) : gpu(index) {}
    ~QueueHostAttempt() noexcept { if constexpr (Timed) ReportQueueHost(gpu, phases, complete); }

    template<class Fn, class... Args>
    decltype(auto) Measure([[maybe_unused]] QueuePhase phase, Fn function, Args&&... args) {
        if constexpr (Timed) {
            auto& cost = phases[static_cast<size_t>(phase)];
            ++cost.calls;
            struct Interval {
                uint64_t& ns;
                QueueHostClock::time_point begin;
                ~Interval() noexcept {
                    ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        QueueHostClock::now() - begin).count());
                }
            } interval{cost.ns, QueueHostClock::now()};
            return function(std::forward<Args>(args)...);
        } else {
            return function(std::forward<Args>(args)...);
        }
    }
    Pal::uint32 gpu;
    QueuePhaseCosts phases{};
    bool complete{};
};

// Opt-in experiment. Query only after a successful queue submission and keep every error terminal.
Pal::Result WaitForModelFence(const FencedQueueCalls& calls, Pal::IDevice& device, const Pal::IFence* fence,
                              Pal::uint64 timeoutNs, Pal::uint32 ordinal) {
    static const unsigned pollUs = [] {
        char value[8]{};
        const auto n = GetEnvironmentVariableA("STRATA_PAL792_FENCE_POLL_US", value, sizeof(value));
        if (!n || n >= sizeof(value)) return 0u;
        char* end = nullptr;
        const auto micros = std::strtoul(value, &end, 10);
        return end != value && *end == '\0' && micros <= 256 ? static_cast<unsigned>(micros) : 0u;
    }();
    const auto wait = [&](Pal::uint64 ns) { return calls.wait_for_queue_fence(&device, 1u, &fence, true, ns); };
    if (!pollUs) return wait(timeoutNs);
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    const auto spinUntil = started + std::chrono::microseconds(pollUs);
    auto status = wait(0);
    while (status == Pal::Result::Timeout && Clock::now() < spinUntil) {
        YieldProcessor();
        status = wait(0);
    }
    // Each ResourceDevice holds its own submission lock until this call completes.
    static uint64_t queries[Pal::MaxDevices]{}, fast[Pal::MaxDevices]{};
    if (ordinal < Pal::MaxDevices) {
        const auto samples = ++queries[ordinal];
        if (status == Pal::Result::Success) ++fast[ordinal];
        if ((samples & (samples - 1)) == 0)
            std::fprintf(stderr,"PAL792_FENCE_POLL gpu=%u samples=%llu ready=%llu budget_us=%u\n", ordinal,
                         static_cast<unsigned long long>(samples), static_cast<unsigned long long>(fast[ordinal]), pollUs);
    }
    if (status != Pal::Result::Timeout) return status;
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count();
    const auto used = static_cast<Pal::uint64>(elapsed);
    return used < timeoutNs ? wait(timeoutNs - used) : status;
}

template<bool Timed>
bool SubmitFencedImpl(Pal::IDevice& device, Pal::uint32 index, const FencedQueueCalls& calls, void* queue,
                  void* cmd_buffer, void* fence, const KernelMemory* memory) {
    auto* const old_buffer = static_cast<Pal::ICmdBuffer*>(cmd_buffer);
    auto* old_fence = static_cast<Pal::IFence*>(fence);
    const Pal::IFence* const wait_fence = old_fence;
    Pal::PerSubQueueSubmitInfo sub_queue{};
    sub_queue.cmdBufferCount = 1;
    sub_queue.ppCmdBuffers = &old_buffer;
    Pal::MultiSubmitInfo submit_info{};
    submit_info.pPerSubQueueInfo = &sub_queue;
    submit_info.perSubQueueInfoCount = 1;
    submit_info.fenceCount = 1;
    submit_info.ppFences = &old_fence;

    constexpr Pal::uint64 FenceTimeoutNs = 5'000'000'000ULL;
    const Pal::CmdBufferBuildInfo build_info{};
    bool prepare_probe = memory != nullptr;
    bool externally_owned = memory && memory->buffers;
#if defined(STRATA_PAL792_HSA_MODULES) || defined(STRATA_PAL792_STAGED_VRAM)
    prepare_probe = memory && !memory->module_dispatch;
    externally_owned = externally_owned || (memory && memory->module_dispatch);
    if (memory && memory->module_dispatch && (!memory->module_dispatch_count ||
        (memory->module_dispatch_count > 1 && !calls.kernel_barrier))) return false;
#endif
    const unsigned rounds = externally_owned || (memory && memory->request) ? 1 : 2;
    for (unsigned attempt = 1; attempt <= rounds; ++attempt) {
        TracePal("device[%u] %s submission %u\n", index, memory ? "AQL arithmetic" : "Empty command", attempt);
        KernelDispatchPacket packet;
        if (prepare_probe && !PrepareKernel(*memory, index, attempt, packet)) {
            return false;
        }
        QueueHostAttempt<Timed> timing(index);
        if (!QueueResult(index, "CmdBuffer Begin", timing.Measure(QueuePhase::Begin, calls.start_recording,
                                                                  cmd_buffer, build_info))) {
            return false;
        }
        if (memory) {
            pal57::DispatchAqlParams dispatch_params{};
            dispatch_params.pAqlPacket = &packet;
            dispatch_params.pCpuAqlCode = pal57::ProbeKernelDescriptor.data();
            dispatch_params.kernargSegmentSize = KernelArgsStorageSize;
#if defined(STRATA_PAL792_HSA_MODULES) || defined(STRATA_PAL792_STAGED_VRAM)
            if (memory->module_dispatch) {
                for (uint32_t n = 0; n < memory->module_dispatch_count; ++n) {
                    if (n != 0) {
                        timing.Measure(QueuePhase::Barrier, pal57::RecordComputeBarrier,
                                       calls.kernel_barrier, cmd_buffer);
                    }
                    const auto& dispatch = memory->module_dispatch[n];
                    dispatch_params.pAqlPacket = &dispatch.packet;
                    dispatch_params.pCpuAqlCode = dispatch.descriptor;
                    dispatch_params.kernargSegmentSize = dispatch.padded_arg_bytes;
                    // Overwrite each field for every packet, including zero-scratch packets in a batch.
                    dispatch_params.hsaQueueVa = dispatch.queue_va;
                    dispatch_params.scratchAddr = dispatch.scratch_va;
                    dispatch_params.scratchSize = dispatch.scratch_bytes;
                    dispatch_params.scratchOffset = 0; // This queue owns its whole allocation.
                    dispatch_params.workitemPrivateSegmentSize = dispatch.packet.private_segment_size;
                    timing.Measure(QueuePhase::Dispatch, calls.dispatch, cmd_buffer, dispatch_params);
                }
            } else
#endif
            {
                timing.Measure(QueuePhase::Dispatch, calls.dispatch, cmd_buffer, dispatch_params);
            }
            TracePal("device[%u] CmdDispatchAql recorded\n", index);
        }
        if (!QueueResult(index, "CmdBuffer End", timing.Measure(QueuePhase::End, calls.end_recording, cmd_buffer)) ||
            !QueueResult(index, "ResetFences", timing.Measure(QueuePhase::ResetFence, calls.reset_queue_fence,
                                                              &device, 1u, &old_fence))) {
            return false;
        }
        if (!QueueResult(index, "Queue Submit", timing.Measure(QueuePhase::Submit, calls.queue_submit, queue, submit_info)) ||
            !QueueResult(index, "WaitForFences", timing.Measure(QueuePhase::Wait, WaitForModelFence,
                                                                calls, device, wait_fence, FenceTimeoutNs, index))) {
            // Destruction of in-flight PAL objects races the GPU. Propagate to the
            // outer boundary without freeing the queue, arena or platform.
            std::fprintf(stderr, "device[%u] Completion unconfirmed after Submit\n", index);
            throw SubmissionUnconfirmed{};
        }
        if (!QueueResult(index, "CmdBuffer Reset", timing.Measure(QueuePhase::ResetBuffer, calls.reset_buffer,
                                                                  cmd_buffer, nullptr, false))) {
            return false;
        }
        timing.complete = true;
        if (memory && !externally_owned && !VerifyKernel(*memory, index, attempt)) {
            return false;
        }
    }
    return true;
}

bool SubmitFenced(Pal::IDevice& device, Pal::uint32 index, const FencedQueueCalls& calls, void* queue,
                  void* cmd_buffer, void* fence, const KernelMemory* memory) {
    static const bool timed = [] {
        char flag[2]{};
        return GetEnvironmentVariableA("STRATA_PAL792_KERNEL_HOST_TIMING", flag, sizeof(flag)) == 1 && flag[0] == '1';
    }();
    if (timed) return SubmitFencedImpl<true>(device, index, calls, queue, cmd_buffer, fence, memory);
    return SubmitFencedImpl<false>(device, index, calls, queue, cmd_buffer, fence, memory);
}

bool ProbeFencedSubmission(Pal::IDevice& device, Pal::uint32 index, std::uintptr_t module,
                           void* queue, void* cmd_buffer, std::size_t cmd_bytes, const KernelMemory* memory) {
    const auto factory = ReadFenceFactory(device, module);
    const auto calls = ReadQueueCalls(device, cmd_buffer, cmd_bytes, queue, index, module);
    if (!factory.create || !calls.dispatch) return false;
    const LegacyFenceCreateInfo info{};
    return ProbeResource(device, index, "Fence", module, rva::DestroyFence, &info,
                         [&](const Pal::IDevice* dev, const void*, Pal::Result* result) { return factory.size(dev, result); },
                         factory.create, [&](void* fence, std::size_t bytes) {
        return bytes == 0x28 && SubmitFenced(device, index, calls, queue, cmd_buffer, fence, memory);
    });
}

bool ProbeCommandObjects(Pal::IDevice& device, Pal::uint32 index, const DeviceCalls& calls,
                         void* queue = nullptr, const KernelMemory* memory = nullptr) {
    const LegacyCmdAllocatorCreateInfo allocator;
    return ProbeResource(device, index, "CmdAllocator", calls.module, rva::DestroyCmdAllocator, &allocator,
                         calls.get_cmd_allocator_size, calls.create_cmd_allocator,
                         [&](void* object, std::size_t) {
        const LegacyCmdBufferCreateInfo buffer{object};
        return ProbeResource(device, index, "CmdBuffer", calls.module, rva::DestroyCmdBuffer, &buffer,
                             calls.get_cmd_buffer_size, calls.create_cmd_buffer,
                             [&](void* cmd_buffer, std::size_t bytes) {
            if (!queue) return InspectDispatchAql(cmd_buffer, bytes, index, calls.module) != nullptr;
            return ProbeFencedSubmission(device, index, calls.module, queue, cmd_buffer, bytes, memory);
        });
    });
}
bool ProbeMemoryMapping(void* object, Pal::uint32 index, std::uintptr_t module) {
    const auto [map, unmap] = ReadMemoryCalls(object, index, module);
    if (!map) {
        return false;
    }
    std::array<std::uint32_t, 32> pattern{};
    for (std::size_t word = 0; word < pattern.size(); ++word) {
        pattern[word] = 0x55210000u + index * 0x1000u + static_cast<std::uint32_t>(word * 3);
    }
    void* address{};
    const auto mapped = map(object, &address);
    TracePal("device[%u] GpuMemory Map=%d\n", index, static_cast<int>(mapped));
    if (mapped != Pal::Result::Success) {
        return false;
    }
    const bool writable = IsWritableRange(address, sizeof(pattern));
    if (writable) {
        std::memcpy(address, pattern.data(), sizeof(pattern));
    }
    const auto unmapped = unmap(object);
    TracePal("device[%u] GpuMemory Unmap=%d\n", index, static_cast<int>(unmapped));
    if (unmapped != Pal::Result::Success || !writable) {
        return false;
    }

    address = nullptr;
    const auto remapped = map(object, &address);
    TracePal("device[%u] GpuMemory Remap=%d\n", index, static_cast<int>(remapped));
    if (remapped != Pal::Result::Success) {
        return false;
    }
    const bool verified = IsWritableRange(address, sizeof(pattern)) &&
                          std::memcmp(address, pattern.data(), sizeof(pattern)) == 0;
    const auto unmapped_again = unmap(object);
    TracePal("device[%u] GpuMemory UnmapAfterRemap=%d verified_bytes=%zu\n", index,
                static_cast<int>(unmapped_again), verified ? sizeof(pattern) : 0);
    return verified && unmapped_again == Pal::Result::Success;
}

bool ProbeQueueIdle(void* object, Pal::uint32 index, std::uintptr_t module) {
    using WaitCall = Pal::Result (*)(void*);
    const auto address = ReadObjectMethod(object, module, 0x18);
    if (!rva::QueueWaitIdle.Matches(module, address)) {
        TracePal("device[%u] Queue WaitIdle ABI mismatch\n", index);
        return false;
    }
    const auto result = reinterpret_cast<WaitCall>(address)(object);
    TracePal("device[%u] Queue WaitIdle=%d\n", index, static_cast<int>(result));
    return result == Pal::Result::Success;
}

bool ProbeResidentArithmetic(Pal::IDevice& device, Pal::uint32 index, const DeviceCalls& calls,
                             void* queue_object, const KernelMemory& memory) {
    using AddRefs = Pal::Result (*)(Pal::IDevice*, Pal::uint32, const Pal::GpuMemoryRef*, Pal::IQueue*, Pal::uint32);
    using RemoveRefs = Pal::Result (*)(Pal::IDevice*, Pal::uint32, Pal::IGpuMemory* const*, Pal::IQueue*);
    // 23.Q4 Queue::flush and removeCmdMemRef use these legacy slots and the same queue.
    const auto add_entry = ReadObjectMethod(&device, calls.module, 0x98);
    const auto remove_entry = ReadObjectMethod(&device, calls.module, 0xa0);
    if (!rva::AddGpuMemoryReferences.Matches(calls.module, add_entry) || !rva::RemoveGpuMemoryReferences.Matches(calls.module, remove_entry)) {
        std::fprintf(stderr, "device[%u] GPU memory reference ABI mismatch\n", index);
        return false;
    }
    auto* queue = static_cast<Pal::IQueue*>(queue_object);
    Pal::GpuMemoryRef ref{};
    ref.pGpuMemory = static_cast<Pal::IGpuMemory*>(memory.object);
    const auto add_refs = reinterpret_cast<AddRefs>(add_entry);
    const auto remove_refs = reinterpret_cast<RemoveRefs>(remove_entry);
    if (!QueueResult(index, "AddGpuMemoryReferences", add_refs(&device, 1, &ref, queue, Pal::GpuMemoryRefCantTrim))) {
        return false;
    }
    const bool verified = ProbeCommandObjects(device, index, calls, queue_object, &memory);
    return QueueResult(index, "RemoveGpuMemoryReferences", remove_refs(&device, 1, &ref.pGpuMemory, queue)) && verified;
}

bool ProbeDeviceResources(Pal::IDevice& device, Pal::uint32 index, ProbeMode mode,
                          const TransformRequest* request) {
    DeviceCalls calls;
    if (!ReadDeviceCalls(device, calls)) {
        return false;
    }
    const LegacyQueueCreateInfo queue;
    TracePal("device[%u] QueueCreateInfo aqlQueue=%u\n", index, queue.flags & 1u);
    const auto probe_queue = [&](const KernelMemory* memory) {
        return ProbeResource(device, index, "Queue", calls.module, rva::DestroyQueue, &queue,
                             calls.get_queue_size, calls.create_queue, [&](void* object, std::size_t) {
            if (!ProbeQueueIdle(object, index, calls.module)) {
                return false;
            }
            if (memory) {
                return ProbeResidentArithmetic(device, index, calls, object, *memory);
            }
            return mode == ProbeMode::Memory || ProbeCommandObjects(device, index, calls, object);
        });
    };
    const LegacyGpuMemoryCreateInfo gpu_memory;
    const bool memory_ok = ProbeResource(device, index, "GpuMemory", calls.module, rva::DestroyGpuMemory, &gpu_memory,
                                         calls.get_gpu_memory_size, calls.create_gpu_memory,
                                         [&](void* object, std::size_t) {
        if (!ProbeMemoryMapping(object, index, calls.module)) {
            return false;
        }
        if (mode != ProbeMode::Arithmetic) {
            return true;
        }
        KernelMemory memory{};
        return InspectKernelMemory(object, index, calls.module, request, memory) && probe_queue(&memory);
    });
    if (!memory_ok || mode == ProbeMode::Arithmetic) {
        return memory_ok;
    }
    return probe_queue(nullptr) && (mode != ProbeMode::Memory || ProbeCommandObjects(device, index, calls));
}
Pal792Compute::Status RunDevices(ProbeMode mode, const TransformRequest* request) {
    using namespace Pal792Compute;
    const auto platform_size = Pal::GetPlatformSize();
    if (platform_size != 0x2cd0) return DriverUnavailable;
    void* const storage = VirtualAlloc(nullptr, platform_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!storage) return OutOfMemory;
    Pal::PlatformCreateInfo info{};
    info.pSettingsPath = "OCL";
    info.flags.u32All = 0x49;
    info.clientApiId = Pal::ClientApi::Hip;
    info.maxSvmSize = 64 * GiB;
    Pal::IPlatform* platform = nullptr;
    const auto created = Pal::CreatePlatform(info, storage, &platform);
    TracePal("CreatePlatform=%d\n", static_cast<int>(created));
    if (created != Pal::Result::Success || !platform) {
        VirtualFree(storage, 0, MEM_RELEASE);
        return PlatformFailure;
    }

    std::array<Pal::IDevice*, Pal::MaxDevices> devices{};
    Pal::uint32 count = 0;
    const auto enumerated = platform->EnumerateDevices(&count, devices.data());
    TracePal("EnumerateDevices=%d count=%u\n", static_cast<int>(enumerated), count);
    const bool valid_count = enumerated == Pal::Result::Success && count > 0 && count <= devices.size();
    const bool invalid_ordinal = valid_count && request && request->ordinal >= count;
    const bool check_devices = valid_count && (request ? !invalid_ordinal : count == 2);
    std::array<bool, Pal::MaxDevices> initialized{};
    Pal::uint32 passed = 0;
    if (check_devices) {
        for (Pal::uint32 index = 0; index < count; ++index) {
            if (devices[index] && ProbeDevice(*devices[index], index, initialized[index])) {
                ++passed;
            }
        }
    }
    Pal::uint32 resources_passed = 0;
    if (check_devices && passed == count) {
        for (Pal::uint32 index = 0; index < count; ++index) {
            if (request && index != request->ordinal) continue;
            if (ProbeDeviceResources(*devices[index], index, mode, request)) {
                ++resources_passed;
            }
        }
    }
    // Cleanup releases an SVM VA range across every enumerated device. The old platform
    // destructor nulls each slot after deleting it, so release all ranges first.
    Pal::uint32 cleaned = 0;
    if (check_devices) {
        for (Pal::uint32 index = 0; index < count; ++index) {
            DeviceCalls calls;
            if (!initialized[index] || !ReadDeviceCalls(*devices[index], calls)) {
                continue;
            }
            const auto result = calls.cleanup(devices[index]);
            TracePal("device[%u] Cleanup=%d\n", index, static_cast<int>(result));
            if (result == Pal::Result::Success) {
                ++cleaned;
            }
        }
    }
    TracePal("Platform Destroy start\n");
    platform->Destroy();
    TracePal("Platform Destroy complete\n");
    VirtualFree(storage, 0, MEM_RELEASE);
    TracePal("InitializedRadeonProVII=%u\n", passed);
    if (mode == ProbeMode::Arithmetic) {
        TracePal("RadeonProVIIWithVerifiedArithmetic=%u\n", resources_passed);
    } else if (mode == ProbeMode::EmptySubmission) {
        TracePal("RadeonProVIIWithFencedQueueSubmit=%u\n", resources_passed);
    } else {
        TracePal("RadeonProVIIWithMappedMemoryIdleQueueAndCmdBuffer=%u\n", resources_passed);
    }
    if (invalid_ordinal) return InvalidDevice;
    const auto required = request ? 1u : count;
    return check_devices && passed == count && cleaned == count && resources_passed == required
        ? Success : ComputeFailure;
}
} // namespace

#ifdef STRATA_PAL792_PERSISTENT_RESOURCES
// The lifetime adapter uses the same validated raw Windows PAL ABI as the one-shot probe.
#include "clr-compute/Pal792Resources.inl"
#ifdef STRATA_PAL792_NATIVE_HOST
#include "clr-host-memory/Pal792Host.inl"
#endif
#ifdef STRATA_PAL792_HSA_MODULES
#include "clr-compute-modules/ModuleResources.inl"
#endif
#endif

#ifdef STRATA_PAL792_CLR_COMPUTE
extern "C" __declspec(dllexport) Pal792Compute::Status strataPal792TransformF32(
    std::uint32_t ordinal, const float* input, float* output, std::uint32_t count) noexcept {
    using namespace Pal792Compute;
    if (!input || !output || count == 0 || count > ElementCount) return InvalidArgument;
#ifdef STRATA_PAL792_PERSISTENT_RESOURCES
    static_assert(static_cast<int>(CompletionUnknown) == Pal792CompletionUnknown);
    return static_cast<Status>(WithResourceLock([&](ResourceState& state) -> int {
        if (state.session) return ComputeFailure;
        std::array<float, ElementCount> result{};
        const TransformRequest request{ordinal, input, result.data(), count};
        const auto status = RunDevices(ProbeMode::Arithmetic, &request);
        if (status == Success) std::copy_n(result.begin(), count, output);
        return status;
    }));
#else
    static std::mutex lock;
    static bool quarantined = false;
    try {
        std::lock_guard guard(lock);
        if (quarantined) return CompletionUnknown;
        std::array<float, ElementCount> result{};
        const TransformRequest request{ordinal, input, result.data(), count};
        try {
            const auto status = RunDevices(ProbeMode::Arithmetic, &request);
            if (status == Success) std::copy_n(result.begin(), count, output);
            return status;
        } catch (const SubmissionUnconfirmed&) {
            quarantined = true;
            return CompletionUnknown;
        } catch (...) {
            quarantined = true;
            return ComputeFailure;
        }
    } catch (...) {
        return ComputeFailure;
    }
#endif
}
#else
int main(int argc, char** argv) {
    ProbeMode mode = ProbeMode::Memory;
    if (argc == 2 && std::strcmp(argv[1], "--submit-empty") == 0) {
        mode = ProbeMode::EmptySubmission;
    } else if (argc == 2 && std::strcmp(argv[1], "--dispatch-arithmetic") == 0) {
        mode = ProbeMode::Arithmetic;
    } else if (argc != 1) {
        std::fprintf(stderr, "Usage: Pal57DeviceProbe.exe [--submit-empty|--dispatch-arithmetic]\n");
        return 1;
    }
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter(ReportUnhandled);
    try {
        return RunDevices(mode, nullptr);
    } catch (const SubmissionUnconfirmed&) {
        return Pal792Compute::CompletionUnknown;
    }
}
#endif
