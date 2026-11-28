/*
 * CCGSL - CoreCreateGameServerLauncher
 * egg/SteamIcons 资源仓库服务:Gitee 远程拉取 + 内存缓存,不进行本地存储。
 *   raw 地址:   https://gitee.com/shanghai-xinchuang-and-network/ccgsl-egg/raw/master/<path>
 *   目录清单:   https://gitee.com/api/v5/repos/.../contents/<dir>(公开仓库免鉴权)
 */
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace ccgsl {

class CCGSLAssetRepo
{
public:
    static CCGSLAssetRepo& instance();

    // egg 仓库已按平台分目录:eggs/windows|linux|macos,各平台列表不同。
    static std::string platformFolder();

    static std::string rawBase();
    static std::string rawUrl(const std::string& path);
    static std::string apiContentsUrl(const std::string& dir);

    // 幂等后台加载(eggs + SteamIcons 清单 + 全部 egg JSON);失败 60s 后可重试。
    void ensureLoaded();
    bool ready() const;
    // 强制重新拉取:丢弃内存缓存并立即后台重载(「刷新」按钮)。
    // 加载中调用会被忽略;加载完成后 ready 回调照常触发。
    void reload();
    // 后台重抓但**保持 ready=true**:每次打开 Steam 游戏页都要重新抓取仓库
    // (平台目录里的列表会变),用 reload() 会把 m_loaded 置假,页面每次都要先
    // 闪一下骨架屏;refresh() 让界面继续显示上一份列表,抓完再无缝换新。
    void refresh();

    // egg 文本(内存缓存);未加载/不存在返回空。
    std::string eggText(const std::string& fileName) const;
    // egg 文件名清单(已排序)。
    std::vector<std::string> eggNames() const;
    // 该 egg 在 Windows 上要靠哪个转译层跑("wine"/"proton"/"mono")。
    // 来源:PLATFORM-MANIFEST.csv 的 runs_windows_binary_via 列(<平台>=yes 且该列
    // 非空);清单不可用/没有该列/该列为空 → 空串(= 不打标记,**宁可不标不可乱标**)。
    // 只描述「跑得起来需要什么」,不参与任何过滤。
    std::string eggTranscode(const std::string& fileName) const;
    // 候选图标文件名里第一个存在于仓库的 → raw URL;否则空。
    std::string iconUrl(const std::vector<std::string>& candidates) const;
    // 图标清单不可用(API 目录接口被限流/403、清单文件拉取失败)时,
    // 按固定命名规则猜测 raw 地址:SteamIcons/<key>.jpg(key 为 egg
    // 文件名 stem)。文件可能不存在(404),由图标缓存拉取失败容错。
    std::string guessIconUrl(const std::string& key) const;

    using ReadyCallback = std::function<void()>;
    void setReadyCallback(ReadyCallback cb);
    // 加载失败回调(UI 层据此回退到内置列表,避免骨架屏永久停留)。
    void setFailedCallback(ReadyCallback cb);

private:
    CCGSLAssetRepo() = default;

    void load();

    mutable std::mutex m_mutex;
    std::atomic<bool> m_loaded{ false };
    std::atomic<bool> m_loading{ false };
    std::map<std::string, std::string> m_eggs;  // fileName → json 文本
    std::map<std::string, std::string> m_icons; // fileName → raw URL
    // fileName → 转译层(wine/proton/mono);无标记的 egg 不进这张表。
    std::map<std::string, std::string> m_transcode;
    ReadyCallback m_readyCb;
    ReadyCallback m_failedCb;
    long long m_lastAttemptMs = 0; // 上次加载尝试(节流重试)
};

} // namespace ccgsl
