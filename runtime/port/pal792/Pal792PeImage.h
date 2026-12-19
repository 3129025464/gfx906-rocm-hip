#pragma once

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string_view>

// The file stays locked against changes and replacement through trust verification and loading.
// A raw, read-only mapping permits PE inspection before the loader can execute any code.
class LockedFile {
public:
    explicit LockedFile(const std::filesystem::path& path)
        : path_(path), file_(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)) {
        LARGE_INTEGER length{};
        if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &length) || length.QuadPart <= 0) return;
        size_ = static_cast<std::size_t>(length.QuadPart);
        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (mapping_) view_ = static_cast<const BYTE*>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0));
    }
    LockedFile(const LockedFile&) = delete;
    LockedFile& operator=(const LockedFile&) = delete;
    ~LockedFile() {
        if (view_) UnmapViewOfFile(view_);
        if (mapping_) CloseHandle(mapping_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    const BYTE* At(std::uint64_t offset, std::size_t count) const noexcept {
        return view_ && offset <= size_ && count <= size_ - offset ? view_ + offset : nullptr;
    }
    HANDLE Handle() const noexcept { return file_; }
    const std::filesystem::path& Path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
    HANDLE file_, mapping_{};
    const BYTE* view_{};
    std::size_t size_{};
};

class PalPeImage {
public:
    explicit PalPeImage(const LockedFile& file) : file_(file) {
        IMAGE_DOS_HEADER dos{};
        if (!ReadFileHeader(0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) return;
        IMAGE_NT_HEADERS64 nt{};
        const auto offset = static_cast<DWORD>(dos.e_lfanew);
        if (!ReadFileHeader(offset, nt) || nt.Signature != IMAGE_NT_SIGNATURE ||
            nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || !(nt.FileHeader.Characteristics & IMAGE_FILE_DLL) ||
            nt.FileHeader.SizeOfOptionalHeader != sizeof(IMAGE_OPTIONAL_HEADER64) ||
            nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
            nt.OptionalHeader.NumberOfRvaAndSizes < IMAGE_NUMBEROF_DIRECTORY_ENTRIES ||
            !nt.FileHeader.NumberOfSections || nt.FileHeader.NumberOfSections > sections_.size()) return;
        std::size_t next = std::size_t(offset) + sizeof(nt);
        for (unsigned i = 0; i < nt.FileHeader.NumberOfSections; ++i, next += sizeof(IMAGE_SECTION_HEADER)) {
            auto& s = sections_[i];
            if (!ReadFileHeader(next, s) || !file_.At(s.PointerToRawData, s.SizeOfRawData)) return;
            if (i && std::uint64_t(sections_[i-1].VirtualAddress) + sections_[i-1].Misc.VirtualSize > s.VirtualAddress) return;
            if (std::uint64_t(s.VirtualAddress) + s.Misc.VirtualSize > nt.OptionalHeader.SizeOfImage) return;
        }
        header_ = nt.OptionalHeader;
        count_ = nt.FileHeader.NumberOfSections;
    }
    const BYTE* Region(DWORD rva, std::size_t size, bool code = false) const noexcept {
        return ReadRegion(rva, size, code ? IMAGE_SCN_MEM_EXECUTE : IMAGE_SCN_MEM_READ, true);
    }
    const BYTE* Metadata(DWORD rva, std::size_t size) const noexcept {
        return ReadRegion(rva, size, IMAGE_SCN_MEM_READ, false);
    }
    std::string_view Name(DWORD rva) const noexcept {
        std::size_t length{};
        const BYTE* data = ReadRegion(rva, 1, IMAGE_SCN_MEM_READ, false, &length);
        if (!data) return {};
        const auto* end = static_cast<const BYTE*>(std::memchr(data, 0, length));
        if (!end) return {};
        return {reinterpret_cast<const char*>(data), static_cast<std::size_t>(end - data)};
    }
    template<typename T> bool Read(DWORD rva, T& value) const noexcept {
        const BYTE* bytes = Metadata(rva, sizeof(T));
        if (!bytes) return false;
        std::memcpy(&value, bytes, sizeof(T));
        return true;
    }
    const IMAGE_OPTIONAL_HEADER64& Header() const noexcept { return header_; }
private:
    const BYTE* ReadRegion(DWORD rva, std::size_t size, DWORD kind, bool strict, std::size_t* available = nullptr) const noexcept {
        for (unsigned i=0; i<count_; ++i) {
            const auto& s = sections_[i];
            if (rva < s.VirtualAddress) break;
            const auto delta = rva - s.VirtualAddress;
            const auto length = (std::min)(s.Misc.VirtualSize, s.SizeOfRawData);
            if (delta >= length || size > length - delta) continue;
            if (!(s.Characteristics & kind) || !(s.Characteristics & IMAGE_SCN_MEM_READ)) return nullptr;
            if (strict && ((s.Characteristics & IMAGE_SCN_MEM_WRITE) ||
                ((s.Characteristics & IMAGE_SCN_MEM_EXECUTE) && kind != IMAGE_SCN_MEM_EXECUTE))) return nullptr;
            if (available) *available = length - delta;
            return file_.At(std::uint64_t(s.PointerToRawData) + delta, size);
        }
        return nullptr;
    }
    template<typename T> bool ReadFileHeader(std::size_t at, T& value) const noexcept {
        const BYTE* bytes = file_.At(at, sizeof(T));
        if (!bytes) return false;
        std::memcpy(&value, bytes, sizeof(T));
        return true;
    }
    const LockedFile& file_;
    IMAGE_OPTIONAL_HEADER64 header_{};
    std::array<IMAGE_SECTION_HEADER, 96> sections_{};
    unsigned count_{};
};

class PalLayoutHash {
public:
    PalLayoutHash() noexcept {
        if (BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0)
            BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, 0);
    }
    ~PalLayoutHash() { if (hash_) BCryptDestroyHash(hash_); if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0); }
    PalLayoutHash(const PalLayoutHash&) = delete;
    PalLayoutHash& operator=(const PalLayoutHash&) = delete;
    bool Add(const BYTE* bytes, ULONG count) const noexcept {
        return bytes && hash_ && BCryptHashData(hash_, const_cast<BYTE*>(bytes), count, 0) >= 0;
    }
    bool Matches(const std::array<BYTE,32>& known) const noexcept {
        std::array<BYTE,32> result{};
        return hash_ && BCryptFinishHash(hash_, result.data(), static_cast<ULONG>(result.size()), 0) >= 0 && result == known;
    }
private:
    BCRYPT_ALG_HANDLE algorithm_{};
    BCRYPT_HASH_HANDLE hash_{};
};

