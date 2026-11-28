#pragma once

// MainWindow 托盘图标加载(32px WIC 解码)。
// 仅在 MainWindow 相关 cpp 的 implementation 命名空间内包含。

namespace {
    constexpr UINT kTrayMsg = WM_APP + 0x42;
    constexpr UINT_PTR kTrayCmdRestore = 1;
    constexpr UINT_PTR kTrayCmdExit = 2;

    // 托盘图标:优先软件 Logo(WIC 解码),回退 exe 图标 / 系统应用图标。
    HICON loadTrayIcon()
    {
        HICON hIcon = nullptr;
        {
            // 软件 Logo 托盘图标:CoreLogos/CCGSL.png(WIC 解码 32px)。
            const std::string logo = ccgsl::ui::appLogoPath();
            hIcon = static_cast<HICON>(ccgsl::ui::iconHandleFromImageFile(logo, 32));
            CCGSL_LOG_INFO(hIcon ? "tray icon: logo loaded" : "tray icon: logo load failed");
        }
        if (!hIcon) {
            wchar_t exePath[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            hIcon = ExtractIconW(nullptr, exePath, 0);
            CCGSL_LOG_INFO("tray icon: fallback exe icon");
        }
        if (!hIcon) {
            hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        }
        return hIcon;
    }
} // namespace

