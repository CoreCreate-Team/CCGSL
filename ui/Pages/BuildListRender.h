#pragma once

// 构建列表渲染(F-463 单一来源)。
//
// 为什么:下载页核心对话框的「构建列表」有两条数据来源(FastMirror 的
// ApplyCoreBuilds 与创云镜像的 ApplyCoreyunBuildsInner),它们必须同款外观、
// 同款点击行为,但原来是两份逐字抄写的建按钮代码 —— 改一次版式要同步两处,
// 漏一处就会出现"两个镜像源的构建列表长得不一样"。
//
// 包含方式:无 include(pch.h 已提供 WinRT/std 头),类型一律写全名,不依赖调用方
// 的 using 指令。
// **必须在文件作用域包含**,不要放进 XAML TU 的 `namespace winrt::CCGSL::implementation`
// 里:那会在该命名空间内声明一个嵌套的 ccgsl,之后同 TU 里所有 `ccgsl::xxx`
// 都会先命中这个嵌套命名空间而找不到成员(实测:DownloadPageQueue.cpp 报
// "runUiAction 不是 winrt::CCGSL::implementation::ccgsl::ui 的成员" 一连 100 个错误)。
//
// 归**页面层**而不是 core:它构造的是 WinUI 控件,且文案/布局属于页面决策。

namespace ccgsl::ui {

// 一个构建条目(字段都是**已净化**的展示值)。
struct BuildListEntry {
    std::string label;    // 按钮文案(core_version 优先,name 兜底)
    std::string sizeText; // 追加在文案后的 " · 12.3 MB"(没有 size 时为空)
    std::string url;      // 下载地址(可空 —— FastMirror 分支的构建没有 url)
};

// 构建按钮文案:core_version 优先,name 兜底;两者都按 48 字符净化
// (镜像数据是不可信输入,净化后才进 UI)。
inline std::string buildEntryLabel(const std::string& coreVersionRaw, const std::string& nameRaw)
{
    std::string label = ccgsl::sanitizeUiText(coreVersionRaw, 48);
    if (label.empty()) {
        label = ccgsl::sanitizeUiText(nameRaw, 48);
    }
    return label;
}

// 大小后缀:只有创云镜像的构建数据带 size(允许数字或数字字符串,非法值退化为 0)。
inline std::string buildSizeSuffix(long long sizeBytes)
{
    return sizeBytes > 0 ? (" · " + ccgsl::humanBytes(static_cast<double>(sizeBytes)))
                         : std::string();
}

// 把条目渲染进面板(两处唯一实现):
//   - 空列表 → 一行 0.7 透明度的「该版本暂无构建。」
//   - 否则每条一个按钮:Stretch + 内容左对齐 + 下边距 4,
//     Content = label + sizeText,Tag = url,Click → onPick(label, url)
//   - 结束时清空 statusTb(状态行不该残留上一次的提示)
// onPick 由调用方给(页面侧要包一层弱引用/uiAlive 判定),渲染函数本身不碰页面对象。
template <typename OnPick>
inline void renderBuildListInto(const winrt::Microsoft::UI::Xaml::Controls::StackPanel& panel,
                                const winrt::Microsoft::UI::Xaml::Controls::TextBlock& statusTb,
                                const std::vector<BuildListEntry>& entries, OnPick&& onPick)
{
    if (!panel) {
        return;
    }
    panel.Children().Clear();
    if (entries.empty()) {
        winrt::Microsoft::UI::Xaml::Controls::TextBlock tb;
        tb.Text(ccgsl::tr(L"该版本暂无构建。"));
        tb.Opacity(0.7);
        panel.Children().Append(tb);
        if (statusTb) {
            statusTb.Text(ccgsl::tr(L""));
        }
        return;
    }
    for (const BuildListEntry& e : entries) {
        winrt::Microsoft::UI::Xaml::Controls::Button btn;
        btn.Content(winrt::box_value(
            winrt::hstring(ccgsl::utf8ToWide(e.label + e.sizeText))));
        btn.Tag(winrt::box_value(winrt::hstring(ccgsl::utf8ToWide(e.url))));
        btn.HorizontalAlignment(winrt::Microsoft::UI::Xaml::HorizontalAlignment::Stretch);
        btn.HorizontalContentAlignment(
            winrt::Microsoft::UI::Xaml::HorizontalAlignment::Left);
        btn.Margin(winrt::Microsoft::UI::Xaml::ThicknessHelper::FromLengths(0, 0, 0, 4));
        const std::string label = e.label;
        const std::string url = e.url;
        btn.Click([onPick, label, url](auto&&, auto&&) { onPick(label, url); });
        panel.Children().Append(btn);
    }
    if (statusTb) {
        statusTb.Text(ccgsl::tr(L""));
    }
}

} // namespace ccgsl::ui
