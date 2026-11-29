#pragma once

#include "core/CCGSLJsonSafe.h"

#include <string>
#include <string_view>

namespace winrt::CCGSL::implementation {

struct ProjectInfo {
    std::string source;
    std::string id;
    std::string slug;
    std::string title;
    std::string desc;
    std::string iconUrl;
    std::string kind; // "mod", "plugin", or empty for dual-platform/unknown projects.
    std::string publisherUrl;
    std::string mcmodUrl;
};

namespace projectInfoDetail {

inline bool validSegment(std::string_view value)
{
    return !value.empty() && value.size() <= 255 && value != "." && value != ".."
        && value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")
            == std::string_view::npos;
}

inline std::string modrinthKind(const nlohmann::json& hit, std::string_view kindFilter)
{
    bool mod = false, plugin = false;
    const auto tags = hit.find("categories");
    if (tags != hit.end() && tags->is_array()) {
        for (const auto& tag : *tags) {
            if (!tag.is_string()) continue;
            const auto& value = tag.get_ref<const std::string&>();
            mod |= value == "fabric" || value == "forge" || value == "neoforge"
                || value == "quilt" || value == "liteloader" || value == "rift"
                || value == "modloader" || value == "babric" || value == "ornithe";
            plugin |= value == "bukkit" || value == "spigot" || value == "paper"
                || value == "purpur" || value == "folia" || value == "sponge"
                || value == "bungeecord" || value == "waterfall" || value == "velocity";
        }
    }
    if (mod && plugin) {
        return (kindFilter == "mod" || kindFilter == "plugin") ? std::string(kindFilter) : std::string();
    }
    if (plugin) return "plugin";
    if (mod) return "mod";
    const auto type = ccgsl::jget(hit, "project_type", std::string());
    return (type == "mod" || type == "plugin") ? type : std::string();
}

inline std::string mcmodClassUrl(const std::string& url)
{
    constexpr std::string_view base = "https://www.mcmod.cn/class/";
    constexpr std::string_view ext = ".html";
    if (url.compare(0, base.size(), base) != 0 || url.size() <= base.size() + ext.size()
        || url.compare(url.size() - ext.size(), ext.size(), ext) != 0) return {};
    const std::string_view id(url.data() + base.size(), url.size() - base.size() - ext.size());
    return id.find_first_not_of("0123456789") == id.npos ? url : std::string();
}

} // namespace projectInfoDetail

inline ProjectInfo parseProject(const std::string& source, const nlohmann::json& raw, std::string_view kindFilter = {})
{
    using projectInfoDetail::validSegment;
    ProjectInfo p;
    p.source = source;
    if (source == "modrinth") {
        p.id = ccgsl::jget(raw, "project_id", std::string());
        p.slug = ccgsl::jget(raw, "slug", std::string());
        p.title = ccgsl::jget(raw, "title", std::string());
        p.desc = ccgsl::jget(raw, "description", std::string());
        p.iconUrl = ccgsl::jget(raw, "icon_url", std::string());
        p.kind = projectInfoDetail::modrinthKind(raw, kindFilter);
        if (!validSegment(p.id)) return {};
        // Project IDs remain stable across renames and cover both mod and plugin releases.
        p.publisherUrl = "https://modrinth.com/project/" + p.id;
        p.mcmodUrl = projectInfoDetail::mcmodClassUrl(ccgsl::jget(raw, "wiki_url", std::string()));
    } else if (source == "curseforge") {
        const auto id = ccgsl::jget(raw, "id", 0LL);
        constexpr std::string_view modBase = "https://www.curseforge.com/minecraft/mc-mods/";
        constexpr std::string_view pluginBase = "https://www.curseforge.com/minecraft/bukkit-plugins/";
        const auto links = raw.find("links");
        const auto web = links == raw.end() ? std::string() : ccgsl::jget(*links, "websiteUrl", std::string());
        auto classId = ccgsl::jget(raw, "classId", 0);
        if (classId == 0 && web.starts_with(modBase)) classId = 6;
        if (classId == 0 && web.starts_with(pluginBase)) classId = 5;
        if (id <= 0 || (classId != 5 && classId != 6)) return {};
        p.id = std::to_string(id);
        p.kind = classId == 5 ? "plugin" : "mod";
        p.slug = ccgsl::jget(raw, "slug", std::string());
        p.title = ccgsl::jget(raw, "name", std::string());
        p.desc = ccgsl::jget(raw, "summary", std::string());
        const auto base = classId == 5 ? pluginBase : modBase;
        if (web.starts_with(base) && validSegment(std::string_view(web).substr(base.size()))) {
            p.publisherUrl = web;
        } else if (validSegment(p.slug)) {
            p.publisherUrl = std::string(base) + p.slug;
        }
        if (links != raw.end()) {
            p.mcmodUrl = projectInfoDetail::mcmodClassUrl(ccgsl::jget(*links, "wikiUrl", std::string()));
        }
        const auto logo = raw.find("logo");
        if (logo != raw.end()) p.iconUrl = ccgsl::jget(*logo, "thumbnailUrl", std::string());
    } else if (source == "hangar") {
        const auto ns = raw.find("namespace");
        if (ns == raw.end()) return {};
        p.slug = ccgsl::jget(*ns, "slug", std::string());
        if (!validSegment(p.slug)) return {};
        const auto id = ccgsl::jget(raw, "id", 0LL);
        p.id = id > 0 ? std::to_string(id) : p.slug;
        p.kind = "plugin";
        const auto owner = ccgsl::jget(*ns, "owner", std::string());
        if (validSegment(owner)) p.publisherUrl = "https://hangar.papermc.io/" + owner + "/" + p.slug;
        p.title = ccgsl::jget(raw, "name", std::string());
        p.desc = ccgsl::jget(raw, "description", std::string());
        p.iconUrl = ccgsl::jget(raw, "avatarUrl", std::string());
    }
    return p.title.empty() ? ProjectInfo{} : p;
}

} // namespace winrt::CCGSL::implementation
