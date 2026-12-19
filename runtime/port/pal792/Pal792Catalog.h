#pragma once

#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <mscat.h>

#include <array>
#include <iterator>

enum class DriverPublisher { Amd, WindowsHardware };

bool TrustedPublisher(WINTRUST_DATA& trust, DriverPublisher publisher) {
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    trust.cbStruct = sizeof(trust);
    trust.dwUIChoice = WTD_UI_NONE;
    trust.fdwRevocationChecks = WTD_REVOKE_NONE;
    trust.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    trust.dwStateAction = WTD_STATEACTION_VERIFY;
    const bool trusted = WinVerifyTrust(nullptr, &action, &trust) == ERROR_SUCCESS;
    auto* data = trusted ? WTHelperProvDataFromStateData(trust.hWVTStateData) : nullptr;
    auto* signer = data ? WTHelperGetProvSignerFromChain(data, 0, FALSE, 0) : nullptr;
    auto* cert = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
    wchar_t org[128]{}, name[128]{};
    if (cert && cert->pCert) {
        CertGetNameStringW(cert->pCert, CERT_NAME_ATTR_TYPE, 0, const_cast<char*>(szOID_ORGANIZATION_NAME),
                           org, static_cast<DWORD>(std::size(org)));
        CertGetNameStringW(cert->pCert, CERT_NAME_ATTR_TYPE, 0, const_cast<char*>(szOID_COMMON_NAME),
                           name, static_cast<DWORD>(std::size(name)));
    }
    trust.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &trust);
    if (publisher == DriverPublisher::WindowsHardware)
        return trusted && _wcsicmp(org, L"Microsoft Corporation") == 0 &&
               _wcsicmp(name, L"Microsoft Windows Hardware Compatibility Publisher") == 0;
    return trusted && (_wcsicmp(org, L"Advanced Micro Devices") == 0 ||
           _wcsicmp(org, L"Advanced Micro Devices Inc.") == 0 || _wcsicmp(org, L"Advanced Micro Devices, Inc.") == 0);
}

bool AmdSigned(const LockedFile& file) {
    WINTRUST_FILE_INFO member{};
    member.cbStruct = sizeof(member);
    member.pcwszFilePath = file.Path().c_str();
    member.hFile = file.Handle();
    WINTRUST_DATA trust{};
    trust.dwUnionChoice = WTD_CHOICE_FILE;
    trust.pFile = &member;
    return TrustedPublisher(trust, DriverPublisher::Amd);
}

// The catalog tag is calculated by the operating system for this file. No expected
// DLL digest is embedded here. The same signed Windows driver catalog must attest both.
struct CatalogMember {
    std::array<BYTE,32> digest{};
    std::array<wchar_t,65> tag{};
    DWORD size{};
    bool Set(HCATADMIN admin, const LockedFile& file) {
        size = static_cast<DWORD>(digest.size());
        if (!SetFilePointerEx(file.Handle(), {}, nullptr, FILE_BEGIN) ||
            !CryptCATAdminCalcHashFromFileHandle2(admin, file.Handle(), &size, digest.data(), 0) ||
            !size || size > digest.size()) return false;
        constexpr wchar_t hex[] = L"0123456789ABCDEF";
        for (DWORD i=0; i<size; ++i) {
            tag[2*i] = hex[digest[i] >> 4];
            tag[2*i+1] = hex[digest[i] & 15];
        }
        return true;
    }
    bool InCatalog(HCATADMIN admin, const std::filesystem::path& path, const LockedFile& file) {
        WINTRUST_CATALOG_INFO member{};
        member.cbStruct = sizeof(member);
        member.pcwszCatalogFilePath = path.c_str();
        member.pcwszMemberTag = tag.data();
        member.pcwszMemberFilePath = file.Path().c_str();
        member.hMemberFile = file.Handle();
        member.pbCalculatedFileHash = digest.data();
        member.cbCalculatedFileHash = size;
        member.hCatAdmin = admin;
        WINTRUST_DATA trust{};
        trust.dwUnionChoice = WTD_CHOICE_CATALOG;
        trust.pCatalog = &member;
        return TrustedPublisher(trust, DriverPublisher::WindowsHardware);
    }
};

class DriverCatalogs {
public:
    DriverCatalogs() {
        GUID subsystem = DRIVER_ACTION_VERIFY;
        CryptCATAdminAcquireContext2(&admin_, &subsystem, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    }
    ~DriverCatalogs() { if (admin_) CryptCATAdminReleaseContext(admin_, 0); }
    DriverCatalogs(const DriverCatalogs&) = delete;
    DriverCatalogs& operator=(const DriverCatalogs&) = delete;

    bool Match(const LockedFile& hip, const LockedFile& comgr) {
        CatalogMember first{}, second{};
        if (!admin_ || !first.Set(admin_, hip) || !second.Set(admin_, comgr)) return false;
        auto containsBoth = [&](const std::filesystem::path& path) {
            const LockedFile locked(path);
            return locked.At(0,1) && first.InCatalog(admin_, path, hip) && second.InCatalog(admin_, path, comgr);
        };
        HCATINFO cat{};
        while ((cat = CryptCATAdminEnumCatalogFromHash(admin_, first.digest.data(), first.size, 0, &cat)) != nullptr) {
            CATALOG_INFO info{};
            info.cbStruct = sizeof(info);
            if (CryptCATCatalogInfoFromContext(cat, &info, 0) && containsBoth(info.wszCatalogFile)) {
                CryptCATAdminReleaseCatalogContext(admin_, cat, 0);
                return true;
            }
        }
        // Original offline driver payloads can supply the catalog alongside the pair.
        std::error_code ec;
        std::filesystem::directory_iterator it(hip.Path().parent_path(), ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            const auto& path = it->path();
            if (_wcsicmp(path.extension().c_str(), L".cat") == 0 && containsBoth(path)) return true;
        }
        return false;
    }
private:
    HCATADMIN admin_{};
};

