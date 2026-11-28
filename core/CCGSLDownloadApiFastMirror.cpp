#include "pch.h"

#include "CCGSLDownloadApi.h"
#include "CCGSLDownloadApiDetail.h"

#include "CCGSLCommon.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLProbe.h"

#include <memory>
#include <string>
#include <vector>

namespace ccgsl {

namespace {

std::wstring fastMirrorBase() { return L"https://download.fastmirror.net/api/v3"; }

} // namespace

void CCGSLDownloadApi::fetchFastMirrorCores()
{
    // 取证埋点:另一条镜像源的"核心列表"拉取(同上,真正的网络在 getJson 内)。
    ProbeScope probeFetchFastCores("downloadapi fetchFastMirrorCores(镜像源核心列表)");
    getJson(fastMirrorBase(), "FastMirror", [this](const json& v) {
        json cores = json::array();
        if (v.is_object() && v.value("success", false)) {
            const json& data = v["data"];
            if (data.is_array()) {
                for (const auto& e : data) {
                    if (e.is_object()) {
                        json core = e;
                        if (core.contains("mc_versions") && core["mc_versions"].is_array()) {
                            sortVersionsDesc(core["mc_versions"]);
                        }
                        cores.push_back(core);
                    }
                }
            }
        }
        if (m_fmCoresCb) {
            m_fmCoresCb(cores);
        }
    });
}

void CCGSLDownloadApi::fetchFastMirrorBuilds(const std::string& name, const std::string& mcVersion)
{
    // GET /api/v3/{name}/{version}?offset=0&limit=25
    // → { success, data: { builds: [...], offset, limit, count } }
    // 与创云镜像同一分页契约:按 offset 逐页拉全量(count 缺失以空页收尾)。
    // next 存入 state 自持(首个调用返回后链条不断),完成后置空打破环。
    struct State {
        std::vector<json> builds;
        size_t total = 0;
        size_t offset = 0;
        size_t pages = 0; // 分页硬上限计数(镜像 count 不可信)
        std::shared_ptr<std::function<void()>> next;
    };
    const auto state = std::make_shared<State>();
    const std::wstring base = fastMirrorBase() + L"/" + utf8ToWide(name) + L"/" + utf8ToWide(mcVersion);
    state->next = std::make_shared<std::function<void()>>();
    *state->next = [this, name, mcVersion, state, base]() {
        if (++state->pages > kMaxPaginationPages || state->builds.size() >= kMaxPaginationItems) {
            CCGSL_LOG_WARNING("FastMirror 分页超过上限,按已取到的部分返回: pages="
                              + std::to_string(state->pages) + " items="
                              + std::to_string(state->builds.size()));
            state->next.reset();
            json out = json::array();
            for (const auto& b : state->builds) {
                out.push_back(b);
            }
            if (m_fmBuildsCb) {
                m_fmBuildsCb(CoreTarget{name, mcVersion}, out);
            }
            return;
        }
        const std::wstring url = base + L"?offset=" + std::to_wstring(state->offset)
                                 + L"&limit=25";
        getJson(url, "FastMirror", [this, name, mcVersion, state, base](const json& v) {
            size_t pageCount = 0;
            if (v.is_object() && v.value("success", false) && v["data"].is_object()) {
                if (v["data"].contains("count") && v["data"]["count"].is_number_integer()) {
                    state->total = static_cast<size_t>(v["data"]["count"].get<long long>());
                }
                if (v["data"].contains("builds") && v["data"]["builds"].is_array()) {
                    for (const auto& b : v["data"]["builds"]) {
                        state->builds.push_back(b);
                    }
                    pageCount = v["data"]["builds"].size();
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
            if (m_fmBuildsCb) {
                m_fmBuildsCb(CoreTarget{name, mcVersion}, out);
            }
        });
    };
    (*state->next)();
}

} // namespace ccgsl
