#pragma once
#include "CCGSLJavaInstallPolicy.h"
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#include "CCGSLEncoding.h"
#endif

namespace ccgsl::java_install {

inline std::filesystem::path javaInstallPathFromUtf8(const std::string& bytes)
{
#ifdef _WIN32
    return ::ccgsl::fsPath(bytes);
#elif defined(__cpp_char8_t)
    return std::filesystem::path(std::u8string(bytes.begin(), bytes.end()));
#else
    return std::filesystem::u8path(bytes);
#endif
}

inline std::string javaInstallPathToUtf8(const std::filesystem::path& path)
{
#ifdef _WIN32
    return ::ccgsl::fsPathUtf8(path);
#else
    const auto bytes = path.u8string();
    // char may alias object representation; copy UTF-8 bytes without a
    // char8_t-to-string conversion or locale/ACP round trip.
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
#endif
}

inline bool selectExactInstalledJava(const nlohmann::json& candidates, int requestedMajor,
                                     const std::function<bool(const std::string&)>& exists,
                                     const std::function<std::string(const std::string&)>& probe,
                                     std::string& executable, std::string& actualVersion)
{
    executable.clear(); actualVersion.clear();
    if (!candidates.is_array()) return false;
    for (const auto& candidate : candidates) {
        if (!candidate.is_object() || !candidate.contains("path") || !candidate["path"].is_string()
            || !candidate.contains("version") || !candidate["version"].is_string()) continue;
        // Do not re-probe candidates already known to be another major.
        if (!cloud::provisionJavaMajorMatches(requestedMajor,
                cloud::cloudInitJavaMajorOfVersion(candidate["version"].get<std::string>()))) continue;
        const auto path = candidate["path"].get<std::string>();
        if (path.empty() || !exists(path)) continue;
        const auto observed = probe(path);
        if (!cloud::provisionJavaMajorMatches(requestedMajor, cloud::cloudInitJavaMajorOfVersion(observed))) continue;
        executable = path; actualVersion = observed; return true;
    }
    return false;
}

inline bool plainJavaInstallTarget(const std::filesystem::path& path)
{
    std::error_code error;
    auto current = std::filesystem::absolute(path, error).lexically_normal();
    if (error) return false;
    for (; !current.empty(); current = current.parent_path()) {
#ifdef _WIN32
        const DWORD attributes = GetFileAttributesW(current.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
#endif
        const auto status = std::filesystem::symlink_status(current, error);
        if (error && error != std::errc::no_such_file_or_directory) return false;
        if (!error && std::filesystem::is_symlink(status)) return false;
        error.clear();
        if (current == current.root_path()) break;
    }
    return true;
}

inline bool createJavaInstallTarget(const std::filesystem::path& parent, int major,
                                    const std::string& nonce, std::filesystem::path& job,
                                    std::string& error)
{
    job.clear(); error.clear();
    const auto leaf = cloud::cloudJavaRuntimeLeaf(major, nonce);
    if (leaf.empty() || !plainJavaInstallTarget(parent)) { error = "Java 安装目标无效"; return false; }
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) { error = "无法创建 Java 安装目录"; return false; }
    const auto target = parent / javaInstallPathFromUtf8("__mcp-" + leaf);
    if (!std::filesystem::create_directory(target, ec) || ec) { error = "独立 Java 安装目录不可用"; return false; }
    job = target;
    return true;
}

inline bool selectJavaFromFreshTarget(const std::filesystem::path& stage,
                                      std::filesystem::path& executable, std::string& error)
{
    executable.clear(); error.clear();
    if (!plainJavaInstallTarget(stage)) { error = "Java 解压目录无效"; return false; }
    std::vector<cloud::CloudJavaRootCandidate> roots;
    const auto add = [&](const std::filesystem::path& root, const std::string& relative) {
        std::error_code ec;
        const auto java = root / L"bin" / L"java.exe";
        const auto compiler = root / L"bin" / L"javac.exe";
        if (plainJavaInstallTarget(java) && std::filesystem::is_regular_file(java, ec) && !ec) {
            ec.clear();
            const bool hasCompiler = plainJavaInstallTarget(compiler) && std::filesystem::is_regular_file(compiler, ec) && !ec;
            roots.push_back({relative, hasCompiler});
        }
    };
    add(stage, {});
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(stage, ec)) {
        if (ec) break;
        if (entry.is_directory(ec) && !ec && plainJavaInstallTarget(entry.path()))
            add(entry.path(), javaInstallPathToUtf8(entry.path().filename()));
    }
    std::string selected;
    if (ec || !cloud::chooseCloudJavaRoot(roots, selected)) { error = "Java 安装包目录不明确或缺少运行时"; return false; }
    const auto root = selected.empty() ? stage : stage / javaInstallPathFromUtf8(selected);
    executable = root / L"bin" / L"java.exe";
    return true;
}

} // namespace ccgsl::java_install
