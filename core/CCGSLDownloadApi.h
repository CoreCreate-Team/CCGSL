/*
 * CCGSL - CoreCreateGameServerLauncher
 * Download-source API service. Uses WinRT HttpClient on background threads.
 */
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

// 「下载目标」的定位:核心类型 + MC 版本。这两个值永远同行(构建列表按这两维
// 查询),原先以两个裸字符串并排穿过回调签名(F-105):
//     std::function<void(const std::string&, const std::string&, const json&)>
// —— 两个参数同类型,调用点写反编译器不报错,读代码也只能靠位置猜。现在合成
// 一个具名值对象,回调参数一眼就能看出"这是核心+版本"。
// (版本列表只按核心类型查询,单个字符串不构成泥团,签名保持不变。)
struct CoreTarget
{
    std::string coreType;
    std::string mcVersion;
};

class CCGSLDownloadApi
{
public:
    static CCGSLDownloadApi& instance();

    // 后端只有这两个:它们是仅有的、真正提供核心目录契约的镜像源,也是下载页
    // 下拉里仅有的两项。MCSL-Sync / Polars / 雨云 AList 目录从来没有核心目录
    // 契约、也从未接线 —— 曾经只作为"可选镜像源"出现在下拉里,选它们会被静默
    // 当成创云镜像,故整体删除而不是保留成看似可用的死后端。
    //
    // FastMirror: https://download.fastmirror.net/api/v3
    void fetchFastMirrorCores();
    void fetchFastMirrorBuilds(const std::string& name, const std::string& mcVersion);

    // 创云镜像 /api/v1（mcjars 风格 API）
    void fetchCoreyunCores();
    void fetchCoreyunVersions(const std::string& type);
    void fetchCoreyunBuilds(const std::string& type, const std::string& mcVersion);

    // 通用 JSON GET(模组/插件页等)。回调在工作线程;响应解析失败时
    // 回调收到 {"__error": 说明}。
    void fetchJson(const std::wstring& url, std::function<void(const json&)> onDone);
    void fetchJsonHeaders(const std::wstring& url,
                          const std::vector<std::pair<std::wstring, std::wstring>>& headers,
                          std::function<void(const json&)> onDone);
    // JSON 请求体 POST(OpenList 等)。
    void postJsonBody(const std::wstring& url, const json& body, std::function<void(const json&)> onDone);

    // Callbacks (fired from background threads; marshal in the UI layer).
    using CoresCallback = std::function<void(const json&)>;
    using VersionsCallback = std::function<void(const json&)>;
    // 构建列表:两条源(FastMirror / 创云)共用同一个签名 (CoreTarget, builds)。
    using BuildsCallback = std::function<void(const CoreTarget& target, const json& builds)>;
    using ApiErrorCallback = std::function<void(const std::string& api, const std::string& error)>;

    void setFastMirrorCoresCallback(CoresCallback cb) { m_fmCoresCb = std::move(cb); }
    void setFastMirrorBuildsCallback(BuildsCallback cb) { m_fmBuildsCb = std::move(cb); }
    void setCoreyunCoresCallback(CoresCallback cb) { m_cyCoresCb = std::move(cb); }
    void setCoreyunVersionsCallback(std::function<void(const std::string&, const json&)> cb) { m_cyVersionsCb = std::move(cb); }
    void setCoreyunBuildsCallback(BuildsCallback cb) { m_cyBuildsCb = std::move(cb); }
    void setApiErrorCallback(ApiErrorCallback cb) { m_errorCb = std::move(cb); }

private:
    CCGSLDownloadApi() = default;

    void runAsync(std::function<void()> fn);
    void getJson(const std::wstring& url, const std::string& api, std::function<void(const json&)> onDone);

    CoresCallback m_fmCoresCb;
    BuildsCallback m_fmBuildsCb;
    CoresCallback m_cyCoresCb;
    std::function<void(const std::string&, const json&)> m_cyVersionsCb;
    BuildsCallback m_cyBuildsCb;
    ApiErrorCallback m_errorCb;
};

} // namespace ccgsl
