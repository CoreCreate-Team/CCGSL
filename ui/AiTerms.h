#pragma once
/*
 * CCGSL - CoreCreateGameServerLauncher
 * 《CCGSL AI服务条款》门槛(F-378:从 CardUtils 按变更轴分出来)。
 *
 * 条款全文 + "未接受就先弹窗"的门原来混在 `ui/CardUtils.h/.cpp` 里 —— 改文案是
 * 法务改动,跟卡片样式毫无关系,却要一起评审。`ui/CardUtils.h` 仍然包含本头
 * (伞形),既有消费者不用改。
 */
#include <functional>

#include <winrt/Microsoft.UI.Xaml.h>

namespace ccgsl::ui {
// 官方 AI 服务条款门:使用官方 AI 服务器(未配置自有服务商)且尚未接受
// 《CCGSL AI服务条款》时弹出条款对话框,「接受并继续」后回调 onProceed,
// 「拒绝」回调 onReject;无需弹窗时直接回调 onProceed。
void ensureAiTermsThen(const winrt::Microsoft::UI::Xaml::XamlRoot& root,
                       const std::function<void()>& onProceed,
                       const std::function<void()>& onReject);

} // namespace ccgsl::ui
