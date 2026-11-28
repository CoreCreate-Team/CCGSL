#pragma once

// This gate authenticates only the three CCGSL executables. It is not a signed
// ZIP manifest and does not authenticate the remaining DLL/PRI/XBF payload.
// Trust uses the local certificate stores/cache, without network retrieval or
// a promise of current online revocation information. No TLS/global policy is
// changed. Release tooling separately requires company signatures/timestamps.
#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <Softpub.h>

#include <string>
#include <vector>

#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

namespace ccgsl_update {

inline constexpr wchar_t kUpdateCompanyThumbprint[] =
    L"5694E1E1F3F9A9B605CE265CF8E6FA17596E0BF2";

struct UpdateTrustFailure {
    std::wstring file;
    std::wstring reason;
    DWORD nativeCode = ERROR_SUCCESS;

    std::wstring describe() const
    {
        return file + L": " + reason + L" (" + std::to_wstring(nativeCode) + L")";
    }
};

// Keep the verified files open without write/delete sharing until the caller
// has launched the helper or copied the files. Always release before staging
// cleanup. No file is executed, changed, or removed by this class.
class UpdateTrustLease {
public:
    UpdateTrustLease() = default;
    UpdateTrustLease(const UpdateTrustLease&) = delete;
    UpdateTrustLease& operator=(const UpdateTrustLease&) = delete;
    ~UpdateTrustLease() { reset(); }

    void reset() noexcept
    {
        for (HANDLE file : files_) CloseHandle(file);
        files_.clear();
    }

    bool validate(const std::wstring& directory, UpdateTrustFailure* failure = nullptr)
    {
        reset();
        if (failure) *failure = {};
        const DWORD attributes = GetFileAttributesW(directory.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)
            || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return fail(failure, L"new", L"directory-not-ordinary", ERROR_DIRECTORY);
        }
        files_.reserve(3);
        const wchar_t* names[] = { L"CCGSL.exe", L"CCGSLUpdater.exe", L"CCGSLApply.exe" };
        for (const wchar_t* name : names) {
            std::wstring path = directory;
            if (!path.empty() && path.back() != L'\\' && path.back() != L'/') path += L'\\';
            path += name;
            const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                return fail(failure, name, L"file-open-failed", GetLastError());
            }
            files_.push_back(file);
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(file, &info) || GetFileType(file) != FILE_TYPE_DISK
                || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
                return fail(failure, name, L"file-not-ordinary", ERROR_INVALID_DATA);
            }
            if (!verifyFile(file, path, name, failure)) {
                reset();
                return false;
            }
        }
        return true;
    }

private:
    struct TrustState {
        GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        WINTRUST_DATA data{};
        ~TrustState()
        {
            // Do not replace the saved VERIFY result with the CLOSE result.
            data.dwStateAction = WTD_STATEACTION_CLOSE;
            (void)WinVerifyTrust(nullptr, &policy, &data);
        }
    };

    bool fail(UpdateTrustFailure* failure, const wchar_t* file,
              const wchar_t* reason, DWORD code)
    {
        if (failure) *failure = { file, reason, code };
        reset();
        return false;
    }

    static bool verifyFile(HANDLE file, const std::wstring& path,
                           const wchar_t* name, UpdateTrustFailure* failure)
    {
        WINTRUST_FILE_INFO input{};
        input.cbStruct = sizeof(input);
        input.pcwszFilePath = path.c_str();
        input.hFile = file;
        TrustState state;
        state.data.cbStruct = sizeof(state.data);
        state.data.dwUIChoice = WTD_UI_NONE;
        state.data.fdwRevocationChecks = WTD_REVOKE_NONE;
        state.data.dwUnionChoice = WTD_CHOICE_FILE;
        state.data.pFile = &input;
        state.data.dwStateAction = WTD_STATEACTION_VERIFY;
        state.data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;
        const LONG status = WinVerifyTrust(nullptr, &state.policy, &state.data);
        if (status != ERROR_SUCCESS) {
            if (failure) *failure = { name, L"signature-not-trusted", static_cast<DWORD>(status) };
            return false;
        }
        // The provider helpers are resolved from the already loaded Windows
        // trust provider, as documented for these helper APIs.
        using ProviderDataFn = CRYPT_PROVIDER_DATA* (WINAPI*)(HANDLE);
        using SignerFn = CRYPT_PROVIDER_SGNR* (WINAPI*)(CRYPT_PROVIDER_DATA*, DWORD, BOOL, DWORD);
        const HMODULE module = GetModuleHandleW(L"wintrust.dll");
        const auto providerData = reinterpret_cast<ProviderDataFn>(
            module ? GetProcAddress(module, "WTHelperProvDataFromStateData") : nullptr);
        const auto signerFromChain = reinterpret_cast<SignerFn>(
            module ? GetProcAddress(module, "WTHelperGetProvSignerFromChain") : nullptr);
        const auto provider = providerData ? providerData(state.data.hWVTStateData) : nullptr;
        const auto signer = provider && signerFromChain
            ? signerFromChain(provider, 0, FALSE, 0) : nullptr;
        if (!signer || !signer->csCertChain || !signer->pasCertChain
            || !signer->pasCertChain[0].pCert) {
            if (failure) *failure = { name, L"signer-certificate-unavailable", ERROR_INVALID_DATA };
            return false;
        }
        BYTE digest[20]{};
        DWORD bytes = sizeof(digest);
        if (!CertGetCertificateContextProperty(signer->pasCertChain[0].pCert,
                CERT_SHA1_HASH_PROP_ID, digest, &bytes) || bytes != sizeof(digest)) {
            if (failure) *failure = { name, L"signer-certificate-unavailable", ERROR_INVALID_DATA };
            return false;
        }
        constexpr wchar_t hex[] = L"0123456789ABCDEF";
        std::wstring thumbprint;
        thumbprint.reserve(40);
        for (BYTE value : digest) {
            thumbprint += hex[value >> 4];
            thumbprint += hex[value & 15];
        }
        if (thumbprint != kUpdateCompanyThumbprint) {
            if (failure) *failure = { name, L"publisher-mismatch", ERROR_ACCESS_DENIED };
            return false;
        }
        return true;
    }

    std::vector<HANDLE> files_;
};

} // namespace ccgsl_update
