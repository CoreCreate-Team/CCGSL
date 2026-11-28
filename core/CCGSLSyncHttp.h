/*
 * CCGSL - CoreCreateGameServerLauncher
 * 同步 HTTP 请求(单一实现:更新检查 GET 与基岩 wiki POST form 共用):
 * 带超时的 winrt HttpClient 封装;成功返回 body,失败/超时返回空串。
 */
#pragma once

#include <chrono>
#include <string>

namespace ccgsl {

// method: "GET" / "POST"。bodyUtf8/contentType 仅 POST 使用(可空)。
// statusOut:可选出参;拿到响应时写入 HTTP 状态码(如 403),超时/异常/没拿到
// 响应时写 0。更新检查要靠它把"为什么失败"写进给用户看的错误文案 ——
// 只返回空串的话,限流 403 与断网是同一条信息(2026-09-20 实测踩过)。
inline std::string syncHttpRequest(const std::wstring& method, const std::wstring& url,
                                   const std::string& bodyUtf8, const std::wstring& contentType,
                                   int timeoutSec, const wchar_t* userAgent,
                                   int* statusOut = nullptr)
{
    if (statusOut != nullptr) {
        *statusOut = 0;
    }
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(userAgent);
        winrt::Windows::Web::Http::HttpRequestMessage msg;
        msg.RequestUri(winrt::Windows::Foundation::Uri(url));
        if (method == L"POST") {
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Post());
            msg.Content(winrt::Windows::Web::Http::HttpStringContent(
                winrt::hstring(utf8ToWide(bodyUtf8)),
                winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                contentType));
        } else {
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
        }
        auto async = client.SendRequestAsync(msg);
        if (async.wait_for(std::chrono::seconds(timeoutSec))
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            async.Cancel();
            return std::string();
        }
        const auto resp = async.GetResults();
        if (statusOut != nullptr) {
            *statusOut = static_cast<int>(resp.StatusCode());
        }
        if (!resp.IsSuccessStatusCode()) {
            return std::string();
        }
        return winrt::to_string(resp.Content().ReadAsStringAsync().get());
    } catch (...) {
        return std::string();
    }
}

} // namespace ccgsl
