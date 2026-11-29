#include "pch.h"
#include "CCGSLAddonIdentity.h"
#include "CCGSLCloudUpload.h"
#include "CCGSLEncoding.h"
#include "CCGSLTextUtils.h"
#include "CCGSLZipUtils.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <sstream>

namespace ccgsl {
namespace {

using Ids = std::set<std::string>;

void addId(Ids& ids, std::string id, bool plugin = false)
{
    if (id.empty() || id.size() > 128) return;
    if (plugin) std::replace(id.begin(), id.end(), ' ', '_');
    id = toLower(id);
    if (id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-.") == std::string::npos)
        ids.emplace(std::move(id));
}

std::string scalar(std::string value)
{
    value = trim(value);
    if (value.empty()) return {};
    if (value.front() == '\'' || value.front() == '"') {
        const auto end = value.find(value.front(), 1);
        if (end == value.npos) return {};
        const auto tail = trim(value.substr(end + 1));
        return (tail.empty() || tail.front() == '#') ? value.substr(1, end - 1) : std::string{};
    }
    return trim(value.substr(0, value.find('#')));
}

void addForgeIds(Ids& ids, const std::string& toml)
{
    bool inMods = false;
    std::string multi;
    std::istringstream lines(toml);
    for (std::string line; std::getline(lines, line);) {
        if (!multi.empty()) {
            if (line.find(multi) != line.npos) multi.clear();
            continue;
        }
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        if (line.front() == '[') {
            const auto header = trim(line.substr(0, line.find('#')));
            inMods = header.size() >= 4 && header.compare(0, 2, "[[") == 0
                && header.compare(header.size() - 2, 2, "]]") == 0
                && trim(header.substr(2, header.size() - 4)) == "mods";
            continue;
        }
        const auto equal = line.find('=');
        if (equal == line.npos) continue;
        const auto value = trim(line.substr(equal + 1));
        if (value.compare(0, 3, "\"\"\"") == 0 || value.compare(0, 3, "'''") == 0) {
            if (value.find(value.substr(0, 3), 3) == value.npos) multi = value.substr(0, 3);
            continue;
        }
        if (inMods && trim(line.substr(0, equal)) == "modId") addId(ids, scalar(value));
    }
}

Ids loaderIds(const std::filesystem::path& path, bool plugin)
{
    constexpr size_t maxBytes = 128 * 1024;
    const auto jar = fsPathUtf8(path);
    Ids ids;
    if (plugin) {
        for (const auto* entry : {"paper-plugin.yml", "plugin.yml", "bungee.yml"}) {
            std::istringstream lines(readZipEntryBounded(jar, entry, maxBytes));
            for (std::string line; std::getline(lines, line);) {
                if (line.compare(0, 5, "name:") == 0) {
                    addId(ids, scalar(line.substr(5)), true);
                    break;
                }
            }
        }
    }
    auto jsonId = [&](const char* entry, bool quilt = false) {
        const auto text = readZipEntryBounded(jar, entry, maxBytes);
        if (text.empty()) return;
        const auto doc = nlohmann::json::parse(text, nullptr, false);
        if (!doc.is_object()) return;
        const auto* record = &doc;
        if (quilt) {
            const auto loader = doc.find("quilt_loader");
            if (loader == doc.end() || !loader->is_object()) return;
            record = &*loader;
        }
        const auto id = record->find("id");
        if (id != record->end() && id->is_string()) addId(ids, id->get<std::string>(), plugin);
    };
    if (plugin) {
        jsonId("velocity-plugin.json");
    } else {
        jsonId("fabric.mod.json");
        jsonId("quilt.mod.json", true);
        for (const auto* entry : {"META-INF/mods.toml", "META-INF/neoforge.mods.toml"})
            addForgeIds(ids, readZipEntryBounded(jar, entry, maxBytes));
    }
    return ids;
}

struct FolderClaims {
    std::map<std::string, size_t> hashes;
    std::map<std::string, size_t> ids;
    std::set<std::uintmax_t> sizes;
};

std::string conflict(const std::string& id, const std::string& first, const std::string& second)
{
    return first + " 与 " + second + " 声明了相同标识 " + id
        + "。请在安装队列和服务器目录中保留一个版本后重试。";
}

} // namespace

std::string checkAddonIdentities(const std::vector<AddonInstallFile>& files,
                                 const std::vector<std::filesystem::path>& staged,
                                 std::vector<bool>& needed, size_t& present,
                                 const std::function<bool()>& cancelled)
{
    std::map<std::filesystem::path, FolderClaims> folders;
    for (size_t i = 0; i < files.size(); ++i) {
        if (cancelled()) return "已取消安装。";
        if (!needed[i]) continue;
        const auto& file = files[i];
        auto& claims = folders[file.directory];
        const auto hash = file.sha256.empty() ? fileSha256Hex(fsPathUtf8(staged[i])) : file.sha256;
        if (hash.empty()) return "无法校验暂存文件 " + file.fileName;
        if (!claims.hashes.emplace(hash, i).second) {
            needed[i] = false;
            continue;
        }
        claims.sizes.insert(std::filesystem::file_size(staged[i]));
        for (const auto& id : loaderIds(staged[i], file.directory.filename() == L"plugins")) {
            const auto [it, unique] = claims.ids.emplace(id, i);
            if (!unique) return conflict(id, files[it->second].fileName, file.fileName);
        }
    }
    for (const auto& [dir, claims] : folders) {
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            if (cancelled()) return "已取消安装。";
            const auto name = fsPathUtf8(entry.path().filename());
            const auto lower = toLower(name);
            const bool disabled = endsWith(lower, ".jar.lock");
            if (!endsWith(lower, ".jar") && !disabled) continue;
            if (!std::filesystem::is_regular_file(entry.symlink_status())) continue;
#ifdef _WIN32
            const auto attributes = GetFileAttributesW(entry.path().c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
                return "无法检查服务器文件 " + name;
#endif
            std::optional<size_t> same;
            if (claims.sizes.count(entry.file_size())) {
                const auto hash = fileSha256Hex(fsPathUtf8(entry.path()));
                if (hash.empty()) return "无法校验服务器文件 " + name;
                if (const auto it = claims.hashes.find(hash); it != claims.hashes.end()) {
                    if (disabled) return name + " 已停用，请先检查该文件后再安装。";
                    same = it->second;
                    if (needed[*same]) { needed[*same] = false; ++present; }
                }
            }
            if (claims.ids.empty()) continue;
            for (const auto& id : loaderIds(entry.path(), dir.filename() == L"plugins")) {
                const auto it = claims.ids.find(id);
                if (it != claims.ids.end() && (!same || *same != it->second))
                    return conflict(id, files[it->second].fileName, name);
            }
        }
    }
    return {};
}

} // namespace ccgsl
