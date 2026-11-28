#include "pch.h"
#include "CCGSLModInfo.h"

#include "CCGSLCommon.h"
#include "CCGSLZipUtils.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <filesystem>
#include <regex>

namespace ccgsl {

using json = nlohmann::json;

namespace {

// 提取 "key: value" 行首匹配的值(去引号)。避免 "api-version:" 之类的子串误匹配。
std::string yamlValue(const std::string& text, const std::string& key)
{
    const std::string needle = key + ":";
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        const bool atLineStart = pos == 0 || text[pos - 1] == '\n' || text[pos - 1] == '\r';
        if (atLineStart) {
            size_t lineEnd = text.find('\n', pos);
            if (lineEnd == std::string::npos) {
                lineEnd = text.size();
            }
            std::string line = text.substr(pos + needle.size(), lineEnd - pos - needle.size());
            const size_t b = line.find_first_not_of(" \t\r\"'");
            if (b == std::string::npos) {
                return std::string();
            }
            const size_t e = line.find_last_not_of(" \t\r\"'");
            return line.substr(b, e - b + 1);
        }
        pos += needle.size();
    }
    return std::string();
}

// TOML key="value"(Forge/NeoForge mods.toml)。
std::string tomlValue(const std::string& text, const std::string& key)
{
    const std::regex re(key + "\\s*=\\s*\"([^\"]*)\"");
    std::smatch m;
    if (std::regex_search(text, m, re)) {
        return m[1].str();
    }
    return std::string();
}

ModInfoEntry parseJar(const std::filesystem::path& jar, bool isMod)
{
    ModInfoEntry e;
    e.fileName = jar.filename().wstring();
    e.isMod = isMod;
    // jar.string() 是 ANSI(CP_ACP)窄化:中文/emoji 文件名会抛 1113 或变成
    // '?' 乱码,readZipEntry 随即读不到 mods.toml / fabric.mod.json。
    const std::string jarPath = fsPathUtf8(jar);
    std::string name;
    std::string version;
    if (isMod) {
        // Fabric: fabric.mod.json
        const std::string fabric = readZipEntry(jarPath, "fabric.mod.json");
        if (!fabric.empty()) {
            try {
                const json j = json::parse(fabric);
                if (j.is_object()) {
                    if (j.contains("name") && j["name"].is_string()) {
                        name = j["name"].get<std::string>();
                    }
                    if (j.contains("version") && j["version"].is_string()) {
                        version = j["version"].get<std::string>();
                    }
                }
            } catch (...) {
            }
        }
        // Forge/NeoForge: META-INF/mods.toml(缺省补读其余字段)
        if (name.empty() || version.empty()) {
            std::string toml = readZipEntry(jarPath, "META-INF/mods.toml");
            if (toml.empty()) {
                toml = readZipEntry(jarPath, "META-INF/neoforge.mods.toml");
            }
            if (!toml.empty()) {
                const std::string modId = tomlValue(toml, "modId");
                const std::string display = tomlValue(toml, "displayName");
                const std::string ver = tomlValue(toml, "version");
                if (name.empty()) {
                    name = display.empty() ? modId : display;
                }
                if (version.empty()) {
                    version = ver;
                }
            }
        }
    } else {
        // Bukkit/Spigot/Paper/BungeeCord 插件
        std::string yml = readZipEntry(jarPath, "plugin.yml");
        if (yml.empty()) {
            yml = readZipEntry(jarPath, "bungee.yml");
        }
        if (yml.empty()) {
            yml = readZipEntry(jarPath, "paper-plugin.yml");
        }
        if (!yml.empty()) {
            name = yamlValue(yml, "name");
            version = yamlValue(yml, "version");
        }
    }
    if (name.empty()) {
        // 回退名 = 文件名去扩展名。被禁用的文件是 x.jar.lock:stem() 只去掉
        // .lock,显示出来就是 "x.jar"(多余的后缀看着像没生效),这里再剥一层。
        std::wstring stem = jar.stem().wstring();
        const std::wstring stemExt = std::filesystem::path(stem).extension().wstring();
        if (stemExt == L".jar" || stemExt == L".zip") {
            stem = std::filesystem::path(stem).stem().wstring();
        }
        name = wideToUtf8(stem);
    }
    e.name = utf8ToWide(name);
    e.version = utf8ToWide(version);
    return e;
}

} // namespace

std::vector<ModInfoEntry> enumerateServerResources(const std::string& serverDir)
{
    std::vector<ModInfoEntry> out;
    const std::filesystem::path base(utf8ToWide(serverDir));
    const std::pair<const wchar_t*, bool> kinds[] = {
        { L"mods", true },
        { L"plugins", false },
    };
    for (const auto& kind : kinds) {
        std::error_code ec;
        const std::filesystem::path dir = base / kind.first;
        if (!std::filesystem::exists(dir, ec)) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) {
                break;
            }
            if (!entry.is_regular_file()) {
                continue;
            }
            const std::wstring ext = entry.path().extension().wstring();
            const bool isLocked = ext == L".lock";
            if (!isLocked && ext != L".jar" && ext != L".zip") {
                continue;
            }
            if (isLocked) {
                // 只认 x.jar.lock / x.zip.lock(那是"禁用"的标记),其余 .lock 忽略。
                const std::wstring stem = entry.path().stem().wstring(); // x.jar
                const std::wstring inner = std::filesystem::path(stem).extension().wstring();
                if (inner != L".jar" && inner != L".zip") {
                    continue;
                }
            }
            ModInfoEntry e = parseJar(entry.path(), kind.second);
            e.disabled = isLocked;
            out.push_back(std::move(e));
        }
    }
    // 同组内:启用的在前、已禁用的在后(禁用的是"收起来"的东西,不该占头条)。
    std::stable_sort(out.begin(), out.end(),
                     [](const ModInfoEntry& a, const ModInfoEntry& b) {
                         if (a.isMod != b.isMod) {
                             return a.isMod;
                         }
                         return static_cast<int>(a.disabled) < static_cast<int>(b.disabled);
                     });
    return out;
}

bool setResourceDisabled(const std::string& serverDir, const std::wstring& fileName,
                         bool disabled, std::string& errorOut)
{
    errorOut.clear();
    try {
        std::error_code ec;
        const std::filesystem::path base(utf8ToWide(serverDir));
        // mods / plugins 两处都找一遍:调用方只给了文件名。
        for (const wchar_t* dirName : { L"mods", L"plugins" }) {
            const std::filesystem::path from = base / dirName / fileName;
            if (!std::filesystem::exists(from, ec)) {
                continue;
            }
            const std::wstring name = from.filename().wstring();
            const bool locked = endsWith(toLower(wideToUtf8(name)), ".lock");
            if (disabled == locked) {
                return true; // 已经是目标状态
            }
            const std::filesystem::path toFull =
                disabled ? std::filesystem::path(from.wstring() + L".lock")
                         : (base / dirName / name.substr(0, name.size() - 5));
            if (std::filesystem::exists(toFull, ec)) {
                errorOut = "同名文件已存在: " + wideToUtf8(toFull.filename().wstring());
                return false;
            }
            std::filesystem::rename(from, toFull, ec);
            if (ec) {
                // 最常见的原因:服务器正在运行,JVM 占着 jar(Windows 上文件被占用
                // 时重命名会直接失败)。给一句用户能懂的话,而不是抛错误码。
                errorOut = "重命名失败(可能服务器正在运行、文件被占用;请先停止服务器再试): "
                           + ec.message();
                return false;
            }
            return true;
        }
        errorOut = "找不到文件: " + wideToUtf8(fileName);
        return false;
    } catch (const std::exception& e) {
        errorOut = std::string("操作异常: ") + e.what();
        return false;
    } catch (...) {
        errorOut = "操作异常";
        return false;
    }
}

} // namespace ccgsl
