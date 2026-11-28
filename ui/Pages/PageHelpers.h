/*
 * CCGSL - CoreCreateGameServerLauncher
 * 页面级小工具(单一来源)。
 *
 * 包含方式:**没有 include**,只能在 pch.h 之后、且已经在
 *   namespace winrt::CCGSL::implementation { namespace { ... } }
 * 里面包含(要么在 XxxPageDetail.h 的匿名命名空间内,要么在 .xaml.cpp 的
 * `namespace {` 之后)。这样各页面的调用点仍是同一个匿名命名空间的非限定名,
 * H(...) / lookupBrush(...) 的调用点一个字都不用改。
 *
 * 为什么放一起:这些函数原先在 13 个文件里各抄一份(逐字相同)。抄本之间
 * 只有"某一份被改过、其它没跟上"的风险,没有任何好处。
 *
 * 注意两件事:
 *   1) 依赖靠调用方的 using 指令不可靠 —— `ServerFilesPage.xaml.cpp` 就没有
 *      `using namespace Microsoft::UI::Xaml::Media;`,所以这里的类型一律**写全名**。
 *   2) 不要往这里加需要 nlohmann/json 的东西:`pch.h` 不含 json.hpp,而
 *      `ServerFilesPage.xaml.cpp` 这类 TU 根本不用 json,加进来会直接把它们编挂。
 */
#pragma once

// std::string(UTF-8) → hstring。页面里绝大多数文案赋值都走它。
winrt::hstring H(const std::string& s)
{
    return winrt::hstring(ccgsl::utf8ToWide(s));
}

// 主题感知画刷:资源缺失时用 fallbackColor。主题切换时由
// ccgsl::ui::refreshThemeBrushes 统一刷新(见 ui/ThemeBrush.h)。
winrt::Microsoft::UI::Xaml::Media::Brush lookupBrush(const wchar_t* key, uint32_t fallbackColor)
{
    return ccgsl::ui::themeBrush(key, fallbackColor);
}

// 注意:下载队列的"终止态"判定(`isTerminalDownloadState`)在 F-452 之后
// **不在这里** —— 它随队列状态一起改收 `ccgsl::ui::DownloadState` 枚举,
// 定义搬到了 `ui/Pages/DownloadState.h`(本头是"无 include 的文本包含",
// 装不下需要类型的函数)。
