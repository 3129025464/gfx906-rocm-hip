#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include "palLib.h"
#include "palPlatform.h"
#include "Pal792Inventory.h"
#include "Pal792DeviceRvas.h"
#include "Pal792PeImage.h"
#include "Pal792Catalog.h"
#include "Pal792ComgrAbi.h"
#include "Pal792LayoutEvidence.h"

#include <cstdio>

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>

namespace {

struct PlatformRvas {
    std::uintptr_t platform_size_rva, create_platform_rva;
    std::uintptr_t device_table_rva, get_properties_rva;
};

struct ProviderProfile {
    Pal792::ProviderId id;
    PlatformRvas rvas;
    DWORD device_entries, command_entries;
    std::array<BYTE, 32> interface_hash;
};

constexpr ProviderProfile kLayouts[] = {
    {Pal792::ProviderId::LayoutA, {0x4a95f0, 0x4a93f0, 0x9a6680, 0x4ffa10}, 181, 168,
     {0x48,0x70,0x1e,0x59,0x29,0x12,0x47,0xea,0x22,0xf6,0x37,0x75,0x1d,0xd8,0x6a,0x5b,
      0x89,0x79,0xdd,0x43,0xae,0xbf,0x94,0xfc,0xac,0x09,0xfd,0x05,0x0a,0x02,0xe6,0x15}},
    {Pal792::ProviderId::LayoutB, {0x45b630, 0x45b430, 0x8a42c0, 0x4b0e40}, 179, 168,
     {0x38,0xce,0xbb,0x41,0xaf,0x18,0x3e,0x09,0xc4,0xcc,0xd1,0x95,0x21,0x57,0x59,0x6e,
      0xcd,0x14,0x96,0xff,0xc1,0x15,0x27,0xc6,0xa8,0xb9,0xc5,0xe5,0x39,0xec,0x1e,0x7e}},
};

bool HashTable(const PalPeImage& image, PalLayoutHash& hash, DWORD table, DWORD count) {
    const BYTE* data = image.Region(table, (std::size_t(count) + 1) * sizeof(ULONGLONG));
    if (!data) return false;
    // Check every slot and the end of the table. Normalize preferred VAs to RVAs so
    // the table signature reflects the interface rather than the preferred image base.
    for (DWORD i=0; i<=count; ++i) {
        ULONGLONG target{};
        std::memcpy(&target, data + i*sizeof(target), sizeof(target));
        const auto base = image.Header().ImageBase;
        const ULONGLONG rva = target - base;
        const auto slot = static_cast<DWORD>(rva);
        const bool valid = target >= base && rva == slot && image.Region(slot, 1, true);
        if (i == count) return !valid;
        if (!valid || !hash.Add(reinterpret_cast<const BYTE*>(&slot), sizeof(slot))) return false;
    }
    return false;
}

const ProviderProfile* IdentifyLayout(const LockedFile& file) {
    const PalPeImage image(file);
    for (const auto& layout : kLayouts) {
        PalLayoutHash hash;
        const auto table = static_cast<DWORD>(Pal792::DeviceRvas::ComputeBufferTable.ForLayout(layout.id));
        if (!HashTable(image, hash, static_cast<DWORD>(layout.rvas.device_table_rva), layout.device_entries) ||
            !HashTable(image, hash, table, layout.command_entries)) continue;
        bool ok = true;
        for (const auto& entry : kPrivateEntries) {
            const DWORD length = layout.id == Pal792::ProviderId::LayoutA ? entry.bytesA : entry.bytesB;
            const auto rva = static_cast<DWORD>(entry.rva.ForLayout(layout.id));
            if (!hash.Add(image.Region(rva, length, true), length)) { ok = false; break; }
        }
        if (ok && hash.Matches(layout.interface_hash)) return &layout;
    }
    return nullptr;
}

void PalDiagnostic(const char* text) noexcept {
    wchar_t value[2]{};
    if (GetEnvironmentVariableW(L"ROCM_GFX906_PAL_LOG", value, 2) == 1 && value[0] == L'1')
        std::fprintf(stderr, "[gfx906 PAL] %s\n", text);
}


constexpr std::size_t kLegacyPlatformSize = 0x2cd0;

static_assert(PAL_CLIENT_INTERFACE_MAJOR_VERSION == 792);
static_assert(sizeof(Pal::PlatformCreateInfo) == 0x30);
static_assert(offsetof(Pal::PlatformCreateInfo, pSettingsPath) == 0x10);
static_assert(offsetof(Pal::PlatformCreateInfo, flags) == 0x18);
static_assert(offsetof(Pal::PlatformCreateInfo, clientApiId) == 0x1c);
static_assert(offsetof(Pal::PlatformCreateInfo, maxSvmSize) == 0x28);

std::filesystem::path ModulePath(HMODULE module) {
    std::array<wchar_t, 32768> path;
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    return (length == 0 || length >= path.size()) ? std::filesystem::path{}
                                                  : std::filesystem::path(path.data(), path.data() + length);
}

struct PalMethods {
    HMODULE module{};
    const ProviderProfile* provider{};
    decltype(&Pal::GetPlatformSize) get_size{};
    decltype(&Pal::CreatePlatform) create{};
};

const char kModuleAnchor = 0;

bool ExecutableAddress(HMODULE module, const void* address) noexcept {
    MEMORY_BASIC_INFORMATION page{};
    if (!VirtualQuery(address, &page, sizeof(page)) || page.AllocationBase != module ||
        page.State != MEM_COMMIT || page.Type != MEM_IMAGE || (page.Protect & PAGE_GUARD)) {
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

PalMethods LoadLegacyPal() {
    HMODULE owner{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&kModuleAnchor), &owner)) {
        return {};
    }
    auto directory = ModulePath(owner).parent_path();
    if (directory.empty()) {
        return {};
    }
    // A packaged SDK need not redistribute the display driver's PAL and its paired COMGR.
    // Existing standalone profiles can still provide a pinned pair next to the HIP runtime.
    if (!std::filesystem::exists(directory / L"amdhip64.dll") &&
        !std::filesystem::exists(directory / L"amd_comgr.dll")) {
        std::array<wchar_t, 32768> system_directory;
        const UINT length = GetSystemDirectoryW(system_directory.data(), static_cast<UINT>(system_directory.size()));
        if (length == 0 || length >= system_directory.size()) {
            return {};
        }
        directory = system_directory.data();
    }
    const auto pal_path = directory / L"amdhip64.dll";
    const auto comgr_path = directory / L"amd_comgr.dll";
    const LockedFile pal_file(pal_path);
    const LockedFile comgr_file(comgr_path);
    if (!pal_file.At(0,1) || !comgr_file.At(0,1)) {
        PalDiagnostic("driver HIP or companion COMGR is missing or unreadable");
        return {};
    }
    const ProviderProfile* provider = IdentifyLayout(pal_file);
    if (!provider) {
        PalDiagnostic("unrecognized private PAL code or virtual-table layout");
        return {};
    }
    if (!MatchesComgrAbi(comgr_file, pal_file)) {
        PalDiagnostic("companion COMGR public export ABI did not match");
        return {};
    }
    if (!AmdSigned(pal_file) || !AmdSigned(comgr_file)) {
        PalDiagnostic("Windows could not verify the AMD publisher for both driver files");
        return {};
    }
    if (!DriverCatalogs{}.Match(pal_file, comgr_file)) {
        PalDiagnostic("no trusted Windows driver catalog contains both files; offline copies need the matching .cat");
        return {};
    }

    // An already loaded module with the same base name can satisfy the driver's
    // imports even when an explicit full path loads a second image.
    for (const auto* selected : {&pal_path, &comgr_path}) {
        HMODULE prior{};
        if (GetModuleHandleExW(0, selected->filename().c_str(), &prior)) {
            std::error_code error;
            const bool same = std::filesystem::equivalent(*selected, ModulePath(prior), error);
            FreeLibrary(prior);
            if (!same) {
                PalDiagnostic("another driver module of the same name is already loaded from a different file");
                return {};
            }
        }
    }

    constexpr DWORD search = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
    HMODULE comgr = LoadLibraryExW(comgr_path.c_str(), nullptr, search);
    if (!comgr) {
        PalDiagnostic("Windows could not load the selected COMGR module");
        return {};
    }
    HMODULE pal = LoadLibraryExW(pal_path.c_str(), nullptr, search);
    std::error_code error;
    if (!pal || !std::filesystem::equivalent(pal_path, ModulePath(pal), error) ||
        !std::filesystem::equivalent(comgr_path, ModulePath(comgr), error)) {
        PalDiagnostic("driver modules could not be loaded from the verified paths");
        if (pal) {
            FreeLibrary(pal);
        }
        FreeLibrary(comgr);
        return {};
    }

    const auto address = reinterpret_cast<std::uintptr_t>(pal);
    const auto size_entry = reinterpret_cast<const void*>(address + provider->rvas.platform_size_rva);
    const auto create_entry = reinterpret_cast<const void*>(address + provider->rvas.create_platform_rva);
    if (!ExecutableAddress(pal, size_entry) || !ExecutableAddress(pal, create_entry)) {
        PalDiagnostic("private PAL factory entry has unexpected memory protection");
        FreeLibrary(pal);
        FreeLibrary(comgr);
        return {};
    }
    const PalMethods methods{
        pal, provider,
        reinterpret_cast<decltype(PalMethods::get_size)>(size_entry),
        reinterpret_cast<decltype(PalMethods::create)>(create_entry),
    };
    if (methods.get_size() != kLegacyPlatformSize) {
        PalDiagnostic("private PAL factory returned an incompatible platform size");
        FreeLibrary(pal);
        FreeLibrary(comgr);
        return {};
    }
    // Keep the two module references alive for the lifetime of the returned PAL objects.
    PalDiagnostic(provider->id == Pal792::ProviderId::LayoutA ? "using verified PAL layout A" : "using verified PAL layout B");
    return methods;
}

const PalMethods& Methods() noexcept {
    static const PalMethods methods = []() noexcept {
        try {
            return LoadLegacyPal();
        } catch (...) {
            return PalMethods{};
        }
    }();
    return methods;
}

} // namespace

Pal792::ProviderId Pal792::ProviderForModule(std::uintptr_t module) noexcept {
    if (!module) return ProviderId::Unknown;
    const auto& api = Methods();
    return reinterpret_cast<std::uintptr_t>(api.module) == module ? api.provider->id : ProviderId::Unknown;
}

namespace Pal {

size_t PAL_STDCALL GetPlatformSize() {
    return Methods().get_size ? kLegacyPlatformSize : 0;
}

Result PAL_STDCALL CreatePlatform(const PlatformCreateInfo& info, void* storage, IPlatform** platform) {
    if (!platform) {
        return Result::ErrorInvalidPointer;
    }
    *platform = nullptr;
    if (!storage || !info.pSettingsPath) {
        return Result::ErrorInvalidPointer;
    }
    return Methods().create ? Methods().create(info, storage, platform) : Result::ErrorInitializationFailed;
}

} // namespace Pal
namespace {

constexpr std::size_t LegacyPropertiesSize = 0xcc8;

// Place the end of the known write immediately before the 8 padding bytes needed for
// alignment and an inaccessible page. Fields are copied by offset, independently of
// the client 792 and client 872 headers. The buffer belongs to one enumeration call.
class PropertyBuffer {
public:
    PropertyBuffer() noexcept {
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        constexpr std::size_t aligned = (LegacyPropertiesSize + 15) & ~std::size_t(15);
        if (info.dwPageSize < aligned) return;
        base_ = VirtualAlloc(nullptr, 2 * std::size_t(info.dwPageSize), MEM_RESERVE, PAGE_NOACCESS);
        if (base_ && VirtualAlloc(base_, info.dwPageSize, MEM_COMMIT, PAGE_READWRITE)) {
            bytes = static_cast<unsigned char*>(base_) + info.dwPageSize - aligned;
        }
    }
    ~PropertyBuffer() { if (base_) VirtualFree(base_, 0, MEM_RELEASE); }
    PropertyBuffer(const PropertyBuffer&) = delete;
    PropertyBuffer& operator=(const PropertyBuffer&) = delete;
    template<typename T, std::size_t Offset> T Read() const {
        static_assert(Offset + sizeof(T) <= LegacyPropertiesSize);
        T value;
        std::memcpy(&value, bytes + Offset, sizeof(value));
        return value;
    }
    static constexpr std::size_t Padding = (16 - (LegacyPropertiesSize % 16)) % 16;
    unsigned char* bytes{};
private:
    void* base_{};
};

Pal::Result ReadIdentity(const PalMethods& api, Pal::IDevice* device, PropertyBuffer& buffer,
                         Pal792::DeviceIdentity& identity) {
    if (!device) return Pal::Result::ErrorInvalidPointer;
    const std::uintptr_t* table{};
    std::memcpy(&table, device, sizeof(table));
    const auto base = reinterpret_cast<std::uintptr_t>(api.module);
    if (reinterpret_cast<std::uintptr_t>(table) != base + api.provider->rvas.device_table_rva ||
        table[1] != base + api.provider->rvas.get_properties_rva ||
        !ExecutableAddress(api.module, reinterpret_cast<const void*>(table[1]))) {
        return Pal::Result::ErrorInitializationFailed;
    }
    using GetProperties = Pal::Result (*)(const Pal::IDevice*, void*);
    std::memset(buffer.bytes, 0, LegacyPropertiesSize);
    std::memset(buffer.bytes + LegacyPropertiesSize, 0xa5, PropertyBuffer::Padding);
    const auto result = reinterpret_cast<GetProperties>(table[1])(device, buffer.bytes);
    for (std::size_t i = 0; i < PropertyBuffer::Padding; ++i) {
        if (buffer.bytes[LegacyPropertiesSize + i] != 0xa5) return Pal::Result::ErrorInvalidMemorySize;
    }
    if (result != Pal::Result::Success) return result;
    identity.vendor_id = buffer.Read<Pal::uint32, 0x0>();
    identity.device_id = buffer.Read<Pal::uint32, 0x4>();
    identity.revision_id = buffer.Read<Pal::uint32, 0x8>();
    identity.revision = buffer.Read<Pal::AsicRevision, 0x10>();
    identity.gfx_level = buffer.Read<Pal::GfxIpLevel, 0x1c>();
    identity.gfx_stepping = buffer.Read<Pal::uint32, 0x38>();
    static_assert(0x3c + sizeof(identity.name) <= LegacyPropertiesSize);
    std::memcpy(identity.name, buffer.bytes + 0x3c, sizeof(identity.name));
    identity.name[sizeof(identity.name) - 1] = 0;
    identity.compute_engines = buffer.Read<Pal::uint32, 0x468>();
    identity.dma_engines = buffer.Read<Pal::uint32, 0x584>();
    identity.luid_high = buffer.Read<Pal::int32, 0xa74>();
    identity.luid_low = buffer.Read<Pal::uint32, 0xa78>();
    return Pal::Result::Success;
}
} // namespace

Pal::Result Pal792::InspectDevices(DeviceIdentity (&devices)[Pal::MaxDevices], Pal::uint32& count) {
    count = 0;
    const auto& api = Methods();
    if (!api.module) return Pal::Result::ErrorInitializationFailed;
    PropertyBuffer buffer;
    if (!buffer.bytes) return Pal::Result::ErrorOutOfMemory;
    void* storage = VirtualAlloc(nullptr, kLegacyPlatformSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!storage) return Pal::Result::ErrorOutOfMemory;
    Pal::PlatformCreateInfo info{};
    info.pSettingsPath = "OCL";
    info.flags.u32All = 0x49;
    info.clientApiId = Pal::ClientApi::Hip;
    info.maxSvmSize = 64ull << 30;
    Pal::IPlatform* platform{};
    auto result = api.create(info, storage, &platform);
    if (result == Pal::Result::Success) {
        if (platform) {
            Pal::IDevice* handles[Pal::MaxDevices]{};
            DeviceIdentity identities[Pal::MaxDevices]{};
            Pal::uint32 found{};
            result = platform->EnumerateDevices(&found, handles);
            if (found > Pal::MaxDevices) result = Pal::Result::ErrorInvalidValue;
            for (Pal::uint32 i = 0; result == Pal::Result::Success && i < found; ++i) {
                result = ReadIdentity(api, handles[i], buffer, identities[i]);
            }
            platform->Destroy();
            if (result == Pal::Result::Success) {
                std::memcpy(devices, identities, sizeof(identities));
                count = found;
            }
        } else {
            result = Pal::Result::ErrorInitializationFailed;
        }
    }
    VirtualFree(storage, 0, MEM_RELEASE);
    return result;
}
