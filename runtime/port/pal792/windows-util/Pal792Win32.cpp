// Host-side PAL utilities used by the Windows ROCclr client.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "palMutex.h"
#include "palEvent.h"
#include "palSysMemory.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <malloc.h>

namespace Util {
namespace {

bool ValidAlignment(size_t alignment)
{
    return alignment != 0 && (alignment & (alignment - 1)) == 0;
}

void* AllocateAligned(size_t bytes, size_t alignment, bool zeroMemory)
{
    if (!ValidAlignment(alignment)) return nullptr;
    if (alignment < sizeof(void*)) alignment = sizeof(void*);
    // MSVC's CRT rejects a zero size. Match the PAL allocator's round-up and
    // leave room for the CRT's alignment adjustment and original pointer.
    if (bytes == 0) bytes = 1;
    const size_t padding = alignment - 1;
    if (bytes > _HEAP_MAXREQ - padding) return nullptr;
    const size_t rounded = (bytes + padding) & ~padding;
    if (rounded > _HEAP_MAXREQ - padding - sizeof(void*)) return nullptr;
    void* memory = _aligned_malloc(rounded, alignment);
    if (memory != nullptr && zeroMemory) std::memset(memory, 0, rounded);
    return memory;
}

void* PAL_STDCALL AllocateDefault(void*, size_t bytes, size_t alignment, SystemAllocType)
{
    return AllocateAligned(bytes, alignment, false);
}

void PAL_STDCALL FreeDefault(void*, void* memory)
{
    _aligned_free(memory);
}

const SYSTEM_INFO& SystemInfo()
{
    static const SYSTEM_INFO info = [] { SYSTEM_INFO value{}; GetSystemInfo(&value); return value; }();
    return info;
}

Result ValidatePageRange(void* address, size_t bytes)
{
    if (address == nullptr) return Result::ErrorInvalidPointer;
    const auto start = reinterpret_cast<uintptr_t>(address);
    const auto page = SystemInfo().dwPageSize;
    if (bytes == 0 || start % page != 0 || bytes % page != 0 || start > UINTPTR_MAX - bytes) {
        return Result::ErrorInvalidValue;
    }
    return Result::Success;
}

} // namespace

void Mutex::Lock() { EnterCriticalSection(&m_osMutex); }
bool Mutex::TryLock() { return TryEnterCriticalSection(&m_osMutex) != FALSE; }
void Mutex::Unlock() { LeaveCriticalSection(&m_osMutex); }

void RWLock::LockForRead() { AcquireSRWLockShared(&m_osRWLock); }
void RWLock::LockForWrite() { AcquireSRWLockExclusive(&m_osRWLock); }
bool RWLock::TryLockForRead() { return TryAcquireSRWLockShared(&m_osRWLock) != FALSE; }
bool RWLock::TryLockForWrite() { return TryAcquireSRWLockExclusive(&m_osRWLock) != FALSE; }
void RWLock::UnlockForRead() { ReleaseSRWLockShared(&m_osRWLock); }
void RWLock::UnlockForWrite() { ReleaseSRWLockExclusive(&m_osRWLock); }

static_assert(sizeof(LONG) == sizeof(uint32) && alignof(LONG) == alignof(uint32));
uint32 AtomicIncrement(volatile uint32* value)
{
    return static_cast<uint32>(InterlockedIncrement(reinterpret_cast<volatile LONG*>(value)));
}
uint32 AtomicDecrement(volatile uint32* value)
{
    return static_cast<uint32>(InterlockedDecrement(reinterpret_cast<volatile LONG*>(value)));
}

const Event::EventHandle Event::InvalidEvent = nullptr;
Event::Event() : m_hEvent(InvalidEvent), m_isReference(false) {}
Event::~Event()
{
    if (m_hEvent != InvalidEvent && !m_isReference) CloseHandle(m_hEvent);
}

Result Event::Init(const EventCreateFlags& flags)
{
    if (m_hEvent != InvalidEvent || flags.reserved != 0) return Result::ErrorInvalidValue;
    if (flags.semaphore) return Result::Unsupported;
    m_hEvent = CreateEventW(nullptr, flags.manualReset, flags.initiallySignaled, nullptr);
    return m_hEvent ? Result::Success : Result::ErrorInitializationFailed;
}

Result Event::Set() const
{
    if (m_hEvent == InvalidEvent) return Result::ErrorUnavailable;
    return SetEvent(m_hEvent) ? Result::Success : Result::ErrorUnknown;
}

Result Event::Reset() const
{
    if (m_hEvent == InvalidEvent) return Result::ErrorUnavailable;
    return ResetEvent(m_hEvent) ? Result::Success : Result::ErrorUnknown;
}

Result Event::Wait(float seconds) const
{
    if (!(seconds >= 0.0f)) return Result::ErrorInvalidValue; // includes NaN
    if (m_hEvent == InvalidEvent) return Result::ErrorUnavailable;
    double remaining = std::ceil(static_cast<double>(seconds) * 1000.0);
    constexpr DWORD maxFinite = INFINITE - 1;
    for (;;) {
        const DWORD interval = std::isinf(seconds) ? INFINITE :
            (remaining > maxFinite ? maxFinite : static_cast<DWORD>(remaining));
        switch (WaitForSingleObject(m_hEvent, interval)) {
        case WAIT_OBJECT_0: return Result::Success;
        case WAIT_TIMEOUT:
            if (remaining <= interval) return Result::Timeout;
            remaining -= interval;
            break;
        default: return Result::ErrorUnknown;
        }
    }
}

void* GenericAllocator::Alloc(const AllocInfo& info)
{
    return AllocateAligned(info.bytes, info.alignment, info.zeroMem);
}
void GenericAllocator::Free(const FreeInfo& info)
{
    _aligned_free(info.pClientMem);
}
Result OsInitDefaultAllocCallbacks(AllocCallbacks* callbacks)
{
    if (!callbacks) return Result::ErrorInvalidPointer;
    callbacks->pfnAlloc = AllocateDefault;
    callbacks->pfnFree = FreeDefault;
    return Result::Success;
}

size_t VirtualPageSize() { return SystemInfo().dwPageSize; }

Result VirtualReserve(size_t bytes, void** output, void* requested, size_t alignment)
{
    if (!output) return Result::ErrorInvalidPointer;
    if (bytes == 0 || bytes % VirtualPageSize() != 0 || !ValidAlignment(alignment)) {
        return Result::ErrorInvalidValue;
    }
    const auto granularity = SystemInfo().dwAllocationGranularity;
    const auto address = reinterpret_cast<uintptr_t>(requested);
    if (requested && (address % granularity != 0 || address % alignment != 0 || address > UINTPTR_MAX - bytes)) {
        return Result::ErrorInvalidValue;
    }
    void* base;
    if (requested || alignment <= granularity) {
        base = VirtualAlloc(requested, bytes, MEM_RESERVE, PAGE_NOACCESS);
    } else {
        MEM_ADDRESS_REQUIREMENTS requirements{};
        requirements.Alignment = alignment;
        MEM_EXTENDED_PARAMETER parameter{};
        parameter.Type = MemExtendedParameterAddressRequirements;
        parameter.Pointer = &requirements;
        base = VirtualAlloc2(GetCurrentProcess(), nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS, &parameter, 1);
    }
    if (!base) return Result::ErrorOutOfMemory;
    *output = base;
    return Result::Success;
}

Result VirtualCommit(void* address, size_t bytes, bool isExecutable)
{
    const Result check = ValidatePageRange(address, bytes);
    if (check != Result::Success) return check;
    const DWORD protection = isExecutable ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    return VirtualAlloc(address, bytes, MEM_COMMIT, protection) == address ? Result::Success : Result::ErrorOutOfMemory;
}

Result VirtualDecommit(void* address, size_t bytes)
{
    const Result check = ValidatePageRange(address, bytes);
    if (check != Result::Success) return check;
    return VirtualFree(address, bytes, MEM_DECOMMIT) ? Result::Success : Result::ErrorUnknown;
}

Result VirtualRelease(void* address, size_t bytes)
{
    const Result check = ValidatePageRange(address, bytes);
    if (check != Result::Success) return check;
    // MEM_RELEASE ignores caller sizes and only accepts the original allocation
    // base. Verify the entire requested reservation before handing it to Windows.
    const auto start = reinterpret_cast<uintptr_t>(address);
    const auto end = start + bytes;
    MEMORY_BASIC_INFORMATION region{};
    for (auto current = start; current < end; current += region.RegionSize) {
        if (!VirtualQuery(reinterpret_cast<void*>(current), &region, sizeof(region)) ||
            region.AllocationBase != address || region.RegionSize == 0 || region.RegionSize > end - current) {
            return Result::ErrorInvalidValue;
        }
    }
    if (VirtualQuery(reinterpret_cast<void*>(end), &region, sizeof(region)) && region.AllocationBase == address) {
        return Result::ErrorInvalidValue;
    }
    return VirtualFree(address, 0, MEM_RELEASE) ? Result::Success : Result::ErrorUnknown;
}

} // namespace Util
