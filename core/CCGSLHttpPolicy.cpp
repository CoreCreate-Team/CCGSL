/*
 * CCGSL - CoreCreateGameServerLauncher
 * 请求归属 + 反缓存策略的实现(说明见 CCGSLHttpPolicy.h)。
 */
#include "pch.h"
#include "CCGSLHttpPolicy.h"

#include <atomic>
#include <chrono>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Http.Filters.h>

#include "CCGSLCommon.h" // utf8ToWide
#include "CCGSLLogger.h"

namespace ccgsl {
namespace httppolicy {

namespace {

// scheme/host 大小写不敏感(host 按 RFC 3986 就是大小写不敏感的);port 用 Uri
// 归一后的有效端口(http://host 与 http://host:80 相等)。
bool sameOriginParsed(const winrt::Windows::Foundation::Uri& a,
                      const winrt::Windows::Foundation::Uri& b)
{
    const auto ieq = [](const winrt::hstring& x, const winrt::hstring& y) {
        return _wcsicmp(x.c_str(), y.c_str()) == 0;
    };
    return ieq(a.SchemeName(), b.SchemeName()) && ieq(a.Host(), b.Host())
        && a.Port() == b.Port();
}

} // namespace

bool sameOrigin(const std::string& url, const std::string& baseUrl)
{
    if (url.empty() || baseUrl.empty()) {
        return false;
    }
    try {
        const winrt::Windows::Foundation::Uri u(utf8ToWide(url));
        const winrt::Windows::Foundation::Uri b(utf8ToWide(baseUrl));
        return sameOriginParsed(u, b);
    } catch (const winrt::hresult_error&) {
        return false; // 解析不出来 ⇒ 不认为是我家的
    } catch (...) {
        return false;
    }
}

winrt::Windows::Web::Http::HttpClient makeOurApiClient()
{
    try {
        winrt::Windows::Web::Http::Filters::HttpBaseProtocolFilter filter;
        filter.CacheControl().ReadBehavior(
            winrt::Windows::Web::Http::Filters::HttpCacheReadBehavior::NoCache);
        filter.CacheControl().WriteBehavior(
            winrt::Windows::Web::Http::Filters::HttpCacheWriteBehavior::NoCache);
        return winrt::Windows::Web::Http::HttpClient(filter);
    } catch (const winrt::hresult_error& e) {
        // 过滤器建不出来:退回默认客户端(上面还有 no-store/Pragma 与 _ts 兜底),
        // 但这是"机制级那一层"没了,值得留一条可排查的 WARN(只提示一次)。
        static std::atomic<bool> warned{ false };
        if (!warned.exchange(true)) {
            CCGSLLogger::instance().warning(
                "http: 反缓存协议过滤器创建失败,已退回默认客户端(仍有 no-store/_ts 兜底):"
                + winrt::to_string(e.message()));
        }
        return winrt::Windows::Web::Http::HttpClient();
    } catch (...) {
        return winrt::Windows::Web::Http::HttpClient();
    }
}

bool applyNoStoreHeaders(winrt::Windows::Web::Http::HttpRequestMessage msg,
                         std::string* failedName)
{
    // 两条都是**自定义请求头**(`Pragma` 连类型化属性都没有)⇒ 走请求头集合是对的。
    // 返回值逐个核对:附加失败**必须**让调用方知道(见头文件里的说明)。
    const wchar_t* kNames[2] = { L"Cache-Control", L"Pragma" };
    const wchar_t* kValues[2] = { L"no-store, no-cache", L"no-cache" };
    for (int i = 0; i < 2; ++i) {
        if (!msg.Headers().TryAppendWithoutValidation(kNames[i], kValues[i])) {
            if (failedName != nullptr) {
                *failedName = i == 0 ? "Cache-Control" : "Pragma";
            }
            return false;
        }
    }
    return true;
}

void appendCacheBuster(std::string& url)
{
    url += (url.find('?') == std::string::npos ? "?" : "&");
    url += "_ts=" + std::to_string(static_cast<long long>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count()));
}

} // namespace httppolicy
} // namespace ccgsl
