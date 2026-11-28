#include "pch.h"
#include "CCGSLDownloadTask.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h" // kSegmentOpTimeoutSec 等超时常量(单一来源)
#include "CCGSLLogger.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace ccgsl {

using json = nlohmann::json;

namespace {

// .part 文件写入句柄:必须跟着作用域关闭。
// runSegment 有三条"中途 return"(单步超时 / HTTP 非 2xx / 服务器忽略 Range)
// 外加异常路径 —— 漏关一处,那个 .part 文件就一直被占用:
//   cleanupParts() 删不掉它,回退到备源重试时也**打不开同一个 .partN**
//   (实测:第二次以 "ab" 打开 errno=13,于是备源明明可用也照样失败)。
struct PartFile {
    FILE* f = nullptr;
    ~PartFile() { file_close(f); }
    bool open(const std::string& path)
    {
        return _wfopen_s(&f, utf8ToWide(path).c_str(), L"ab") == 0 && f != nullptr;
    }
};

} // namespace

CCGSLDownloadTask& CCGSLDownloadTask::instance()
{
    static CCGSLDownloadTask task;
    return task;
}

bool CCGSLDownloadTask::start(const std::string& url, const std::string& destPath, int segments,
                              const std::string& fallbackUrl)
{
    cancel();
    if (url.empty() || destPath.empty()) {
        return false;
    }
    if (segments <= 0) {
        // segments = cfg.downloadThreads (default 16).
        segments = CCGSLConfigManager::instance().intValue("Download", "downloadThreads", 16);
        if (segments <= 0) {
            segments = 16;
        }
    }
    m_cancelled = false;
    m_active = true;
    m_paused = false;
    m_total = -1;
    m_received = 0;
    m_segmentFailed = false;
    m_worker = std::thread([this, url, destPath, segments, fallbackUrl]() {
        try {
            workerMain(url, destPath, segments, fallbackUrl, false);
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("下载线程异常: " + std::string(e.what()));
            m_active = false;
            if (m_finishedCb) {
                m_finishedCb(false, e.what());
            }
        } catch (...) {
            CCGSL_LOG_ERROR("下载线程未知异常");
            m_active = false;
            if (m_finishedCb) {
                m_finishedCb(false, "unknown");
            }
        }
    });
    return true;
}

void CCGSLDownloadTask::pause()
{
    m_paused = true;
}

void CCGSLDownloadTask::resume()
{
    m_paused = false;
}

void CCGSLDownloadTask::cancel()
{
    if (!m_active && !m_worker.joinable()) {
        return;
    }
    // 分段循环实时检查 m_cancelled,设置后各分段在下一个 256KB 块边界
    // 立即退出,join 只需等待毫秒级的收尾(清理 .part 临时文件 + 回调)。
    m_cancelled = true;
    m_active = false; // signals the worker to abort
    if (m_worker.joinable()) {
        m_worker.join();
    }
}

double CCGSLDownloadTask::progress() const
{
    const int64_t total = m_total.load();
    if (total <= 0) {
        return 0.0;
    }
    return static_cast<double>(m_received.load()) / static_cast<double>(total);
}

void CCGSLDownloadTask::emitProgress(int64_t received, int64_t total)
{
    m_received = received;
    m_total = total;
    if (m_progressCb) {
        m_progressCb(received, total);
    }
}

void CCGSLDownloadTask::saveMeta() const
{
    if (m_metaPath.empty()) {
        return;
    }
    json meta;
    meta["url"] = m_metaUrl;
    meta["total"] = m_metaTotal;
    json done = json::array();
    for (const auto& s : m_segments) {
        done.push_back(s->done.load());
    }
    meta["done"] = done;
    writeFile(m_metaPath, meta.dump());
}

void CCGSLDownloadTask::loadMeta(const std::string& destPath, int segments)
{
    m_metaPath = destPath + ".dlmeta";
    const std::string content = readFile(m_metaPath);
    if (content.empty()) {
        return;
    }
    try {
        const json meta = json::parse(content);
        if (!meta.is_object() || !meta.contains("done") || !meta["done"].is_array()) {
            return;
        }
        const std::string url = meta.value("url", "");
        if (!url.empty() && url != m_metaUrl) {
            // Different source: stale metadata must not be reused.
            removeMeta();
            return;
        }
        const int64_t metaTotal = meta.value("total", -1);
        if (metaTotal > 0 && metaTotal != m_metaTotal) {
            removeMeta();
            return;
        }
        const auto& done = meta["done"];
        if (static_cast<int>(done.size()) != static_cast<int>(m_segments.size())) {
            removeMeta();
            return;
        }
        for (size_t i = 0; i < m_segments.size(); ++i) {
            if (done[i].is_number_integer()) {
                const int64_t segLen = m_segments[i]->end < 0
                                           ? INT64_MAX
                                           : m_segments[i]->end - m_segments[i]->start + 1;
                const int64_t d = (std::min)(done[i].get<int64_t>(), segLen);
                if (d > 0) {
                    m_segments[i]->done = d;
                    CCGSL_LOG_INFO("下载续传: 分段 " + std::to_string(i) + " 已恢复 "
                                   + std::to_string(d) + " 字节");
                }
            }
        }
    } catch (...) {
    }
}

void CCGSLDownloadTask::removeMeta() const
{
    if (m_metaPath.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(utf8ToWide(m_metaPath)), ec);
}

void CCGSLDownloadTask::runSegment(const SegmentRequest& req)
{
    const std::string& url = req.url;
    const std::string& partPath = req.partPath;
    const int64_t start = req.start;
    const int64_t end = req.end;
    std::atomic<bool>& cancelled = req.cancelled;
    std::atomic<bool>& paused = req.paused;
    Segment* seg = req.seg;
    try {
        winrt::Windows::Web::Http::HttpClient client;
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);

        // 宽路径直开(路径含 emoji 等字符时窄路径按 ANSI 代码页会写错文件)。
        PartFile out;
        if (!out.open(partPath)) {
            CCGSL_LOG_ERROR("下载分段写入失败: " + partPath);
            m_segmentFailed = true;
            return;
        }
        int64_t current = start + seg->done.load();
        // 元数据落盘节流:最多每秒一次(避免每 256KB 都写盘)。
        auto lastMetaSave = std::chrono::steady_clock::now();

        while (!cancelled && (end < 0 || current <= end)) {
            if (paused) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            winrt::Windows::Web::Http::HttpRequestMessage msg;
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Get());
            msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(url)));
            const std::wstring range = L"bytes=" + std::to_wstring(current) + L"-"
                                       + (end < 0 ? L"" : std::to_wstring(end));
            msg.Headers().Append(L"Range", range);

            const auto op = client.SendRequestAsync(msg);
            if (m_cancelled) {
                break;
            }
            // 请求带超时:取消/网络挂死不得无限阻塞本分段。
            if (op.wait_for(std::chrono::seconds(kSegmentOpTimeoutSec))
                != winrt::Windows::Foundation::AsyncStatus::Completed) {
                try { op.Cancel(); } catch (...) {}
                if (m_cancelled) {
                    break;
                }
                m_segmentFailed = true; // hard failure: the whole download must fail
                return;
            }
            const auto response = op.GetResults();
            if (response.StatusCode() != winrt::Windows::Web::Http::HttpStatusCode::PartialContent
                && response.StatusCode() != winrt::Windows::Web::Http::HttpStatusCode::Ok) {
                CCGSL_LOG_ERROR("下载分段 HTTP 错误: " + std::to_string(static_cast<int>(response.StatusCode())));
                m_segmentFailed = true; // hard failure: the whole download must fail
                return;
            }
            // A 200 at a non-zero offset means the server ignored Range and is
            // sending the whole file: writing it at the segment offset would
            // corrupt the output, so abort this segment.
            if (response.StatusCode() == winrt::Windows::Web::Http::HttpStatusCode::Ok && current > 0) {
                CCGSL_LOG_ERROR("服务器忽略了 Range 请求，分段下载中止");
                m_segmentFailed = true;
                return;
            }
            const auto streamOp = response.Content().ReadAsInputStreamAsync();
            if (m_cancelled) {
                break;
            }
            if (streamOp.wait_for(std::chrono::seconds(kSegmentOpTimeoutSec))
                != winrt::Windows::Foundation::AsyncStatus::Completed) {
                try { streamOp.Cancel(); } catch (...) {}
                break;
            }
            auto stream = streamOp.GetResults();
            winrt::Windows::Storage::Streams::Buffer buffer(256 * 1024);
            for (;;) {
                if (m_cancelled) {
                    break;
                }
                while (m_paused && !m_cancelled) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                if (m_cancelled) {
                    break;
                }
                const auto rop = stream.ReadAsync(buffer, buffer.Capacity(),
                                                  winrt::Windows::Storage::Streams::InputStreamOptions::None);
                // 读取带超时:取消后阻塞读也必须尽快返回。
                if (m_cancelled) {
                    break;
                }
                if (rop.wait_for(std::chrono::seconds(kSegmentOpTimeoutSec))
                    != winrt::Windows::Foundation::AsyncStatus::Completed) {
                    try { rop.Cancel(); } catch (...) {}
                    break;
                }
                const auto read = rop.GetResults();
                if (read.Length() == 0) {
                    break;
                }
                file_write(out.f, reinterpret_cast<const char*>(read.data()), read.Length());
                current += read.Length();
                seg->done += read.Length();
                const auto nowSave = std::chrono::steady_clock::now();
                if (nowSave - lastMetaSave > std::chrono::seconds(1)) {
                    lastMetaSave = nowSave;
                    saveMeta(); // crash-safe resume metadata
                }
                // 进度必须走 emitProgress:m_received 是 UI(下载页/模组安装
                // 弹窗)读进度与速度的唯一来源;只调回调不回写会让已知大小的
                // 下载恒显示 0%(进度条 0%、已下载 0、速度 0)。
                int64_t received = 0;
                for (const auto& s : m_segments) {
                    received += s->done.load();
                }
                emitProgress(received, m_total.load());
            }
            break; // single pass per segment
        }
        // 句柄由 PartFile 析构关闭(正常/中途 return/异常三条路都覆盖)。
    } catch (const winrt::hresult_error& e) {
        CCGSL_LOG_ERROR("下载分段失败 (hr=0x"
                        + ccgsl::hresultHex(static_cast<unsigned>(e.code())) + "): "
                        + winrt::to_string(e.message()));
        m_segmentFailed = true;
    } catch (const std::exception& e) {
        CCGSL_LOG_ERROR(std::string("下载分段失败: ") + e.what());
        m_segmentFailed = true;
    } catch (...) {
        CCGSL_LOG_ERROR("下载分段失败: 未知异常");
        m_segmentFailed = true;
    }
}

void CCGSLDownloadTask::workerMain(std::string url, std::string destPath, int segments,
                                   std::string fallbackUrl, bool retried)
{
    std::atomic<bool> paused{ false };
    m_metaUrl = url;
    m_metaTotal = -1;
    const RetrySpec retry{ destPath, segments, fallbackUrl, retried };
    std::thread pauseMirror = startPauseMirror(paused);

    try {
        const auto [total, ranged] = probeServer(url);
        if (m_cancelled) {
            // 探测期间被取消:尚未创建任何 .part 文件,直接收尾。
            deactivateAndJoinPauseMirror(pauseMirror);
            finishDownload(false, kDownloadCancelledError);
            return;
        }
        runSegments(url, destPath, segments, total, ranged, paused);
        // Release the pause mirror BEFORE joining: it only exits once
        // m_active is false (the normal completion path would otherwise
        // deadlock here forever — "stuck at 100%").
        const bool wasActive = m_active.load();
        deactivateAndJoinPauseMirror(pauseMirror);
        if (!wasActive) {
            cleanupParts(destPath);
            // 取消(cancel() 把 m_active 置假)—— 与上面探测期取消同一协议值。
            finishDownload(false, kDownloadCancelledError);
            return;
        }
        if (m_segmentFailed.load()) {
            cleanupParts(destPath);
            if (!handleSegmentFailure(retry)) {
                finishDownload(false, "下载失败：服务器返回错误或连接中断，请重试或更换下载源");
            }
            return;
        }
        mergeParts(destPath);
        if (!verifyCompleteness(destPath)) return;
        removeMeta();
        finishDownload(true, "");
    } catch (const std::exception& e) {
        handleExceptionRetry(retry, e.what(), pauseMirror);
    }
    m_active = false;
}


} // namespace ccgsl
