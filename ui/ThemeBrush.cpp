#include "pch.h"
#include "ui/ThemeBrush.h"

#include "core/CCGSLLogger.h"
#include "ui/ThemeUtils.h"

#include <windows.h>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Media;

namespace ccgsl::ui {
namespace {
struct ThemeBrushEntry
{
    SolidColorBrush brush; // 强引用:画刷极轻,避免 weak 失效丢注册
    hstring key;
    uint32_t fallback;
};

// 主题画刷登记表(F-627):g_mutex 与 g_entries 原来是一对并列的文件作用域
// 全局 —— 锁和它保护的数据分开写,谁都能只抓其中一个(或抓错锁)。收敛成
// 一个具名状态:锁与被保护的数据放在一起,不可能再配错。
// 生命周期:进程级、只增不减(画刷要活到主题切换时被 refreshThemeBrushes
// 重新着色,所以没有清理点 —— 这是设计,不是遗漏);同键去重见 themeBrush()。
// 线程:写点在 themeBrush()(页面构造期、UI 线程),刷新点在
// refreshThemeBrushes()(主题切换、UI 线程);mutex 只是既有加固,不承担
// "任意线程可并发注册"的语义。
struct ThemeBrushRegistry
{
    std::mutex mutex;
    std::vector<ThemeBrushEntry> entries;
};

ThemeBrushRegistry& themeBrushRegistry()
{
    static ThemeBrushRegistry registry;
    return registry;
}

Windows::UI::Color resolveColor(const wchar_t* key, uint32_t fallback, bool dark)
{
    const auto& kPalette = themePalette();
    const auto it = kPalette.find(key);
    uint32_t rgb = fallback;
    if (it != kPalette.end()) {
        rgb = dark ? it->second.second : it->second.first;
    } else if (dark) {
        rgb = 0x1C1C1C; // 未知键深色回退:深灰,避免白色卡片
    }
    static bool logged = false;
    if (!logged) {
        logged = true;
        char buf[96];
        snprintf(buf, sizeof(buf), "theme resolve %s dark=%d -> #%06X",
                 winrt::to_string(hstring(key)).c_str(), dark ? 1 : 0, rgb);
        CCGSL_LOG_INFO(buf);
    }
    return Windows::UI::Color{ 0xFF,
                               static_cast<uint8_t>((rgb >> 16) & 0xFF),
                               static_cast<uint8_t>((rgb >> 8) & 0xFF),
                               static_cast<uint8_t>(rgb & 0xFF) };
}
} // namespace

bool effectiveDarkTheme(ThemeMode mode)
{
    if (mode == ThemeMode::Light) {
        return false;
    }
    if (mode == ThemeMode::Dark) {
        return true;
    }
    // 跟随系统:AppsUseLightTheme = 0 表示深色。
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD v = 1;
        DWORD sz = sizeof(v);
        const bool ok = RegQueryValueExW(hk, L"AppsUseLightTheme", nullptr, nullptr,
                                         reinterpret_cast<LPBYTE>(&v), &sz) == ERROR_SUCCESS;
        RegCloseKey(hk);
        if (ok) {
            return v == 0;
        }
    }
    return false;
}

SolidColorBrush themeBrush(const wchar_t* key, uint32_t fallback)
{
    SolidColorBrush b;
    const ThemeMode mode = themeModeFromConfig();
    b.Color(resolveColor(key, fallback, effectiveDarkTheme(mode)));
    {
        auto& registry = themeBrushRegistry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        // 同键去重:不去重的话每次调用都追加条目,长会话会积累数千条重复画刷
        // (登记表无限增长 + 每次主题刷新全量遍历 + INFO 日志刷屏)。
        bool exists = false;
        for (const auto& e : registry.entries) {
            if (e.key == hstring(key)) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            registry.entries.push_back(ThemeBrushEntry{ b, hstring(key), fallback });
            CCGSL_LOG_DEBUG("theme brush registered: " + winrt::to_string(hstring(key))
                            + " total=" + std::to_string(registry.entries.size()));
        }
    }
    return b;
}

void refreshThemeBrushes(bool dark)
{
    auto& registry = themeBrushRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    size_t refreshed = 0;
    for (auto& e : registry.entries) {
        try {
            e.brush.Color(resolveColor(e.key.c_str(), e.fallback, dark));
            ++refreshed;
        } catch (...) {
        }
    }
    CCGSL_LOG_INFO("theme brushes: total=" + std::to_string(registry.entries.size())
                   + " refreshed=" + std::to_string(refreshed)
                   + " (dark=" + std::to_string(dark ? 1 : 0) + ")");
}
} // namespace ccgsl::ui
