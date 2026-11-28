#include "pch.h"
#include "CCGSLCryofallRuntime.h"
#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLZipUtils.h"
#include <array>
#include <cstdio>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <objbase.h>
#include <wincrypt.h>

namespace ccgsl {
namespace {
namespace fs = std::filesystem;
constexpr const char* kArchiveUrl =
    "https://builds.dotnet.microsoft.com/dotnet/Runtime/6.0.36/dotnet-runtime-6.0.36-win-x64.zip";
constexpr const char* kArchiveSha =
    "c077ccc342c5571ceb7a3c06d1dfbc99b989ed5a6e0f3a0b0b450531c1259615";
constexpr uintmax_t kArchiveBytes = 33057872;
constexpr uintmax_t kExpandedBytes = 72119812;
constexpr const char* kSourceName = ".ccgsl-source.zip";
constexpr const char* kMarkerName = ".ccgsl-verified.sha256";
struct CriticalFile { const char* path; const char* sha; };
constexpr CriticalFile kCritical[] = {
    {"dotnet.exe", "d4401f5fbdea869bb7211b00594746ef6962b7dd2bfceb749889b920070c3f9f"},
    {"host/fxr/6.0.36/hostfxr.dll", "82ab369e059533eb7952855b7cc55916ab6b91fb36b2922f269037b1974be627"},
    {"shared/Microsoft.NETCore.App/6.0.36/coreclr.dll", "fe0ae2120e2b298e1c40f8fda3845aa44d3da6afe3037af4f982b0dd63e4356e"},
    {"shared/Microsoft.NETCore.App/6.0.36/hostpolicy.dll", "266d2ae85fff170eb2795b495b019264d5a0e1cbd7f3f1c6a9cfe0317928399f"},
    {"shared/Microsoft.NETCore.App/6.0.36/System.Private.CoreLib.dll", "3ce6f27555e6ce2dc1d314012a5798a1a62b4527813c085548f7d937f83da74a"},
};
fs::path pathOf(const std::string& value) { return fs::path(utf8ToWide(value)); }
std::string textOf(const fs::path& value) { return wideToUtf8(value.wstring()); }
bool plainPath(fs::path value)
{
    for (; !value.empty(); value = value.parent_path()) {
        const DWORD attr = GetFileAttributesW(value.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        if (value == value.root_path()) break;
    }
    return true;
}
std::string sha256(const fs::path& file)
{
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    if (!plainPath(file) || !CryptAcquireContextW(&provider, nullptr, nullptr,
            PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) return {};
    if (!CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) {
        CryptReleaseContext(provider, 0); return {};
    }
    FILE* input = nullptr;
    bool ok = _wfopen_s(&input, file.c_str(), L"rb") == 0 && input;
    std::array<BYTE, 65536> buffer{};
    while (ok) {
        const auto count = fread(buffer.data(), 1, buffer.size(), input);
        if (count == 0) break;
        if (!CryptHashData(hash, buffer.data(), static_cast<DWORD>(count), 0)) ok = false;
    }
    if (input) { if (ferror(input)) ok = false; fclose(input); }
    BYTE digest[32]{}; DWORD bytes = sizeof(digest);
    ok = ok && CryptGetHashParam(hash, HP_HASHVAL, digest, &bytes, 0) && bytes == 32;
    CryptDestroyHash(hash); CryptReleaseContext(provider, 0);
    if (!ok) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (const BYTE byte : digest) { result += hex[byte >> 4]; result += hex[byte & 15]; }
    return result;
}
bool verifiedPayload(const fs::path& directory)
{
    for (const auto& file : kCritical) {
        if (sha256(directory / pathOf(file.path)) != file.sha) return false;
    }
    return true;
}
bool requiresKnownRuntime(const fs::path& server)
{
    const auto file = server / L"Binaries/Server/CryoFall_Server.runtimeconfig.json";
    const auto assembly = server / L"Binaries/Server/CryoFall_Server.dll";
    std::error_code error;
    const auto bytes = fs::file_size(file, error);
    if (error || bytes == 0 || bytes > 65536 || !plainPath(file) || !plainPath(assembly)
        || !fs::is_regular_file(assembly, error)) return false;
    std::string text;
    if (!readFileEx(textOf(file), text)) return false;
    const auto data = json::parse(text, nullptr, false);
    if (data.is_discarded() || !data.is_object()) return false;
    const auto options = jsonObject(data, "runtimeOptions");
    const auto framework = jsonObject(options, "framework");
    return jsonString(options, "tfm") == "net6.0"
        && jsonString(framework, "name") == "Microsoft.NETCore.App"
        && jsonString(framework, "version") == "6.0.0";
}
}

bool cryofallRuntimeReady(const std::string& serverRoot)
{
    try {
        if (!requiresKnownRuntime(pathOf(serverRoot))) return false;
        const auto directory = pathOf(serverRoot) / L".ccgsl-runtime/dotnet6";
        std::error_code error;
        const auto marker = directory / pathOf(kMarkerName);
        if (!plainPath(directory) || !plainPath(marker)
            || fs::file_size(marker, error) != 65 || error) return false;
        std::string text;
        return readFileEx(textOf(marker), text) && text == std::string(kArchiveSha) + "\n"
            && verifiedPayload(directory);
    } catch (...) { return false; }
}

CryofallRuntimeResult prepareCryofallRuntime(
    const std::string& serverRoot, const std::function<bool()>& cancelled,
    const std::function<void(int64_t, int64_t)>& progress)
{
    const auto stopped = [&] { return cancelled && cancelled(); };
    try {
        if (stopped()) return {false, "已取消，已下载文件已保留。"};
        const auto server = pathOf(serverRoot);
        if (!plainPath(server) || !requiresKnownRuntime(server))
            return {false, "CryoFall 启动文件或运行环境版本不受支持，请检查安装文件。"};
        if (cryofallRuntimeReady(serverRoot)) return {true, {}};
        const auto parent = server / L".ccgsl-runtime";
        const auto final = parent / L"dotnet6";
        if (!plainPath(parent)) return {false, "CryoFall 运行环境目录不可用。"};
        std::error_code error;
        if (fs::exists(final, error) || error)
            return {false, "CryoFall 私有运行环境不完整，原文件已保留，请更换安装目录。"};
        fs::create_directories(parent, error);
        if (error || !plainPath(parent)) return {false, "无法创建 CryoFall 运行环境目录。"};
        const auto space = fs::space(parent, error);
        if (error || space.available < kArchiveBytes + kExpandedBytes + 16 * 1024 * 1024)
            return {false, "磁盘空间不足，无法准备 CryoFall 运行环境。"};
        GUID guid{};
        if (FAILED(CoCreateGuid(&guid))) return {false, "无法准备 CryoFall 运行环境。"};
        wchar_t id[40]{};
        if (!StringFromGUID2(guid, id, 40)) return {false, "无法准备 CryoFall 运行环境。"};
        const auto stage = parent / (std::wstring(L"dotnet6-stage-") + id);
        if (!fs::create_directory(stage, error) || error || !plainPath(stage))
            return {false, "无法创建 CryoFall 运行环境暂存目录。"};
        const auto archive = stage / pathOf(kSourceName);
        struct Apartment {
            Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
            ~Apartment() { winrt::uninit_apartment(); }
        } apartment;
        HttpFileSpec spec;
        spec.url = kArchiveUrl; spec.target = textOf(archive);
        spec.cancel = stopped;
        spec.progress = [&](int64_t received, int64_t total) {
            if (received > static_cast<int64_t>(kArchiveBytes)
                || (total >= 0 && total != static_cast<int64_t>(kArchiveBytes)))
                throw std::runtime_error("CryoFall 运行环境下载大小不符");
            if (progress) progress(received, total);
        };
        const auto downloaded = httpDownloadOnce(spec);
        if (!downloaded.ok) return {false, stopped() ? "已取消，已下载文件已保留。"
            : "CryoFall 运行环境下载失败：" + downloaded.error};
        if (stopped()) return {false, "已取消，已下载文件已保留。"};
        if (fs::file_size(archive, error) != kArchiveBytes || error || sha256(archive) != kArchiveSha)
            return {false, "CryoFall 运行环境校验失败，下载文件已保留。"};
        const auto entries = listZipEntriesEx(textOf(archive));
        if (entries.size() != 228) return {false, "CryoFall 运行环境压缩包无效。"};
        std::set<std::string> names;
        uintmax_t expanded = 0;
        for (const auto& entry : entries) {
            const auto& name = entry.name;
            if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos
                || name.find(':') != std::string::npos || name.find("..") != std::string::npos
                || name == kSourceName || name == kMarkerName || entry.sizeBytes < 0
                || !names.insert(name).second) return {false, "CryoFall 运行环境压缩包路径无效。"};
            expanded += static_cast<uintmax_t>(entry.sizeBytes);
            if (expanded > kExpandedBytes) return {false, "CryoFall 运行环境压缩包大小无效。"};
        }
        if (expanded != kExpandedBytes) return {false, "CryoFall 运行环境压缩包不完整。"};
        const auto extracted = extractZip(textOf(archive), textOf(stage), false, stopped);
        if (!extracted.ok) return {false, stopped() ? "已取消，已下载文件已保留。"
            : "CryoFall 运行环境解压失败。"};
        if (stopped()) return {false, "已取消，已下载文件已保留。"};
        if (!verifiedPayload(stage) || !writeFile(textOf(stage / pathOf(kMarkerName)),
                                                std::string(kArchiveSha) + "\n"))
            return {false, "CryoFall 运行环境文件校验失败，原文件已保留。"};
        if (stopped()) return {false, "已取消，已下载文件已保留。"};
        fs::rename(stage, final, error);
        if (error || !cryofallRuntimeReady(serverRoot))
            return {false, "无法完成 CryoFall 运行环境配置，原文件已保留。"};
        return {true, {}};
    } catch (...) {
        return {false, "CryoFall 运行环境配置失败，已下载文件已保留。"};
    }
}
} // namespace ccgsl
