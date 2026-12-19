#pragma once

// Evidence for the private interface in the two verified PAL layouts. Ranges for
// non-leaf routines cover their x64 unwind interval. Entries without unwind
// metadata cover the first 128 bytes. Tables are hashed as image-relative targets.
struct PrivateEntry { Pal792::DeviceRvas::Pair rva; DWORD bytesA, bytesB; };
constexpr PrivateEntry kPrivateEntries[] = {
    {Pal792::DeviceRvas::GetProperties, 57, 57},
    {Pal792::DeviceRvas::GetPublicSettings, 128, 128},
    {Pal792::DeviceRvas::CommitSettingsAndInit, 182, 182},
    {Pal792::DeviceRvas::Finalize, 726, 726},
    {Pal792::DeviceRvas::Cleanup, 451, 451},
    {Pal792::DeviceRvas::GetGpuMemoryHeapProperties, 128, 128},
    {Pal792::DeviceRvas::AddGpuMemoryReferences, 635, 635},
    {Pal792::DeviceRvas::RemoveGpuMemoryReferences, 37, 37},
    {Pal792::DeviceRvas::ResetFences, 89, 89},
    {Pal792::DeviceRvas::WaitForFences, 104, 104},
    {Pal792::DeviceRvas::GetQueueSize, 198, 198},
    {Pal792::DeviceRvas::CreateQueue, 150, 150},
    {Pal792::DeviceRvas::GetGpuMemorySize, 51, 51},
    {Pal792::DeviceRvas::CreateGpuMemory, 104, 104},
    {Pal792::DeviceRvas::GetPinnedGpuMemorySize, 51, 51},
    {Pal792::DeviceRvas::CreatePinnedGpuMemory, 40, 40},
    {Pal792::DeviceRvas::GetSvmGpuMemorySize, 51, 51},
    {Pal792::DeviceRvas::CreateSvmGpuMemory, 66, 66},
    {Pal792::DeviceRvas::GetFenceSize, 128, 128},
    {Pal792::DeviceRvas::CreateFence, 158, 158},
    {Pal792::DeviceRvas::GetCmdAllocatorSize, 128, 128},
    {Pal792::DeviceRvas::CreateCmdAllocator, 179, 179},
    {Pal792::DeviceRvas::GetCmdBufferSize, 117, 117},
    {Pal792::DeviceRvas::CreateCmdBuffer, 130, 130},
    {Pal792::DeviceRvas::QueryWorkStationCaps, 128, 128},
    {Pal792::DeviceRvas::DestroyQueue, 103, 103},
    {Pal792::DeviceRvas::QueueSubmit, 128, 128},
    {Pal792::DeviceRvas::QueueWaitIdle, 46, 46},
    {Pal792::DeviceRvas::DestroyGpuMemory, 128, 128},
    {Pal792::DeviceRvas::MapMemory, 25, 25},
    {Pal792::DeviceRvas::UnmapMemory, 128, 128},
    {Pal792::DeviceRvas::DestroyCmdAllocator, 128, 128},
    {Pal792::DeviceRvas::DestroyCmdBuffer, 37, 37},
    {Pal792::DeviceRvas::BeginCmdBuffer, 101, 101},
    {Pal792::DeviceRvas::EndCmdBuffer, 25, 25},
    {Pal792::DeviceRvas::ResetCmdBuffer, 81, 81},
    {Pal792::DeviceRvas::CmdBarrier, 239, 239},
    {Pal792::DeviceRvas::DestroyFence, 128, 128},
    {Pal792::DeviceRvas::CmdDispatchAql, 2012, 1955},
    {{0x4a95f0, 0x45b630}, 20, 20}, // GetPlatformSize
    {{0x4a93f0, 0x45b430}, 180, 180}, // CreatePlatform
    {{0x4ff6e0, 0x4b0b10}, 88, 88}, // DeviceTable slot 15
};
