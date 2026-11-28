/*
 * CCGSL - CoreCreateGameServerLauncher
 * 轻量 Markdown 渲染器(WinUI 3 / RichTextBlock)。
 * 支持:标题(#~####)、加粗 **__、斜体 *_、行内代码 `、
 * 围栏代码块 ```、无序列表 -/*、有序列表 1.、引用 >、链接 [text](url)。
 * 供 AI 聊天页气泡与历史记录渲染使用。
 */
#pragma once

#include <string>
#include <winrt/Microsoft.UI.Xaml.h>

namespace ccgsl::ui {

// 气泡状态(F-395):user / error 这两个 bool 原来在 6 个渲染签名上成对传递,
// 而且存在不变式「error 优先于 user」—— 它们本来就是一个状态的取值,不是一个
// 布尔组合。合成一个枚举后:新增第三种气泡(系统/工具消息)只加一个枚举值,
// 不必再改 6 个签名并逐一补分支。
enum class BubbleKind
{
    Assistant, // 普通回复(卡片底、描边)
    User,      // 用户气泡(强调色底、白字)
    Error,     // 错误气泡(红字)
};

// 由两个旧的布尔量换算:语义与旧实现的 `if (error) … else if (user) …` 逐字一致
// (两个都为真时 error 优先)。历史记录/任务结果这类只有 bool 的来源用它转换。
inline BubbleKind bubbleKindOf(bool user, bool error)
{
    return error ? BubbleKind::Error : (user ? BubbleKind::User : BubbleKind::Assistant);
}

// 把 Markdown 文本渲染为一个可放入气泡的 UI 元素(StackPanel 块序列)。
winrt::Microsoft::UI::Xaml::UIElement renderMarkdown(const std::string& md, BubbleKind kind);

} // namespace ccgsl::ui
