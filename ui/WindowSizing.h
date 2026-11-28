#pragma once

#include <windows.h>
#include <commctrl.h>
#include <algorithm>

#ifdef _MSC_VER
#pragma comment(lib, "Comctl32.lib")
#endif

namespace ccgsl::ui {

inline constexpr UINT_PTR kMinimumWindowSizeSubclass = 0x43434753;

inline LRESULT CALLBACK minimumWindowSizeProc(
    HWND window, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR)
{
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, minimumWindowSizeProc, kMinimumWindowSizeSubclass);
        return DefSubclassProc(window, message, wp, lp);
    }
    const LRESULT result = DefSubclassProc(window, message, wp, lp);
    if (message != WM_GETMINMAXINFO || !lp) return result;

    auto& limits = *reinterpret_cast<MINMAXINFO*>(lp);
    const UINT windowDpi = GetDpiForWindow(window);
    const int dpi = windowDpi ? static_cast<int>(windowDpi) : 96;
    // The sidebar, form labels and action buttons still fit at this width.
    // Use the window's current DPI so a move between monitors stays usable.
    LONG width = static_cast<LONG>(MulDiv(720, dpi, 96));
    LONG height = static_cast<LONG>(MulDiv(480, dpi, 96));
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
        const LONG availableWidth = monitor.rcWork.right - monitor.rcWork.left;
        const LONG availableHeight = monitor.rcWork.bottom - monitor.rcWork.top;
        if (availableWidth > 0) width = (std::min)(width, availableWidth);
        if (availableHeight > 0) height = (std::min)(height, availableHeight);
    }
    // Clamp only our added floor; an existing OS minimum is never reduced.
    limits.ptMinTrackSize = {(std::max)(limits.ptMinTrackSize.x, width),
                             (std::max)(limits.ptMinTrackSize.y, height)};
    // Leave all maximized sizes and positions supplied by Windows intact.
    return 0;
}

inline bool installMinimumWindowSize(HWND window)
{
    return window && SetWindowSubclass(
        window, minimumWindowSizeProc, kMinimumWindowSizeSubclass, 0) != FALSE;
}

} // namespace ccgsl::ui
