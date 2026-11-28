/*
 * CCGSL - CoreCreateGameServerLauncher
 * 带重试 + sha1 校验的文件下载的唯一实现。
 */
#pragma once

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <wincrypt.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>

namespace ccgsl {

// --- HTTP 超时/节流常量(单一来源)------------------------------------------
// 以前这些数字散在下载任务/分段/图标缓存/AI 等待/Forge 安装器里各写一遍,
// 调整时只能靠 grep 找齐(漏掉一处就是"某条路径偶发超时")。取值与原字面量
// 完全一致,只命名不改值。
// 响应头超时:SendRequestAsync 到返回响应头。
constexpr int kRequestTimeoutDefaultMs = 30000;
// 单次 256KB 读取超时。
constexpr int kReadTimeoutDefaultMs = 60000;
// 拿到响应头后打开输入流的超时(带 Range 的服务器会先回头再准备数据)。
constexpr int kStreamOpenTimeoutMs = 30000;
// 分段下载:探测请求/分段请求/单次读取的单步超时。
constexpr int kSegmentOpTimeoutSec = 8;
// 图标缓存单请求超时:挂死的请求不得占住工作线程(否则整队列卡住)。
constexpr int kIconRequestTimeoutSec = 10;
// AI 等待提示的步进(每 N 秒刷新一次"已等待…")。
constexpr int kAgentWaitTickSec = 5;

struct HttpFileSpec {
    std::string url;
    std::string target;      // 目标文件路径(父目录自动创建)
    std::string sha1;        // 可选:非空时下载后校验(失败重试)
    std::string displayName; // 进度日志显示名
    int retries = 3;
    std::chrono::milliseconds requestTimeout{ kRequestTimeoutDefaultMs }; // 响应头超时
    std::chrono::milliseconds readTimeout{ kReadTimeoutDefaultMs };    // 单次 256KB 读取超时
    // 慢启动检测:slowStartSeconds 秒内收到不足 slowStartBytes 字节判定过慢。
    // 两个值任一 <=0 表示关闭检测。
    int slowStartSeconds = 0;
    int64_t slowStartBytes = 0;
    std::function<bool()> cancel;                      // 返回 true 取消(取消不重试)
    std::function<void(int64_t, int64_t)> progress;    // received, total(total<0 未知)
    std::function<void(const std::string&)> log;       // 可选:节流进度/重试日志
};

inline std::string sha1Hex(const std::string& data)
{
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        return std::string();
    }
    if (!CryptCreateHash(prov, CALG_SHA1, 0, 0, &hash)) {
        CryptReleaseContext(prov, 0);
        return std::string();
    }
    if (!CryptHashData(hash, reinterpret_cast<const BYTE*>(data.data()),
                       static_cast<DWORD>(data.size()), 0)) {
        CryptDestroyHash(hash);
        CryptReleaseContext(prov, 0);
        return std::string();
    }
    DWORD len = 0;
    DWORD sizeLen = sizeof(len);
    CryptGetHashParam(hash, HP_HASHVAL, nullptr, &len, 0);
    std::vector<BYTE> buf(len);
    std::string hex;
    if (CryptGetHashParam(hash, HP_HASHVAL, buf.data(), &len, 0)) {
        static const char* kHex = "0123456789abcdef";
        hex.reserve(len * 2);
        for (DWORD i = 0; i < len; ++i) {
            hex.push_back(kHex[buf[i] >> 4]);
            hex.push_back(kHex[buf[i] & 0xF]);
        }
    }
    CryptDestroyHash(hash);
    CryptReleaseContext(prov, 0);
    (void)sizeLen;
    return hex;
}

// 库文件校验和:整文件读取复用 readFileEx(与 readFile 同源)。
// 打开失败必须原样返回空串,不得退化成 sha1Hex("")=da39a3ee…(那是
// "文件存在且为空"的摘要,会让"读不到"看起来像"校验失败"以外的东西)。
inline std::string fileSha1(const std::string& path)
{
    std::string data;
    if (!readFileEx(path, data)) {
        return std::string();
    }
    return sha1Hex(data);
}

// 单次下载尝试的结果。**故意**用具名聚合而不是 `bool` + 出参:
// nlohmann::json 之类有隐式转换的类型一旦被 `return` 进 bool 函数,编译器不拦
// (F-209 就是这么在运行期炸的)。失败原因是被命名的成员 `error`,
// 调用方只能显式取 `.ok` / `.error`。
struct HttpDownloadOnceResult {
    bool ok = false;
    std::string error;
};

// FILE* 的守卫(F-232):
// 回调(progress / log)是在 `FILE* file` **还开着**的时候被调用的,而 catch
// 在 try 外面 —— 回调一抛异常,原来那条 `file_close(file)` 永远不会执行:
//   ① 句柄泄漏;
//   ② 上层 removeTarget() 的 std::filesystem::remove 在 Windows 上删不掉
//      还开着的句柄,而且 error_code 被忽略 ⇒ 半成品残留,与
//      「失败时已删除半成品目标文件」的契约不符(实测 exists=1)。
// 守卫让**任何**出口(正常返回 / 回调抛异常 / 以后的提前 return)都关句柄;
// 正常路径上仍按原来的位置显式 close(),语义与关闭时机都不变。
class HttpFileHandle {
public:
    HttpFileHandle() = default;
    explicit HttpFileHandle(FILE* f) : m_f(f) {}
    HttpFileHandle(const HttpFileHandle&) = delete;
    HttpFileHandle& operator=(const HttpFileHandle&) = delete;
    ~HttpFileHandle() { file_close(m_f); }
    void close() { file_close(m_f); }
    FILE* get() const { return m_f; }
private:
    FILE* m_f = nullptr;
};

// 单次下载尝试:请求 → 响应头 → 打开流 → 落盘。
// 重试 / 校验和 / 删除半成品 / 取消判定**都在调用方**(httpDownloadFile),
// 本函数只回填"这一次成没成、失败原因是什么"。
// urlBasename 原本与 fail/removeTarget/note 一起定义在 httpDownloadFile 里;
// 它只被这次尝试的日志那行用到、且不捕获任何东西 ⇒ 跟着搬进来,**不当参数传**
// (把一个无捕获的纯函数参数化,只会凭空多一处生命周期问题)。
//
// F-232:本函数**不向调用方抛异常**(返回类型就是结果对象)。C++/WinRT 的
// winrt::hresult_error **不是** std::exception 的派生类 —— 实测
// `httpDownloadFile(url="::::")` 会把它原样抛出去,一路没人接就
// std::terminate ⇒ abort ⇒ 进程 0xC0000409 终止(既不是返回 false,
// 也不是被 catch 接住)。所以三种异常都必须在这里落地成 r.error。
inline HttpDownloadOnceResult httpDownloadOnce(const HttpFileSpec& spec)
{
    const auto urlBasename = [](const std::string& u) {
        std::string p = u;
        const size_t q = p.find('?');
        if (q != std::string::npos) {
            p = p.substr(0, q);
        }
        const size_t s = p.find_last_of('/');
        return s == std::string::npos ? p : p.substr(s + 1);
    };

    HttpDownloadOnceResult r;
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);
        // 必须用 ResponseHeadersRead:默认完成语义会等整个响应体
        // 下载完才返回,大文件必然触发超时。
        winrt::Windows::Web::Http::HttpRequestMessage msg;
        msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
        msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(spec.url)));
        auto async = client.SendRequestAsync(
            msg, winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead);
        if (async.wait_for(spec.requestTimeout)
            != winrt::Windows::Foundation::AsyncStatus::Completed) {
            async.Cancel();
            r.error = "请求超时";
        } else {
            const auto response = async.GetResults();
            if (!response.IsSuccessStatusCode()) {
                r.error = "HTTP " + std::to_string(static_cast<int>(response.StatusCode()));
            } else {
                // 宽路径直开(不能用 std::ofstream:MSVC 会把宽路径按 ANSI
                // 代码页转窄,路径含 emoji 等字符时抛 "No mapping for the
                // Unicode character exists in the target multi-byte code page")。
                FILE* file = nullptr;
                errno_t foErr = _wfopen_s(&file, utf8ToWide(spec.target).c_str(), L"wb");
                if (foErr != 0 || file == nullptr) {
                    r.error = "无法写入文件: " + spec.target;
                } else {
                    // F-232:回调抛异常也必须关句柄(见 HttpFileHandle 注释)。
                    HttpFileHandle handle(file);
                    auto streamAsync = response.Content().ReadAsInputStreamAsync();
                    if (streamAsync.wait_for(std::chrono::milliseconds(kStreamOpenTimeoutMs))
                        != winrt::Windows::Foundation::AsyncStatus::Completed) {
                        streamAsync.Cancel();
                        r.error = "读取超时";
                    } else {
                        const auto stream = streamAsync.GetResults();
                        int64_t total = -1;
                        if (const auto len = response.Content().Headers().ContentLength()) {
                            total = len.Value();
                        }
                        int64_t received = 0;
                        int64_t lastReport = 0;
                        const auto streamStart = std::chrono::steady_clock::now();
                        auto lastProgress = std::chrono::steady_clock::now();
                        winrt::Windows::Storage::Streams::Buffer buffer(256 * 1024);
                        winrt::Windows::Foundation::IAsyncOperationWithProgress<
                            winrt::Windows::Storage::Streams::IBuffer, uint32_t> read{ nullptr };
                        bool readTimeout = false;
                        bool slow = false;
                        for (;;) {
                            if (spec.cancel && spec.cancel()) {
                                if (read) {
                                    read.Cancel();
                                }
                                r.error = "用户取消";
                                break;
                            }
                            // 慢启动检测(按调用方配置)。
                            if (spec.slowStartSeconds > 0 && spec.slowStartBytes > 0
                                && received < spec.slowStartBytes
                                && std::chrono::steady_clock::now() - streamStart
                                       > std::chrono::seconds(spec.slowStartSeconds)) {
                                slow = true;
                                if (read) {
                                    read.Cancel();
                                }
                                break;
                            }
                            read = stream.ReadAsync(
                                buffer, buffer.Capacity(),
                                winrt::Windows::Storage::Streams::InputStreamOptions::None);
                            if (read.wait_for(spec.readTimeout)
                                != winrt::Windows::Foundation::AsyncStatus::Completed) {
                                read.Cancel();
                                readTimeout = true;
                                break;
                            }
                            const auto buf = read.GetResults();
                            read = nullptr;
                            if (buf.Length() == 0) {
                                break;
                            }
                            file_write(file, reinterpret_cast<const char*>(buf.data()), buf.Length());
                            received += buf.Length();
                            // 进度回报节流(~100ms 一次),避免密集刷 UI。
                            if (spec.progress
                                && (std::chrono::steady_clock::now() - lastProgress
                                        >= std::chrono::milliseconds(100)
                                    || (total > 0 && received == total))) {
                                lastProgress = std::chrono::steady_clock::now();
                                spec.progress(received, total);
                            }
                            if (spec.log && received - lastReport >= 10 * 1024 * 1024) {
                                lastReport = received;
                                spec.log("下载 " + urlBasename(spec.url) + ": "
                                         + std::to_string(received / 1048576) + " MB"
                                         + (total > 0
                                                ? " / " + std::to_string(total / 1048576) + " MB"
                                                : ""));
                            }
                        }
                        file_close(file);
                        file = nullptr;
                        handle.close(); // 与上一行同一位置显式关(F-232 守卫只在异常路径兜底)
                        const bool cancelled = spec.cancel && spec.cancel();
                        r.ok = !readTimeout && !slow && !cancelled;
                        if (readTimeout) {
                            r.error = "下载超时";
                        } else if (slow) {
                            r.error = "下载速度过慢";
                        } else if (cancelled) {
                            r.error = "用户取消";
                        } else if (spec.progress) {
                            spec.progress(received, total);
                        }
                    }
                }
            }
        }
    } catch (const winrt::hresult_error& e) {
        // F-232:C++/WinRT 的 hresult_error **不是** std::exception 的派生类,
        // 所以下面那条 catch(const std::exception&) 接不住它 —— 实测非法 URL
        // ("::::")会让整个进程 fail-fast(0xC0000409)。这里必须单独接。
        r.error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        r.error = e.what();
    } catch (...) {
        // 结果类型就是"成没成 + 原因",任何未知异常都不该掀掉调用方进程。
        r.error = "未知异常";
    }
    return r;
}

// 阻塞下载(在调用方的工作线程上运行)。成功返回 true;
// 失败时 err 给出原因,并已删除半成品目标文件。
inline bool httpDownloadFile(const HttpFileSpec& spec, std::string* err)
{
    const auto fail = [err](const std::string& m) {
        if (err) {
            *err = m;
        }
    };
    const auto removeTarget = [&spec]() {
        std::error_code e2;
        std::filesystem::remove(std::filesystem::path(utf8ToWide(spec.target)), e2);
    };
    const auto note = [&spec](const std::string& line) {
        if (spec.log) {
            spec.log(line);
        }
    };

    for (int attempt = 0; attempt < spec.retries; ++attempt) {
        if (spec.cancel && spec.cancel()) {
            fail("用户取消");
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(utf8ToWide(spec.target)).parent_path(), ec);

        // F-157:单次尝试已抽成 httpDownloadOnce(见本文件上方)。
        // ok / eMsg 仍用原名,只是变成"这一次尝试的结果字段的别名" ——
        // 下面"重试 / 校验和 / 清理"整段因此**逐字节未动**。
        const HttpDownloadOnceResult once = httpDownloadOnce(spec);
        const bool ok = once.ok;
        const std::string& eMsg = once.error;

        if (!ok) {
            fail(eMsg);
            removeTarget();
            if (spec.cancel && spec.cancel()) {
                return false; // 取消不重试
            }
            if (attempt < spec.retries - 1) {
                note(std::string("下载失败(第 ") + std::to_string(attempt + 1) + "/"
                     + std::to_string(spec.retries) + " 次): " + eMsg + ";2 秒后重试…");
                std::this_thread::sleep_for(std::chrono::seconds(2));
                continue;
            }
            return false;
        }
        if (!spec.sha1.empty() && fileSha1(spec.target) != spec.sha1) {
            fail("校验和不匹配");
            removeTarget();
            if (attempt < spec.retries - 1) {
                note("校验和不匹配,2 秒后重试…");
                std::this_thread::sleep_for(std::chrono::seconds(2));
                continue;
            }
            return false;
        }
        return true;
    }
    return false;
}

} // namespace ccgsl
