/*
 * CCGSL - CoreCreateGameServerLauncher
 * Segmented parallel file downloader.
 */
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ccgsl {

// F-452:finishDownload(ok=false, message) 里表示"**用户取消**"的那一条文案。
// 它是下载任务与消费方之间的协议值,**必须逐字保持 "cancelled"**(英式拼写:
// 历史上回调发的是 "cancelled",而队列状态落库的是 "canceled"(美式),两套
// 拼写同时存在过 —— 改前 DownloadPage.xaml.cpp 就在同一个函数里既比较
// "cancelled" 又写 "canceled")。现在两套拼写各自只留一个来源:
//   * 回调文案 = 本常量(生产者 core/CCGSLDownloadTask.cpp);
//   * 取消态对外键 = ui/Pages/DownloadState.h 的 DownloadState::Canceled。
// 消费方一律比较本常量,不要再写裸字面量。
inline constexpr const char* kDownloadCancelledError = "cancelled";

class CCGSLDownloadTask
{
public:
    static CCGSLDownloadTask& instance();

    // Starts a download (cancels any active one first). Returns false on invalid args.
    // segments <= 0 reads Download.downloadThreads from the config.
    // Progress survives process restarts via <dest>.dlmeta.
    // fallbackUrl: 主源失败时自动换源重试一次(如官方源 → 加速镜像)。
    bool start(const std::string& url, const std::string& destPath, int segments = 0,
               const std::string& fallbackUrl = std::string());

    void pause();
    void resume();
    void cancel();
    bool isDownloading() const { return m_active; }
    double progress() const; // 0..1 (only when total is known)
    int64_t receivedBytes() const { return m_received.load(); }
    int64_t totalBytes() const { return m_total.load(); }

    using ProgressCallback = std::function<void(int64_t received, int64_t total)>;
    using FinishedCallback = std::function<void(bool ok, const std::string& error)>;
    void setProgressCallback(ProgressCallback cb) { m_progressCb = std::move(cb); }
    void setFinishedCallback(FinishedCallback cb) { m_finishedCb = std::move(cb); }
    // 其他下载方(模组/插件页)保存/还原回调用。
    ProgressCallback progressCallback() const { return m_progressCb; }
    FinishedCallback finishedCallback() const { return m_finishedCb; }

private:
    CCGSLDownloadTask() = default;

    struct Segment {
        int64_t start = 0;
        int64_t end = 0;      // inclusive; -1 = to EOF
        std::atomic<int64_t> done{ 0 };
    };

    struct SegmentRequest {
        std::string url;
        std::string partPath;
        int index = 0;
        int64_t start = 0;
        int64_t end = -1;
        std::atomic<bool>& cancelled;
        std::atomic<bool>& paused;
        Segment* seg = nullptr;
    };

    void workerMain(std::string url, std::string destPath, int segments,
                    std::string fallbackUrl, bool retried);
    void runSegment(const SegmentRequest& req);
    void emitProgress(int64_t received, int64_t total);
    // Persist / load / remove the resume metadata (<dest>.dlmeta).
    void saveMeta() const;
    void loadMeta(const std::string& destPath, int segments);
    void removeMeta() const;

    // workerMain 阶段拆分(探测/分派/合并/校验/收尾)
    // 回退源重试上下文(主源失败或异常时换源重试一次)。
    struct RetrySpec {
        std::string destPath;
        int segments = 0;
        std::string fallbackUrl;
        bool retried = false;
    };
    std::pair<int64_t, bool> probeServer(const std::string& url);
    void runSegments(const std::string& url, const std::string& destPath, int segments,
                     int64_t total, bool ranged, std::atomic<bool>& paused);
    void runSingleSegment(const std::string& url, const std::string& destPath, int64_t start,
                          int64_t end, std::atomic<bool>& paused);
    std::thread startPauseMirror(std::atomic<bool>& paused);
    // F-115:名字必须带上"顺手把 m_active 置假"这个副作用 —— 调用点写反顺序会
    // 复现"永久卡在 100%"的死锁(见 .cpp 里 Release the pause mirror 那段注释),
    // 所以不叫 stopPauseMirror。
    void deactivateAndJoinPauseMirror(std::thread& pauseMirror);
    void cleanupParts(const std::string& destPath);
    // 「能否换回退源再试一次」的唯一判据(两个回退入口共用,见 .cpp)。
    bool canRetryFallback(const RetrySpec& retry) const;
    bool handleSegmentFailure(const RetrySpec& retry);
    void handleExceptionRetry(const RetrySpec& retry, const std::string& message,
                              std::thread& pauseMirror);
    void mergeParts(const std::string& destPath);
    bool verifyCompleteness(const std::string& destPath);
    void finishDownload(bool ok, const std::string& message);

    std::atomic<bool> m_active{ false };
    std::atomic<bool> m_paused{ false };
    std::atomic<bool> m_cancelled{ false }; // 用户取消信号(分段循环实时响应)
    std::atomic<bool> m_segmentFailed{ false };
    std::atomic<int64_t> m_total{ -1 };
    std::atomic<int64_t> m_received{ 0 };
    std::vector<std::shared_ptr<Segment>> m_segments;
    std::thread m_worker;

    // Resume metadata state (only touched by the worker thread).
    std::string m_metaPath;
    std::string m_metaUrl;
    int m_metaTotal = -1;

    ProgressCallback m_progressCb;
    FinishedCallback m_finishedCb;
};

} // namespace ccgsl
