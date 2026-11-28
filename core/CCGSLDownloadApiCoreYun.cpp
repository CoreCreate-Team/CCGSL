#include "pch.h"

#include "CCGSLDownloadApi.h"
#include "CCGSLCoreMirrors.h"
#include "CCGSLDownloadApiDetail.h"

#include "CCGSLCommon.h"
#include "CCGSLCoreYunFileSelection.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLProbe.h"

#include <memory>
#include <string>
#include <vector>

namespace ccgsl {

namespace {

std::wstring coreyunBase()
{
    return utf8ToWide(coreMirrorsApiBase());
}

} // namespace

void CCGSLDownloadApi::fetchCoreyunCores()
{
    // 取证埋点:镜像源"核心列表"拉取的发起耗时(真正的网络在工作线程,
    // 见 getJson 内的埋点;这里记的是 UI 侧调用链的耗时与线程)。
    ProbeScope probeFetchCores("downloadapi fetchCoreyunCores(镜像源核心列表)");
    // GET /api/v1/types → { count, types: [ {type, name, description, ...} ] }
    getJson(coreyunBase() + L"/types", "CoreYun", [this](const json& v) {
        json cores = json::array();
        if (v.is_object() && v.contains("types") && v["types"].is_array()) {
            for (const auto& e : v["types"]) {
                if (!e.is_object() || jsonString(e, "name").empty()) {
                    continue;
                }
                json core{
                    {"name", jsonString(e, "name")},
                    {"type", jsonString(e, "type")},
                    {"description", jsonString(e, "description")},
                    {"homepage", jsonString(e, "homepage")},
                    {"icon", jsonString(e, "icon")},
                    {"category", jsonString(e, "category")},
                    {"deprecated", e.value("deprecated", false)},
                };
                cores.push_back(core);
            }
        }
        if (m_cyCoresCb) {
            m_cyCoresCb(cores);
        }
    });
}

void CCGSLDownloadApi::fetchCoreyunVersions(const std::string& type)
{
    // GET /api/v1/types/{type}/versions → { game_versions: [...] }
    getJson(coreyunBase() + L"/types/" + utf8ToWide(type) + L"/versions", "CoreYun",
            [this, type](const json& v) {
        json versions = json::array();
        if (v.is_object() && v.contains("game_versions") && v["game_versions"].is_array()) {
            versions = v["game_versions"];
            sortVersionsDesc(versions);
        }
        if (m_cyVersionsCb) {
            m_cyVersionsCb(type, versions);
        }
    });
}

void CCGSLDownloadApi::fetchCoreyunBuilds(const std::string& type, const std::string& mcVersion)
{
    // GET /api/v1/types/{type}/versions/{game}?limit=25&offset=0
    // → { builds: [ {build, folder, files:[{file, size, url}]} ], count, offset, limit }
    // 构建列表分页(单页 25,部分版本 200+ 构建):按 offset 逐页拉全量,
    // 各页顺序即新→旧,合并后保持原顺序。count 缺失时以空页收尾。
    // 注意:next 存入 state 自持(首个调用返回后链条不断),完成后置空打破环。
    struct State {
        std::vector<json> builds;
        size_t total = 0;
        size_t offset = 0;
        size_t pages = 0; // 分页硬上限计数(镜像 count 不可信)
        std::string fileSelectionError;
        std::shared_ptr<std::function<void()>> next;
    };
    const auto state = std::make_shared<State>();
    const std::wstring base = coreyunBase() + L"/types/" + utf8ToWide(type)
                              + L"/versions/" + utf8ToWide(mcVersion);
    state->next = std::make_shared<std::function<void()>>();
    *state->next = [this, type, mcVersion, state, base]() {
        if (++state->pages > kMaxPaginationPages || state->builds.size() >= kMaxPaginationItems) {
            CCGSL_LOG_WARNING("coreyun 分页超过上限,按已取到的部分返回: pages="
                              + std::to_string(state->pages) + " items="
                              + std::to_string(state->builds.size()));
            state->next.reset();
            json out = json::array();
            for (const auto& b : state->builds) {
                out.push_back(b);
            }
            if (m_cyBuildsCb) {
                m_cyBuildsCb(CoreTarget{type, mcVersion}, out);
            }
            if (out.empty() && !state->fileSelectionError.empty() && m_errorCb) {
                m_errorCb("CoreYun", state->fileSelectionError);
            }
            return;
        }
        const std::wstring url = base + L"?offset=" + std::to_wstring(state->offset)
                                 + L"&limit=25";
        CCGSL_LOG_INFO("coreyun builds fetch: " + wideToUtf8(url));
        getJson(url, "CoreYun", [this, type, mcVersion, state, base](const json& v) {
            size_t pageCount = 0;
            if (v.is_object()) {
                if (v.contains("count") && v["count"].is_number_integer()) {
                    state->total = static_cast<size_t>(v["count"].get<long long>());
                }
                if (v.contains("builds") && v["builds"].is_array()) {
                    for (const auto& b : v["builds"]) {
                        if (!b.is_object()) {
                            continue;
                        }
                        const auto selected = selectCoreYunWindowsCoreFile(b, type, mcVersion);
                        if (!selected.ok()) {
                            const std::string reason = coreYunFileSelectionMessage(selected.status);
                            if (state->fileSelectionError.empty()) state->fileSelectionError = reason;
                            CCGSL_LOG_WARNING("coreyun skipped build: " + reason);
                            continue;
                        }
                        const json& file = selected.file;
                        json build{
                            {"core_version", jsonString(b, "build").empty()
                                                  ? jsonString(b, "folder")
                                                  : jsonString(b, "build")},
                            {"name", jsonString(b, "build")},
                            {"file", jsonString(file, "file")},
                            {"url", jsonString(file, "url")},
                            {"size", ccgsl::jget(file, "size", static_cast<long long>(0))},
                        };
                        if (jsonString(build, "url").empty()) {
                            continue;
                        }
                        state->builds.push_back(build);
                    }
                    pageCount = v["builds"].size();
                }
            }
            state->offset += pageCount;
            if (pageCount > 0 && (state->total == 0 || state->offset < state->total)) {
                (*state->next)(); // 下一页
                return;
            }
            state->next.reset();
            json out = json::array();
            for (const auto& b : state->builds) {
                out.push_back(b);
            }
            CCGSL_LOG_INFO("coreyun builds response: " + std::to_string(out.size()));
            if (m_cyBuildsCb) {
                m_cyBuildsCb(CoreTarget{type, mcVersion}, out);
            }
            if (out.empty() && !state->fileSelectionError.empty() && m_errorCb) {
                m_errorCb("CoreYun", state->fileSelectionError);
            }
        });
    };
    (*state->next)();
}

} // namespace ccgsl
