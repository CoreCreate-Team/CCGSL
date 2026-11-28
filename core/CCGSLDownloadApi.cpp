#include "pch.h"

#include "CCGSLDownloadApi.h"
#include "CCGSLDownloadApiDetail.h"

#include "CCGSLCommon.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLProbe.h"
#include "CCGSLThreading.h"
#include "CCGSLVersion.h"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <regex>
#include <thread>

#include <winrt/Windows.Storage.Streams.h>

namespace ccgsl {

namespace {

constexpr auto kUserAgent = L"Mozilla/5.0 CCGSL/1.0";

// 请求异常 → 可展示原因(单一实现):不能只回 "unknown",否则用户在网络
// 故障时只能看到「加载失败: unknown」,无法判断是 DNS/超时/证书还是解析失败。
// 绝不能抛:本函数本身运行在 catch 体内,再抛一次就是「双重故障」——
// 异常逃出后台线程 → 进程被终结(异常代码 0xE06D7363)。
std::string describeRequestException()
{
    try {
        throw;
    } catch (const winrt::hresult_error& e) {
        std::string msg;
        try {
            msg = sanitizeUtf8(wideToUtf8(e.message().c_str()));
        } catch (...) {
            msg.clear();
        }
        char buf[16];
        snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(e.code()));
        return std::string("HRESULT 0x") + buf + (msg.empty() ? "" : (": " + msg));
    } catch (const std::exception& e) {
        try {
            return sanitizeUtf8(e.what());
        } catch (...) {
            return "异常(原因不可读)";
        }
    } catch (...) {
        return "未知异常";
    }
}

// 字节序列是否为合法 UTF-8(与 nlohmann::detail::is_valid_utf8 同判定)。
bool isUtf8(const std::string& s)
{
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = p[i];
        size_t need = 0;
        if (c < 0x80) {
            need = 0;
        } else if ((c & 0xE0) == 0xC0) {
            need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            need = 3;
        } else {
            return false;
        }
        if (i + need >= s.size()) {
            return false;
        }
        for (size_t j = 1; j <= need; ++j) {
            if ((p[i + j] & 0xC0) != 0x80) {
                return false;
            }
        }
        i += need + 1;
    }
    return true;
}

// 读取字节流并转成可用文本(单一实现)。绝不使用 ReadAsStringAsync():它按
// Content-Type 声明把响应体转成 HSTRING,遇到非 UTF-8 字节(第三方镜像返回
// GBK/乱码,或声明 utf-8 却发了 GBK)直接抛 E_INVALID_CHARS(0x80070459),
// 这属于「服务端数据问题」,不该让整次获取失败;报错路径再抛一次就会让异常
// 逃出后台线程并终结进程(veh-last: 0xE06D7363)。
std::string readResponseText(const winrt::Windows::Web::Http::HttpResponseMessage& response)
{
    using namespace winrt::Windows::Storage::Streams;
    std::string raw;
    try {
        auto stream = response.Content().ReadAsInputStreamAsync().get();
        Buffer buffer(64 * 1024);
        for (;;) {
            const auto read =
                stream.ReadAsync(buffer, buffer.Capacity(), InputStreamOptions::None).get();
            if (read.Length() == 0) {
                break;
            }
            raw.append(reinterpret_cast<const char*>(read.data()), read.Length());
            if (raw.size() > 8u * 1024u * 1024u) {
                break; // 防御:镜像异常大回包不做无上限累积
            }
        }
    } catch (...) {
        raw.clear();
    }
    if (raw.empty()) {
        return std::string();
    }
    if (isUtf8(raw)) {
        return raw; // 常规路径:原样使用(不做任何替换,避免改动正常数据)
    }
    // 非 UTF-8(第三方镜像 GBK 回包):先按系统 ANSI 解码,失败再用消毒后的
    // 字节(替换为 U+FFFD)。永不抛异常——「能拿到多少就是多少」。
    if (const int need = MultiByteToWideChar(CP_ACP, 0, raw.data(),
                                             static_cast<int>(raw.size()), nullptr, 0);
        need > 0) {
        std::wstring wide(static_cast<size_t>(need), L'\0');
        MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(raw.size()), wide.data(),
                            need);
        const std::string alt = wideToUtf8(wide);
        if (!alt.empty() && isUtf8(alt)) {
            return alt;
        }
    }
    return sanitizeUtf8(raw);
}

// 单一请求核心(六个公开请求方法共用):构建客户端 → 附加头 →
// 发送(GET 或 JSON POST)→ 状态码校验 → 读响应体 → 解析 JSON。
// 失败返回 {"__error": message},调用方按 __error 区分成功与否;
// User-Agent、application/json 编码与错误处理策略统一在此处。
json requestJson(
    const winrt::Windows::Web::Http::HttpMethod& method,
    const std::wstring& url,
    const std::vector<std::pair<std::wstring, std::wstring>>& headers,
    const std::optional<std::wstring>& bodyContent)
{
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kUserAgent);
        for (const auto& h : headers) {
            client.DefaultRequestHeaders().TryAppendWithoutValidation(h.first, h.second);
        }
        winrt::Windows::Foundation::Uri uri(url);
        winrt::Windows::Web::Http::HttpResponseMessage response{ nullptr };
        if (bodyContent.has_value()) {
            winrt::Windows::Web::Http::HttpStringContent content(
                *bodyContent, winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                L"application/json");
            response = client.PostAsync(uri, content).get();
        } else {
            response = client.GetAsync(uri).get();
        }
        if (!response.IsSuccessStatusCode()) {
            return json{{"__error",
                         "HTTP " + std::to_string(static_cast<int>(response.StatusCode()))}};
        }
        // 读体 → 解析:每一层失败都返回 {__error},任何路径都不抛异常
        // (后台线程上的未捕获异常 = 进程终止)。
        const std::string text = readResponseText(response);
        if (text.empty()) {
            // 空响应体 / 编码完全不可用:镜像重启、网关空回包、GBK 乱码的
            // 真实形态,必须明确报错而不是静默当成「0 个构建」。
            return json{{"__error", "响应为空(服务端未返回内容或编码无法转换)"}};
        }
        try {
            return json::parse(text);
        } catch (const std::exception& e) {
            // 解析失败原因里可能带响应片段(第三方 GBK 字节):统一消毒,
            // 避免非法 UTF-8 进入 GUI/日志/JSON 序列化。
            return json{{"__error", std::string("响应不是合法 JSON: ")
                                        + sanitizeUtf8(e.what())}};
        } catch (...) {
            return json{{"__error", "响应不是合法 JSON(未知解析异常)"}};
        }
    } catch (...) {
        return json{{"__error", describeRequestException()}};
    }
}

} // namespace

void sortVersionsDesc(json& versions)
{
    if (!versions.is_array()) {
        return;
    }
    std::vector<std::string> vs;
    for (const auto& v : versions) {
        if (v.is_string()) {
            vs.push_back(v.get<std::string>());
        }
    }
    std::stable_sort(vs.begin(), vs.end(), [](const std::string& a, const std::string& b) {
        return ccgsl::versionGreater(a, b);
    });
    versions = json::array();
    for (const auto& s : vs) {
        versions.push_back(s);
    }
}

CCGSLDownloadApi& CCGSLDownloadApi::instance()
{
    static CCGSLDownloadApi api;
    return api;
}

void CCGSLDownloadApi::runAsync(std::function<void()> fn)
{
    // Total: a throw in a detached thread would std::terminate the app.
    runDetached([this, fn = std::move(fn)]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        try {
            fn();
        } catch (const std::exception& e) {
            if (m_errorCb) {
                m_errorCb("api", e.what());
            }
        } catch (...) {
            if (m_errorCb) {
                m_errorCb("api", "unknown");
            }
        }
    });
}

void CCGSLDownloadApi::getJson(const std::wstring& url, const std::string& api,
                               std::function<void(const json&)> onDone)
{
    runAsync([this, url, api, onDone = std::move(onDone)]() {
        // 取证埋点:测单次 HTTP 请求的真实耗时与线程 id。必须放在 runAsync 的
        // lambda 内部——getJson 本身只是派发到工作线程后立刻返回,在外面测等于
        // 什么都没测。高频点只在离开时记一行(超过阈值才打 [SLOW])。
        ProbeScope probeGetJson("downloadapi getJson(单次 HTTP 请求)", true);
        const json r = requestJson(winrt::Windows::Web::Http::HttpMethod::Get(), url, {},
                                   std::nullopt);
        if (r.contains("__error")) {
            const std::string msg = jsonString(r, "__error");
            CCGSL_LOG_WARNING("downloadapi: " + api + " " + msg + " url=" + wideToUtf8(url));
            if (m_errorCb) {
                m_errorCb(api, msg);
            }
            return;
        }
        onDone(r);
    });
}

void CCGSLDownloadApi::fetchJson(const std::wstring& url, std::function<void(const json&)> onDone)
{
    runAsync([url, onDone = std::move(onDone)]() {
        onDone(requestJson(winrt::Windows::Web::Http::HttpMethod::Get(), url, {}, std::nullopt));
    });
}

void CCGSLDownloadApi::fetchJsonHeaders(
    const std::wstring& url, const std::vector<std::pair<std::wstring, std::wstring>>& headers,
    std::function<void(const json&)> onDone)
{
    runAsync([url, headers, onDone = std::move(onDone)]() {
        onDone(requestJson(winrt::Windows::Web::Http::HttpMethod::Get(), url, headers,
                           std::nullopt));
    });
}

void CCGSLDownloadApi::postJsonBody(const std::wstring& url, const json& body,
                                    std::function<void(const json&)> onDone)
{
    runAsync([url, body, onDone = std::move(onDone)]() {
        onDone(requestJson(winrt::Windows::Web::Http::HttpMethod::Post(), url, {},
                           utf8ToWide(body.dump())));
    });
}

} // namespace ccgsl
