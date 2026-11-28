#pragma once
/*
 * CCGSL - CoreCreateGameServerLauncher
 * 后台任务状态弹窗 + 图表悬停气泡(F-378:从 CardUtils 按变更轴分出来)。
 *
 * 为什么单独一个模块:这些函数改的是"部署/转换进度怎么显示、图表气泡显示什么",
 * 与卡片样式/图标几何/骨架屏毫无关系;混在 `ui/CardUtils.h` 里意味着调动画时长
 * 或换图标资源都要顺带评审它们。`ui/CardUtils.h` 仍然包含本头(伞形),
 * 29 个既有消费者**一个字都不用改**。
 */
#include <functional>
#include <string>

#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.h>

namespace ccgsl::ui {
// 部署状态弹窗:部署进行中点击服务器卡片时弹出,实时显示进度条、
// 状态与安装日志(类似游戏卡片详情弹窗)。关闭弹窗不影响部署。
void showDeployStatusDialog(winrt::Microsoft::UI::Xaml::XamlRoot const& root,
                            const std::string& serverName);

// 整合包转服务端进度弹窗:实时显示进度条、状态与日志,转换结束自动
// 关闭。关闭弹窗不影响后台转换。
void showConvertStatusDialog(winrt::Microsoft::UI::Xaml::XamlRoot const& root);

// 图表悬停气泡:指针移动时在指针上方显示 textFor(0..1 横向比例)
// 返回的文本(值 + 时间),离开图表自动隐藏。监控折线图共用。
void attachChartHover(
    const winrt::Microsoft::UI::Xaml::Controls::Canvas& canvas,
    const std::function<std::wstring(double fraction)>& textFor);

} // namespace ccgsl::ui
