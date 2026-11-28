#include "pch.h"
#include "CCGSLIconCache.h"
#include "CCGSLIconDecode.h"

#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h" // 超时常量(单一来源)
#include "CCGSLLogger.h"
#include "ui/AppBus.h"

#include <chrono>
#include <filesystem>
#include <sstream>
#include <thread>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>

namespace ccgsl {

namespace {

// 磁盘缓存(应用数据目录,随交付排除):再次打开页面时图标秒出。
std::string iconCacheDir()
{
    return "CCGSL/Cache/icons";
}

// 拉取失败冷却:5 分钟内不再重试同一 URL(网络不通/镜像无此图标时,
// 避免每次页面渲染都排队 + 打超时告警)。
constexpr uint64_t kFailCooldownMs = 5 * 60 * 1000;
constexpr auto kDiskCacheLifetime = std::chrono::hours(24);

bool cachedImageDecodes(const std::vector<uint8_t>& bytes)
{
    try {
        using namespace winrt::Windows::Graphics::Imaging;
        using namespace winrt::Windows::Storage::Streams;
        using winrt::Windows::Foundation::AsyncStatus;
        InMemoryRandomAccessStream stream;
        DataWriter writer(stream);
        writer.WriteBytes(bytes);
        auto store = writer.StoreAsync();
        if (store.wait_for(std::chrono::seconds(kIconRequestTimeoutSec)) != AsyncStatus::Completed) {
            store.Cancel();
            return false;
        }
        store.GetResults();
        writer.DetachStream();
        stream.Seek(0);
        auto create = BitmapDecoder::CreateAsync(stream);
        if (create.wait_for(std::chrono::seconds(kIconRequestTimeoutSec)) != AsyncStatus::Completed) {
            create.Cancel();
            return false;
        }
        const auto decoder = create.GetResults();
        const auto w = decoder.PixelWidth();
        const auto h = decoder.PixelHeight();
        if (w == 0 || h == 0 || w > 4096 || h > 4096
            || static_cast<uint64_t>(w) * h > 4 * 1024 * 1024) {
            return false;
        }
        BitmapTransform transform;
        const auto edge = (std::max)(w, h);
        transform.ScaledWidth(edge > 256 ? (std::max)(1u, w * 256 / edge) : w);
        transform.ScaledHeight(edge > 256 ? (std::max)(1u, h * 256 / edge) : h);
        auto pixels = decoder.GetPixelDataAsync(BitmapPixelFormat::Bgra8,
            BitmapAlphaMode::Straight, transform, ExifOrientationMode::IgnoreExifOrientation,
            ColorManagementMode::DoNotColorManage);
        if (pixels.wait_for(std::chrono::seconds(kIconRequestTimeoutSec)) != AsyncStatus::Completed) {
            pixels.Cancel();
            return false;
        }
        return pixels.GetResults().DetachPixelData().size() > 0;
    } catch (...) {
        return false;
    }
}

uint64_t fnv1a64(const std::string& s)
{
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string cachePathFor(const std::string& url)
{
    std::ostringstream oss;
    oss << iconCacheDir() << "/" << std::hex << fnv1a64(url) << ".bin";
    return oss.str();
}

} // namespace

bool CCGSLIconCache::looksLikeImageData(const std::vector<uint8_t>& bytes)
{
    const auto* p = bytes.data();
    const size_t n = bytes.size();
    if (n < 8 || p == nullptr) {
        return false;
    }
    // PNG
    if (p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') {
        return true;
    }
    // JPEG
    if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) {
        return true;
    }
    // GIF
    if (p[0] == 'G' && p[1] == 'I' && p[2] == 'F' && p[3] == '8') {
        return true;
    }
    // WebP (RIFF....WEBP)
    if (p[0] == 'R' && p[1] == 'I' && p[2] == 'F' && p[3] == 'F'
        && n >= 12 && p[8] == 'W' && p[9] == 'E' && p[10] == 'B' && p[11] == 'P') {
        return true;
    }
    // ICO
    if (p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x01 && p[3] == 0x00) {
        return true;
    }
    // BMP
    if (p[0] == 'B' && p[1] == 'M') {
        return true;
    }
    return false;
}

CCGSLIconCache &CCGSLIconCache::instance()
{
    static CCGSLIconCache inst;
    return inst;
}

const std::vector<uint8_t> *CCGSLIconCache::getBytes(const std::string &url)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_cache.find(url);
    return it == m_cache.end() ? nullptr : &it->second;
}

void CCGSLIconCache::prefetch(const std::string &url, std::function<void(bool)> done)
{
    if (url.empty()) {
        if (done) {
            AppBus::instance().dispatch([done]() { done(false); });
        }
        return;
    }
    bool startWorkers = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cache.count(url)) {
            if (done) {
                AppBus::instance().dispatch([done]() { done(true); });
            }
            return;
        }
        // 失败冷却:短时间内的重复渲染不再重试同一 URL。
        const auto failIt = m_failAt.find(url);
        if (failIt != m_failAt.end()
            && GetTickCount64() - failIt->second < kFailCooldownMs) {
            if (done) {
                AppBus::instance().dispatch([done]() { done(false); });
            }
            return;
        }
        const bool inflight = m_pending.count(url) != 0;
        auto& waiting = m_pending[url];
        if (done) {
            waiting.push_back(done);
        }
        if (inflight) {
            return; // 已有同 url 拉取在进行,加入等待队列即可。
        }
        m_queue.push_back(url);
        if (!m_workersStarted) {
            m_workersStarted = true;
            startWorkers = true;
        }
    }
    if (startWorkers) {
        for (int i = 0; i < 8; ++i) {
            std::thread([this]() { workerLoop(); }).detach();
        }
    }
    m_cv.notify_one();
}

void CCGSLIconCache::workerLoop()
{
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
    }
    winrt::Windows::Web::Http::HttpClient client;
    try {
        client.DefaultRequestHeaders().UserAgent().TryParseAdd(kHttpUserAgent);
    } catch (...) {
    }
    for (;;) {
        std::string url;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() { return !m_queue.empty(); });
            url = m_queue.front();
            m_queue.pop_front();
        }
        std::vector<uint8_t> bytes;
        const auto normalize = [](std::vector<uint8_t>& image) {
            if (image.size() > 4 * 1024 * 1024 || !looksLikeImageData(image)) {
                image.clear();
                return false;
            }
            const bool webp = image.size() >= 12
                && image[0] == 'R' && image[1] == 'I' && image[2] == 'F' && image[3] == 'F'
                && image[8] == 'W' && image[9] == 'E' && image[10] == 'B' && image[11] == 'P';
            if (webp) {
                std::vector<uint8_t> png;
                if (!iconWebpToPng(image, png)) {
                    image.clear();
                    return false;
                }
                image = std::move(png);
            }
            return true;
        };
        bool cached = false;
        bool cacheFresh = false;
        try {
            // A previously valid image should not wait for a fresh CDN request.
            std::error_code ec;
            const auto path = fsPath(cachePathFor(url));
            const auto size = std::filesystem::file_size(path, ec);
            if (!ec && size > 0 && size <= 4 * 1024 * 1024) {
                const std::string data = readFile(cachePathFor(url));
                bytes.assign(data.begin(), data.end());
                cached = normalize(bytes) && cachedImageDecodes(bytes);
                if (!cached) bytes.clear();
                const auto written = std::filesystem::last_write_time(path, ec);
                if (cached && !ec) {
                    const auto age = std::filesystem::file_time_type::clock::now() - written;
                    cacheFresh = age >= std::chrono::seconds::zero() && age <= kDiskCacheLifetime;
                }
            }
        } catch (...) {
            bytes.clear();
        }
        const auto cachedBytes = bytes;
        bool networkOk = false;
        if (!cacheFresh) {
            bytes.clear();
            try {
                const auto op = client.GetBufferAsync(
                    winrt::Windows::Foundation::Uri(utf8ToWide(url)));
                if (op.wait_for(std::chrono::seconds(kIconRequestTimeoutSec))
                    == winrt::Windows::Foundation::AsyncStatus::Completed) {
                    const auto buf = op.GetResults();
                    if (buf && buf.Length() > 0 && buf.Length() <= 4 * 1024 * 1024) {
                        bytes.assign(buf.data(), buf.data() + buf.Length());
                        networkOk = normalize(bytes) && cachedImageDecodes(bytes);
                        if (!networkOk) bytes.clear();
                    }
                } else {
                    try { op.Cancel(); } catch (...) {}
                    CCGSL_LOG_WARNING("iconcache: fetch timeout");
                }
            } catch (...) {
                bytes.clear();
            }
        }
        if (!cacheFresh && !networkOk && cached) {
            bytes = cachedBytes; // Offline fallback to a fully decoded stale image.
        }
        if (networkOk) {
            try {
                std::error_code ec;
                std::filesystem::create_directories(fsPath(iconCacheDir()), ec);
                size_t count = 0;
                for (const auto& e : std::filesystem::directory_iterator(fsPath(iconCacheDir()), ec)) {
                    if (ec || ++count > 400) break;
                }
                if (!ec && count <= 400) {
                    writeFile(cachePathFor(url), std::string(bytes.begin(), bytes.end()));
                }
            } catch (...) {}
        }
        std::vector<std::function<void(bool)>> pending;
        const bool ok = !bytes.empty();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (ok) {
                m_cache[url] = std::move(bytes);
                m_failAt.erase(url);
            } else {
                // 记录失败时间:冷却期内不再重试(渲染重入也不会刷屏)。
                m_failAt[url] = GetTickCount64();
            }
            auto it = m_pending.find(url);
            if (it != m_pending.end()) {
                pending = std::move(it->second);
                m_pending.erase(it);
            }
        }
        if (!ok) {
            CCGSL_LOG_WARNING("iconcache: fetch or decode failed");
        }
        for (auto &cb : pending) {
            AppBus::instance().dispatch([cb = std::move(cb), ok]() { cb(ok); });
        }
    }
}

} // namespace ccgsl
