#pragma once

#include <delayimp.h>

struct ComgrExports {
    explicit ComgrExports(const PalPeImage& source) : image(source) {
        range = image.Header().DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (range.Size < sizeof(table) || !image.Read(range.VirtualAddress, table)) return;
        targets = image.Metadata(table.AddressOfFunctions, std::size_t(table.NumberOfFunctions)*sizeof(DWORD));
        names = image.Metadata(table.AddressOfNames, std::size_t(table.NumberOfNames)*sizeof(DWORD));
        indices = image.Metadata(table.AddressOfNameOrdinals, std::size_t(table.NumberOfNames)*sizeof(WORD));
    }
    static DWORD WordAt(const BYTE* values, std::size_t index) {
        DWORD result;
        std::memcpy(&result, values + index*sizeof(result), sizeof(result));
        return result;
    }
    bool HasIndex(DWORD index) const {
        if (!targets || index >= table.NumberOfFunctions) return false;
        const DWORD rva = WordAt(targets, index);
        // The known compiler interface is implemented by this binary.
        if (rva >= range.VirtualAddress && rva - range.VirtualAddress < range.Size) return false;
        return image.Region(rva, 1, true) != nullptr;
    }
    bool HasOrdinal(WORD ordinal) const {
        return ordinal >= table.Base && HasIndex(ordinal - table.Base);
    }
    bool HasName(std::string_view requested) const {
        if (!names || !indices || requested.empty()) return false;
        // PE name pointers are in lexical order, independently of their ordinal table.
        DWORD lo=0, hi=table.NumberOfNames;
        while (lo < hi) {
            const DWORD mid = lo + (hi-lo)/2;
            const auto name = image.Name(WordAt(names, mid));
            if (name.empty()) return false;
            if (name == requested) {
                WORD index;
                std::memcpy(&index, indices + std::size_t(mid)*sizeof(index), sizeof(index));
                return HasIndex(index);
            }
            if (name < requested) lo = mid+1; else hi = mid;
        }
        return false;
    }
    const PalPeImage& image;
    IMAGE_DATA_DIRECTORY range{};
    IMAGE_EXPORT_DIRECTORY table{};
    const BYTE* targets{}, *names{}, *indices{};
};

bool MatchComgrThunks(const PalPeImage& hip, const ComgrExports& exports, DWORD start) {
    for (std::uint64_t pos = start; pos <= MAXDWORD; pos += sizeof(ULONGLONG)) {
        ULONGLONG entry{};
        if (!hip.Read(static_cast<DWORD>(pos), entry)) return false;
        if (!entry) return pos != start;
        if (IMAGE_SNAP_BY_ORDINAL64(entry)) {
            if ((entry & ~(IMAGE_ORDINAL_FLAG64 | 0xffffull)) || !exports.HasOrdinal(static_cast<WORD>(entry))) return false;
        } else {
            if (entry > MAXDWORD-sizeof(WORD) || !exports.HasName(hip.Name(static_cast<DWORD>(entry)+sizeof(WORD)))) return false;
        }
    }
    return false;
}

bool MatchComgrImports(const PalPeImage& hip, const ComgrExports& exports, bool delayed, bool& seen) {
    const auto& dir = hip.Header().DataDirectory[delayed ? IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT : IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return dir.Size == 0;
    const std::size_t stride = delayed ? sizeof(ImgDelayDescr) : sizeof(IMAGE_IMPORT_DESCRIPTOR);
    const BYTE* bytes = hip.Metadata(dir.VirtualAddress, dir.Size);
    if (!bytes) return false;
    for (std::size_t at=0; at+stride<=dir.Size; at+=stride) {
        DWORD dll{}, lookup{};
        if (delayed) {
            ImgDelayDescr desc{};
            std::memcpy(&desc, bytes+at, sizeof(desc));
            dll = desc.rvaDLLName;
            lookup = desc.rvaINT;
            if (dll && desc.grAttrs != dlattrRva) return false;
        } else {
            IMAGE_IMPORT_DESCRIPTOR desc{};
            std::memcpy(&desc, bytes+at, sizeof(desc));
            dll = desc.Name;
            lookup = desc.OriginalFirstThunk ? desc.OriginalFirstThunk : desc.FirstThunk;
        }
        if (!dll) return true;
        const auto name = hip.Name(dll);
        if (name.empty()) return false;
        if (name.size() == 13 && _strnicmp(name.data(), "amd_comgr.dll", name.size()) == 0) {
            if (!lookup || !MatchComgrThunks(hip, exports, lookup)) return false;
            seen = true;
        }
    }
    return false;
}

bool MatchesComgrAbi(const LockedFile& compiler, const LockedFile& provider) {
    const PalPeImage hip(provider), comgr(compiler);
    const ComgrExports exports(comgr);
    bool seen = false;
    return MatchComgrImports(hip, exports, false, seen) && MatchComgrImports(hip, exports, true, seen) && seen;
}

