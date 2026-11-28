/*
 * CCGSL - CoreCreateGameServerLauncher
 * 更新检查的来源解析(单一实现)。
 *
 * 背景(2026-09-20 实测,Mac 与 Windows 主机两个出口 IP 都是同一结果):
 *   - api/v5 的 `repos/<owner>/<repo>/releases` 在**没有任何令牌**时按出口 IP
 *     限流,第一次请求就返回 `403 Forbidden (Rate Limit Exceeded)`(35 字节),
 *     于是"检查更新"必然失败,而界面上只看到一句"无法访问发行版列表";
 *   - 同一个仓库的网页版 `<base>/<owner>/<repo>/releases.json` 不需要令牌,
 *     连续 5 次请求都是 HTTP 200 且字节数一致,data 结构与 API 等价:
 *       {count, releases:[{tag:{name}, operating:{...},
 *                          release:{title, created_at, is_prerelease, description,
 *                                   attach_files:[{name, download_url,
 *                                                  cli_download_url}]}}]}
 *     其中 `cli_download_url` 就是 zip 直链,`description` 就是发行版正文。
 *
 * 本文件只做"把已经取到的 JSON 挑成一条发行版记录";发请求仍由
 * CCGSLUpdateService 负责 —— 这样挑选规则可以用**真实报文**在任意平台回归
 * (见验收记录:真实 releases.json 报文 + 4 个负数对照)。
 */
#pragma once

#include <cctype>
#include <string>

#include "CCGSLVersion.h"        // compareVersion(版本比较的唯一实现)
#include "nlohmann/json.hpp"     // third-party/nlohmann/json.hpp

namespace ccgsl {

// 一条可用的发行版记录(字段已归一,调用方不再碰原始 JSON)。
struct UpdateRelease
{
    std::string tag;      // 版本 tag,如 1.0.0.324
    std::string name;     // 发行版标题(通常就是 zip 文件名)
    std::string assetUrl; // zip 直链(绝对地址)
    std::string body;     // 更新说明原文(markdown;由 changelogFromReleaseJson 归一)
};

namespace update_sources_detail {

inline const nlohmann::json& emptyObject()
{
    static const nlohmann::json kEmpty = nlohmann::json::object();
    return kEmpty;
}

// 取子对象:缺失或类型不符都返回空对象(绝不抛异常 —— 上游页面结构可能变)。
inline const nlohmann::json& objectAt(const nlohmann::json& node, const char* key)
{
    if (!node.is_object()) {
        return emptyObject();
    }
    const auto it = node.find(key);
    if (it == node.end() || !it->is_object()) {
        return emptyObject();
    }
    return *it;
}

// 取子数组:缺失或类型不符返回空数组。
inline const nlohmann::json& arrayAt(const nlohmann::json& node, const char* key)
{
    static const nlohmann::json kEmpty = nlohmann::json::array();
    if (!node.is_object()) {
        return kEmpty;
    }
    const auto it = node.find(key);
    if (it == node.end() || !it->is_array()) {
        return kEmpty;
    }
    return *it;
}

// 取字符串字段:缺失/类型不符返回空串。
inline std::string stringAt(const nlohmann::json& node, const char* key)
{
    if (!node.is_object()) {
        return std::string();
    }
    const auto it = node.find(key);
    if (it == node.end() || !it->is_string()) {
        return std::string();
    }
    return it->get<std::string>();
}

// 与既有实现保持同一判定:文件名(忽略大小写)里出现 ".zip"。
inline bool looksLikeZip(const std::string& name)
{
    std::string lower;
    lower.reserve(name.size());
    for (const char c : name) {
        lower.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(c))));
    }
    return lower.find(".zip") != std::string::npos;
}

} // namespace update_sources_detail

// 从网页版 releases.json 里挑出**版本号最大**的那条发行版。
// base: 站点根(如 https://gitee.com),用于把相对 download_url 拼成绝对地址。
// 返回 false 时 why 是给用户看的原因(仓库没有版本 / 没有 zip 附件)。
inline bool pickLatestFromWebJson(const nlohmann::json& doc, const std::string& base,
                                  UpdateRelease& out, std::string& why)
{
    using namespace update_sources_detail;
    const nlohmann::json& items = arrayAt(doc, "releases");
    if (items.empty()) {
        why = "仓库还没有发布任何版本";
        return false;
    }
    std::string bestTag;
    const nlohmann::json* best = nullptr;
    for (const auto& item : items) {
        const std::string tag = stringAt(objectAt(item, "tag"), "name");
        if (tag.empty()) {
            continue;
        }
        if (best != nullptr && compareVersion(tag, bestTag) <= 0) {
            continue;
        }
        bestTag = tag;
        best = &item;
    }
    if (best == nullptr) {
        why = "发行版列表缺少版本号";
        return false;
    }
    const nlohmann::json& rel = objectAt(*best, "release");
    UpdateRelease pick;
    pick.tag = bestTag;
    pick.name = stringAt(rel, "title");
    pick.body = stringAt(rel, "description");
    for (const auto& file : arrayAt(rel, "attach_files")) {
        if (!looksLikeZip(stringAt(file, "name"))) {
            continue;
        }
        // cli_download_url 是绝对直链(releases/download/<tag>/<file>);
        // 老报文没有这个键时退回 download_url(站点内相对路径)。
        std::string url = stringAt(file, "cli_download_url");
        if (url.empty()) {
            const std::string relative = stringAt(file, "download_url");
            url = (!relative.empty() && relative[0] == '/') ? base + relative : relative;
        }
        if (!url.empty()) {
            pick.assetUrl = url;
            break;
        }
    }
    if (pick.assetUrl.empty()) {
        why = "发行版 " + bestTag + " 没有可用的 zip 附件";
        return false;
    }
    out = pick;
    return true;
}

} // namespace ccgsl
