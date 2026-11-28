#pragma once
// NOTE: 本头**故意不含任何 #include**。
// 必须放在 `namespace winrt::CCGSL::implementation` **内部**,且在
// `#include "pch.h"` / `MainWindow.xaml.h` / 全局 using-directive
// (using namespace winrt; using namespace Microsoft::UI::Xaml;
//  using namespace Microsoft::UI::Xaml::Controls;)之后包含 ——
// 它的代码依赖这些名字在作用域内(与 DownloadPageDetail.h 同一约定)。
// 另外引用 `ccgsl::toLower`,包含方需在**文件作用域**先包含
// "core/CCGSLTextUtils.h"(不能在本头里 include:那样会把它拽进 implementation 命名空间)。
//
// F-31:按 Tag 查左侧导航项的**单一实现**。
// 拆分后曾是两份实现、两套口径:
//   * MainWindowNavigation.cpp 的 SelectNavItem:ccgsl::toLower 归一(不区分大小写);
//   * MainWindowTour.cpp 的教学目标定位:直接 hstring 相等(区分大小写)。
// 现统一到本函数,口径取**归一化**版本。判定结论(是 bug 还是有意)见
// CCGSL-优化进度.md「F-31」小节:在当前数据上两者等价(所有 Tag 都是小写 ASCII),
// 归一化是导航路径上既有的、有意的口径(内置设置项 Tag 是 "Settings")。
//
// 遍历范围与顺序两处原本就一致,这里逐字保留:
//   顶层按 XAML 顺序 → 命中父项优先 → 再查该父项的一级子项(「下载」下的三个子项);
//   空 Tag 的项永不命中(分组父项「下载」没有 Tag)。
namespace {

    // 命中子项时用 outParent 回传父项(导航路径据此自动展开父级);
    // outParent 传 nullptr 表示调用方不关心父项(教学路径)。
    NavigationViewItem findNavItemByTag(NavigationView const& nav, const std::string& tag,
                                        NavigationViewItem* outParent = nullptr)
    {
        if (outParent) {
            *outParent = nullptr;
        }
        for (const auto& item : nav.MenuItems()) {
            const auto nvi = item.try_as<NavigationViewItem>();
            if (!nvi) {
                continue;
            }
            const auto t = unbox_value_or<hstring>(nvi.Tag(), hstring{});
            if (!t.empty() && ccgsl::toLower(winrt::to_string(t)) == tag) {
                return nvi;
            }
            for (const auto& child : nvi.MenuItems()) {
                const auto cnvi = child.try_as<NavigationViewItem>();
                if (!cnvi) {
                    continue;
                }
                const auto ct = unbox_value_or<hstring>(cnvi.Tag(), hstring{});
                if (!ct.empty() && ccgsl::toLower(winrt::to_string(ct)) == tag) {
                    if (outParent) {
                        *outParent = nvi;
                    }
                    return cnvi;
                }
            }
        }
        return nullptr;
    }
} // namespace
