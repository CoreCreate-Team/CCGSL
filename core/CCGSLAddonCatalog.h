#pragma once

#include "CCGSLAddonPlanPolicy.h"
#include "CCGSLCloudInit.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLTextUtils.h"
#include <chrono>
#include <string_view>

namespace ccgsl::addonplan {

// These publishers use RFC 3339 with differing UTC offsets and fractional precision.
inline std::optional<std::pair<std::int64_t, int>> publicationTime(std::string_view text)
{
    if (text.size() < 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':') return {};
    auto number = [&](size_t start, size_t digits) {
        int value = 0;
        for (const char c : text.substr(start, digits)) {
            if (c < '0' || c > '9') return -1;
            value = value * 10 + c - '0';
        }
        return value;
    };
    const int y = number(0, 4), m = number(5, 2), d = number(8, 2);
    const int hh = number(11, 2), mm = number(14, 2), ss = number(17, 2);
    if (y < 1 || m < 1 || d < 1 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59)
        return {};
    using namespace std::chrono;
    const year_month_day date = year(y) / static_cast<unsigned>(m) / static_cast<unsigned>(d);
    if (!date.ok()) return {};
    size_t pos = 19;
    int nanos = 0;
    if (text[pos] == '.') {
        const auto first = ++pos;
        int scale = 100000000;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            nanos += (text[pos++] - '0') * scale;
            scale /= 10;
        }
        if (pos == first) return {};
    }
    int offsetMinutes = 0;
    if (text.substr(pos) != "Z") {
        if (text.size() != pos + 6 || (text[pos] != '+' && text[pos] != '-') || text[pos+3] != ':') return {};
        const int hours = number(pos+1, 2), minutes = number(pos+4, 2);
        if (hours < 0 || hours > 23 || minutes < 0 || minutes > 59) return {};
        offsetMinutes = (text[pos] == '+' ? 1 : -1) * (hours * 60 + minutes);
    }
    const auto point = sys_days(date) + seconds(hh * 3600 + mm * 60 + ss - offsetMinutes * 60);
    return std::pair<std::int64_t, int>{point.time_since_epoch().count(), nanos};
}

inline bool includes(const json& values, const std::string& wanted)
{
    if (!values.is_array() || wanted.empty()) return false;
    return std::any_of(values.begin(), values.end(), [&](const auto& item) {
        return item.is_string() && iequals(item.template get<std::string>(), wanted);
    });
}

inline std::string field(const json& object, const char* name)
{
    return jget(object, name, std::string());
}

inline std::string positiveId(const json& object, const char* name)
{
    const auto value = jget(object, name, 0LL);
    return value > 0 ? std::to_string(value) : std::string{};
}

inline std::uint64_t byteCount(const json& object, const char* name)
{
    const auto value = jget(object, name, 0LL);
    return value > 0 ? static_cast<std::uint64_t>(value) : 0;
}

inline bool validHex(const std::string& s, size_t size)
{
    return s.size() == size && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

inline bool jarName(const std::string& name)
{
    return name.size() > 4 && endsWith(toLower(name), ".jar") && cloud::cloudInitSafeFileName(name);
}

inline bool modrinthLoader(const json& list, const std::string& target)
{
    return includes(list, target) || (target == "paper" && includes(list, "spigot")) ||
           ((target == "spigot" || target == "paper") && includes(list, "bukkit"));
}

inline void modrinthRelations(Release& release, const json& deps)
{
    if (!deps.is_array()) { release.metadataError = "发布平台未返回依赖信息。"; return; }
    for (const auto& dep : deps) {
        const auto type = field(dep, "dependency_type");
        if (type == "embedded" || type == "optional") continue;
        Relation edge{field(dep, "project_id"), field(dep, "version_id"), type == "incompatible"};
        if ((type != "required" && !edge.incompatible) || (edge.projectId.empty() && edge.versionId.empty())) {
            release.metadataError = "有一项依赖缺少可验证的发布信息。";
            return;
        }
        release.relations.push_back(std::move(edge));
    }
}

inline void curseforgeRelations(Release& release, const json& deps)
{
    if (!deps.is_array()) { release.metadataError = "发布平台未返回依赖信息。"; return; }
    for (const auto& dep : deps) {
        const int type = jget(dep, "relationType", 0);
        if (type == 1 || type == 2 || type == 4 || type == 6) continue;
        Relation edge{positiveId(dep, "modId"), {}, type == 5};
        if ((type != 3 && !edge.incompatible) || edge.projectId.empty()) {
            release.metadataError = "有一项依赖缺少可验证的发布信息。";
            return;
        }
        release.relations.push_back(std::move(edge));
    }
}

inline void readModrinth(Release& r, const AddonInstallRequest& req, const json& v)
{
    auto& f = r.file;
    if (field(v, "project_id") != req.projectId) throw std::runtime_error("Modrinth 返回了其他项目的版本。");
    f.versionId = field(v, "id");
    const auto channel = field(v, "version_type");
    r.stable = channel == "release";
    r.publishedUtc = publicationTime(field(v, "date_published"));
    const auto version = field(v, "version_number");
    r.versionLabel = version.empty() ? f.versionId : version;
    if (!channel.empty()) r.versionLabel += " (" + channel + ")";
    const auto& files = v.at("files");
    if (!files.is_array()) return;
    const json* pick = nullptr;
    for (const auto& item : files) {
        if (!jarName(field(item, "filename"))) continue;
        if (!pick || jget(item, "primary", false)) pick = &item;
        if (jget(item, "primary", false)) break;
    }
    if (!pick) return;
    f.fileName = field(*pick, "filename");
    f.url = field(*pick, "url");
    f.size = byteCount(*pick, "size");
    f.sha1 = toLower(field(pick->at("hashes"), "sha1"));
    r.compatible = includes(v.at("game_versions"), req.gameVersion) &&
                   modrinthLoader(v.at("loaders"), req.loader) && field(v, "environment") != "client_only";
    modrinthRelations(r, v.contains("dependencies") ? v.at("dependencies") : json(nullptr));
}

inline void readCurseForge(Release& r, const AddonInstallRequest& req, const json& v, bool plugin)
{
    auto& f = r.file;
    if (positiveId(v, "modId") != req.projectId || jget(v, "gameId", 0) != 432)
        throw std::runtime_error("CurseForge 返回了其他项目或游戏的版本。");
    f.versionId = positiveId(v, "id");
    r.stable = jget(v, "releaseType", 0) == 1;
    r.publishedUtc = publicationTime(field(v, "fileDate"));
    r.versionLabel = field(v, "displayName");
    f.fileName = field(v, "fileName");
    f.url = field(v, "downloadUrl");
    f.size = byteCount(v, "fileLength");
    for (const auto& h : v.at("hashes"))
        if (jget(h, "algo", 0) == 1) f.sha1 = toLower(field(h, "value"));
    const auto& tags = v.at("gameVersions");
    const bool bukkit = req.loader == "bukkit" || req.loader == "spigot" || req.loader == "paper";
    const bool loaderMatches = plugin ? (bukkit || includes(tags, req.loader)) : includes(tags, req.loader);
    r.compatible = loaderMatches && includes(tags, req.gameVersion) &&
                   (!includes(tags, "client") || includes(tags, "server"));
    if (!jget(v, "isAvailable", false)) f.url.clear();
    curseforgeRelations(r, v.contains("dependencies") ? v.at("dependencies") : json(nullptr));
}

inline void readHangar(Release& r, const AddonInstallRequest& req, const json& v)
{
    auto& f = r.file;
    if (!req.projectId.empty() && req.projectId.find_first_not_of("0123456789") == std::string::npos &&
        positiveId(v, "projectId") != req.projectId)
        throw std::runtime_error("Hangar 返回了其他项目的版本。");
    f.versionId = field(v, "name");
    const auto channel = v.find("channel");
    r.stable = channel != v.end() && iequals(field(*channel, "name"), "Release");
    r.publishedUtc = publicationTime(field(v, "createdAt"));
    r.versionLabel = f.versionId;
    const auto& downloads = v.at("downloads");
    if (!downloads.contains(req.loader)) return;
    const auto& file = downloads.at(req.loader);
    if (!file.contains("fileInfo") || !file.at("fileInfo").is_object()) return;
    const auto& info = file.at("fileInfo");
    f.fileName = field(info, "name");
    f.size = byteCount(info, "sizeBytes");
    f.sha256 = toLower(field(info, "sha256Hash"));
    f.url = field(file, "downloadUrl");
    if (f.url.empty() && field(file, "externalUrl").empty())
        f.url = "https://hangar.papermc.io/api/v1/projects/" + urlEncode(req.slug.empty() ? req.projectId : req.slug) +
                "/versions/" + urlEncode(f.versionId) + "/" + req.loader + "/download";
    const auto& platforms = v.at("platformDependencies");
    r.compatible = platforms.contains(req.loader) && includes(platforms.at(req.loader), req.gameVersion);
    const auto plugins = v.find("pluginDependencies");
    if (plugins == v.end() || !plugins->is_object()) {
        r.metadataError = "发布平台未返回插件依赖信息。";
        return;
    }
    const auto list = plugins->find(req.loader);
    if (list == plugins->end()) return;
    if (!list->is_array()) { r.metadataError = "插件依赖列表无效。"; return; }
    for (const auto& dep : *list) {
        if (!dep.contains("required") || !dep.at("required").is_boolean()) {
            r.metadataError = "无法确认插件的必需依赖。";
            return;
        }
        if (!dep.at("required").get<bool>()) continue;
        const auto id = positiveId(dep, "projectId");
        if (id.empty()) {
            r.metadataError = "请先手动安装外部前置插件 " + field(dep, "name") + "。";
            return;
        }
        r.relations.push_back({id, {}, false});
    }
}

using ReadJson = std::function<json(const std::string& url, bool officialCurseForge)>;
struct LocalMatch { std::string fileName; bool disabled = false; };
struct LocalFiles {
    std::function<bool(const std::filesystem::path&)> any;
    std::function<LocalMatch(const AddonInstallFile&)> find;
};

class Catalog {
public:
    Catalog(bool mirror, ReadJson get, LocalFiles local, std::function<bool()> cancelled)
        : mirror_(mirror), get_(std::move(get)), local_(std::move(local)), cancelled_(std::move(cancelled)) {}

    bool hasLocal(const AddonInstallRequest& req) const { return local_.any(req.directory); }

    std::string projectForVersion(const AddonInstallRequest& req, const std::string& version)
    {
        if (req.source != "modrinth" || version.empty()) throw std::runtime_error("前置依赖缺少项目编号。");
        const auto it = pinnedProjects_.find(version);
        if (it != pinnedProjects_.end()) return it->second;
        const auto v = get_(mrBase() + "/version/" + urlEncode(version), false);
        const auto project = field(v, "project_id");
        if (field(v, "id") != version || project.empty()) throw std::runtime_error("无法核对前置依赖的指定版本。");
        pinnedProjects_[version] = project;
        return project;
    }

    const std::vector<Release>& versions(const AddonInstallRequest& req, bool allGameVersions = false)
    {
        checkCancel(cancelled_);
        if (req.projectId.empty() || req.gameVersion.empty() || req.loader.empty() || req.directory.empty())
            throw std::runtime_error("请先选择服务器并指定游戏版本和加载器。");
        const bool installed = hasLocal(req);
        const CacheKey k{key(req), req.gameVersion, req.loader, req.cfLoader, installed ? "" : req.versionId, allGameVersions};
        if (const auto it = cache_.find(k); it != cache_.end()) return it->second;
        std::vector<Release> output;
        if (req.source == "modrinth") {
            if (!installed && !req.versionId.empty()) {
                append(req, get_(mrBase() + "/version/" + urlEncode(req.versionId), false), false, output);
            } else {
                auto url = mrBase() + "/project/" + urlEncode(req.projectId) + "/version";
                if (!allGameVersions) url += "?game_versions=" + urlEncode(json::array({req.gameVersion}).dump());
                const auto rows = get_(url, false);
                if (!rows.is_array()) throw std::runtime_error("Modrinth 版本列表无效。");
                for (const auto& row : rows) append(req, row, false, output);
            }
        } else if (req.source == "curseforge" || req.source == "hangar") {
            pagedVersions(req, output, allGameVersions);
        } else {
            throw std::runtime_error("该发布平台尚未提供安装接口。");
        }
        // Mirror APIs may return unordered pages. Sort after collecting every matching page.
        std::stable_sort(output.begin(), output.end(), preferredRelease);
        return cache_.emplace(k, std::move(output)).first->second;
    }

private:
    using CacheKey = std::tuple<Key, std::string, std::string, int, std::string, bool>;
    bool mirror_;
    ReadJson get_;
    LocalFiles local_;
    std::function<bool()> cancelled_;
    std::map<CacheKey, std::vector<Release>> cache_;
    std::map<std::string, std::string> pinnedProjects_;

    std::string mrBase() const { return mirror_ ? "https://mod.mcimirror.top/modrinth/v2" : "https://api.modrinth.com/v2"; }
    std::string cfBase() const { return mirror_ ? "https://mod.mcimirror.top/curseforge/v1" : "https://api.curseforge.com/v1"; }

    void append(const AddonInstallRequest& req, const json& row, bool plugin, std::vector<Release>& output)
    {
        checkCancel(cancelled_);
        Release r;
        auto& f = r.file;
        f.source = req.source;
        f.projectId = req.projectId;
        f.title = req.title;
        f.directory = req.directory;
        if (req.source == "modrinth") readModrinth(r, req, row);
        else if (req.source == "curseforge") readCurseForge(r, req, row, plugin);
        else readHangar(r, req, row);
        if (f.versionId.empty() || !jarName(f.fileName) || !f.size ||
            (!validHex(f.sha1, 40) && !validHex(f.sha256, 64))) return;
        const auto local = local_.find(f);
        if (!r.compatible && local.fileName.empty()) return;
        r.installedName = local.fileName;
        r.disabled = local.disabled;
        if (!startsWith(f.url, "https://")) f.url.clear();
        if (f.title.empty() || f.title == f.projectId) f.title = f.fileName;
        output.push_back(std::move(r));
    }

    void pagedVersions(const AddonInstallRequest& req, std::vector<Release>& output, bool allGameVersions)
    {
        const bool cf = req.source == "curseforge";
        const bool official = cf && !mirror_;
        const bool plugin = req.directory.filename() == "plugins";
        const auto project = urlEncode(!cf && !req.slug.empty() ? req.slug : req.projectId);
        if (cf) {
            const auto meta = get_(cfBase() + "/mods/" + project, official).at("data");
            if (positiveId(meta, "id") != req.projectId || jget(meta, "gameId", 0) != 432 ||
                jget(meta, "classId", 0) != (plugin ? 5 : 6))
                throw std::runtime_error(req.title + " 与所选服务器的资源类型不符。");
        } else if (!plugin || (req.loader != "PAPER" && req.loader != "WATERFALL" && req.loader != "VELOCITY")) {
            throw std::runtime_error("所选服务器不支持该 Hangar 插件平台。");
        }
        const bool hasInstalled = hasLocal(req);
        if (!hasInstalled && !req.versionId.empty()) {
            const auto id = urlEncode(req.versionId);
            const auto raw = get_(cf ? cfBase() + "/mods/" + project + "/files/" + id
                                     : "https://hangar.papermc.io/api/v1/projects/" + project + "/versions/" + id, official);
            append(req, cf ? raw.at("data") : raw, plugin, output);
            return;
        }
        std::string base = cf ? cfBase() + "/mods/" + project + "/files?pageSize=50"
                              : "https://hangar.papermc.io/api/v1/projects/" + project + "/versions?limit=25&platform=" + req.loader;
        if (!allGameVersions) {
            base += (cf ? "&gameVersion=" : "&platformVersion=") + urlEncode(req.gameVersion);
            if (cf && !hasInstalled && req.cfLoader > 0) base += "&modLoaderType=" + std::to_string(req.cfLoader);
        }
        for (size_t offset = 0; offset < 10000; ) {
            checkCancel(cancelled_);
            const auto page = get_(base + (cf ? "&index=" : "&offset=") + std::to_string(offset), official);
            const auto& rows = page.at(cf ? "data" : "result");
            if (!rows.is_array()) throw std::runtime_error("发布平台的版本列表无效。");
            for (const auto& row : rows) append(req, row, plugin, output);
            const auto total = jget(page.at("pagination"), cf ? "totalCount" : "count", -1);
            offset += rows.size();
            if (total < 0 || (rows.empty() && offset < static_cast<size_t>(total)))
                throw std::runtime_error("发布平台返回的分页信息不完整，请重试。");
            if (offset >= static_cast<size_t>(total)) return;
        }
        throw std::runtime_error("发布平台的版本数量超出查询范围，暂时无法确认依赖。");
    }
};
} // namespace ccgsl::addonplan
