#include "pch.h"
#include "CCGSLDownloadTask.h"

#include "CCGSLCommon.h"
#include "CCGSLHttpDownload.h" // 超时常量(单一来源)
#include "CCGSLLogger.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <utility>

namespace ccgsl {

namespace {
// 分段阈值(具名,别处不再写裸 1024*1024):
//   kSegmentMinTotalBytes —— 小于它一律单段(分段收益不抵探测/合并开销,
//     而且小文件多段反而更慢);
//   kMinSegmentBytes —— 每段最少这么多字节,避免文件被切得过碎。
constexpr int64_t kSegmentMinTotalBytes = 4 * 1024 * 1024;
constexpr int64_t kMinSegmentBytes = 1024 * 1024;
} // namespace

// 镜像暂停状态到本地原子变量(供各分段线程读取)。
std::thread CCGSLDownloadTask::startPauseMirror(std::atomic<bool>& paused)
{
    return std::thread([this, &paused]() {
        while (m_active) {
            paused = m_paused.load();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
}

void CCGSLDownloadTask::deactivateAndJoinPauseMirror(std::thread& pauseMirror)
{
    m_active = false;
    pauseMirror.join();
}

void CCGSLDownloadTask::finishDownload(bool ok, const std::string& message)
{
    if (m_finishedCb) {
        m_finishedCb(ok, message);
    }
}

// 单次探针替代 HEAD+Range 两次往返:
//   Range bytes=0-0 → 206 = 支持分段,Content-Range 带总长;
//                    200 = 服务器忽略 Range,Content-Length 给总长。
std::pair<int64_t, bool> CCGSLDownloadTask::probeServer(const std::string& url)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    winrt::Windows::Web::Http::HttpClient client;
    client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);
    int64_t total = -1;
    bool ranged = false;
    winrt::Windows::Web::Http::HttpRequestMessage probe;
    probe.Method(winrt::Windows::Web::Http::HttpMethod::Get());
    probe.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(url)));
    probe.Headers().Append(L"Range", L"bytes=0-0");
    try {
        const auto op = client.SendRequestAsync(probe);
        // 探测请求带超时:挂死的连接不得阻塞取消路径。
        if (!m_cancelled
            && op.wait_for(std::chrono::seconds(kSegmentOpTimeoutSec))
                   == winrt::Windows::Foundation::AsyncStatus::Completed) {
            const auto response = op.GetResults();
            if (response.StatusCode() == winrt::Windows::Web::Http::HttpStatusCode::PartialContent) {
                ranged = true;
                if (const auto cr = response.Content().Headers().ContentRange()) {
                    if (const auto len = cr.Length()) {
                        total = static_cast<int64_t>(len.Value());
                    }
                }
            } else if (response.IsSuccessStatusCode()) {
                if (const auto len = response.Content().Headers().ContentLength()) {
                    total = static_cast<int64_t>(len.Value());
                }
            }
        } else if (op.Status() == winrt::Windows::Foundation::AsyncStatus::Started) {
            try { op.Cancel(); } catch (...) {}
        }
    } catch (...) {
    }
    return { total, ranged };
}

// 按探测结果分派下载:未知大小单段 / 已知大小单段 / 多段并行。
void CCGSLDownloadTask::runSegments(const std::string& url, const std::string& destPath,
                                    int segments, int64_t total, bool ranged,
                                    std::atomic<bool>& paused)
{
    if (total <= 0) {
        // Unknown size: single segment, no ranges.
        m_total = -1;
        runSingleSegment(url, destPath, 0, -1, paused);
        return;
    }
    m_total = total;
    m_metaTotal = total;
    if (!ranged || total < kSegmentMinTotalBytes) {
        runSingleSegment(url, destPath, 0, total - 1, paused);
        return;
    }
    // Multi-segment parallel download. 每段至少 kMinSegmentBytes,避免小文件被切得过碎。
    m_segments.clear();
    segments = (std::min)(segments, (std::max)(1, static_cast<int>(total / kMinSegmentBytes)));
    const int64_t chunk = total / segments;
    for (int i = 0; i < segments; ++i) {
        auto seg = std::make_shared<Segment>();
        seg->start = i * chunk;
        seg->end = (i == segments - 1) ? total - 1 : (i + 1) * chunk - 1;
        m_segments.push_back(seg);
    }
    loadMeta(destPath, segments);
    std::vector<std::thread> threads;
    for (int i = 0; i < segments; ++i) {
        threads.emplace_back([this, i, url, destPath, &paused]() {
            runSegment({ url, destPath + ".part" + std::to_string(i), i,
                         m_segments[i]->start, m_segments[i]->end, m_cancelled, paused,
                         m_segments[i].get() });
        });
    }
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
}

void CCGSLDownloadTask::runSingleSegment(const std::string& url, const std::string& destPath,
                                         int64_t start, int64_t end, std::atomic<bool>& paused)
{
    m_segments.clear();
    auto seg = std::make_shared<Segment>();
    seg->start = start;
    seg->end = end;
    m_segments.push_back(seg);
    loadMeta(destPath, 1);
    runSegment({ url, destPath + ".part0", 0, start, end, m_cancelled, paused, seg.get() });
}

void CCGSLDownloadTask::cleanupParts(const std::string& destPath)
{
    for (size_t i = 0; i < m_segments.size(); ++i) {
        std::error_code ec;
        std::filesystem::remove(
            std::filesystem::path(utf8ToWide(destPath + ".part" + std::to_string(i))), ec);
    }
    removeMeta();
}

// 「能否换回退源再试一次」的唯一判据(单一来源):
//   - 已经换过一次就不再换(两个源都坏时不能来回反弹);
//   - 没有回退地址不换;
//   - 用户已取消不换(取消优先于换源)。
// handleSegmentFailure 与 handleExceptionRetry 原本各写一遍,且条件互为
// 取反(De Morgan 对偶)—— 改一处漏另一处就会出现"分段失败会换源、抛异常
// 却不换源"这类不对称行为。
bool CCGSLDownloadTask::canRetryFallback(const RetrySpec& retry) const
{
    return !retry.retried && !retry.fallbackUrl.empty() && !m_cancelled;
}

// 主源失败 → 自动换回退源重试一次(官方源 ↔ 加速镜像)。
// 用户已取消则不再重试(取消优先于换源)。返回 true 表示已重试。
bool CCGSLDownloadTask::handleSegmentFailure(const RetrySpec& retry)
{
    if (!canRetryFallback(retry)) {
        return false;
    }
    CCGSL_LOG_INFO("主源下载失败,切换回退源重试: " + retry.fallbackUrl);
    m_segmentFailed = false;
    m_total = -1;
    m_received = 0;
    m_active = true;
    workerMain(retry.fallbackUrl, retry.destPath, retry.segments, std::string(), true);
    return true;
}

// 异常也尝试换源一次(网络层错误/被镜像拦截等);已取消则不换源。
void CCGSLDownloadTask::handleExceptionRetry(const RetrySpec& retry, const std::string& message,
                                             std::thread& pauseMirror)
{
    if (canRetryFallback(retry)) {
        deactivateAndJoinPauseMirror(pauseMirror);
        m_segmentFailed = false;
        m_active = true;
        workerMain(retry.fallbackUrl, retry.destPath, retry.segments, std::string(), true);
        return;
    }
    deactivateAndJoinPauseMirror(pauseMirror);
    finishDownload(false, message);
}

// 合并分段(单段时直接改名)。
void CCGSLDownloadTask::mergeParts(const std::string& destPath)
{
    if (m_segments.size() == 1) {
        std::error_code ec;
        std::filesystem::rename(std::filesystem::path(utf8ToWide(destPath + ".part0")),
                                std::filesystem::path(utf8ToWide(destPath)), ec);
        return;
    }
    // 宽路径直开:std::ofstream 的窄转换在路径含 emoji 等字符时会失败。
    FILE* out = nullptr;
    if (_wfopen_s(&out, utf8ToWide(destPath).c_str(), L"wb") != 0 || out == nullptr) {
        return;
    }
    for (size_t i = 0; i < m_segments.size(); ++i) {
        FILE* in = nullptr;
        if (_wfopen_s(&in, utf8ToWide(destPath + ".part" + std::to_string(i)).c_str(), L"rb") == 0
            && in != nullptr) {
            char buf[256 * 1024];
            size_t n = 0;
            while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
                fwrite(buf, 1, n, out);
            }
            fclose(in);
        }
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(utf8ToWide(destPath + ".part" + std::to_string(i))), ec);
    }
    fflush(out);
    fclose(out);
}

// 完整性校验:被静默截断的传输(连接中断)绝不能当作成功下载,
// 0 字节/部分核心导入后开服会直接崩溃。
bool CCGSLDownloadTask::verifyCompleteness(const std::string& destPath)
{
    std::error_code ec;
    const int64_t finalSize = static_cast<int64_t>(
        std::filesystem::file_size(std::filesystem::path(utf8ToWide(destPath)), ec));
    if (ec || finalSize <= 0 || (m_metaTotal > 0 && finalSize != m_metaTotal)) {
        std::filesystem::remove(std::filesystem::path(utf8ToWide(destPath)), ec);
        removeMeta();
        finishDownload(false, "下载不完整（文件大小校验失败），请重试");
        return false;
    }
    return true;
}

} // namespace ccgsl
