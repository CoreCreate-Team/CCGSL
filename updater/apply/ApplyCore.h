// 更新落地的文件操作核心(不含任何 UI/ WinRT 依赖)。
//
// 硬约束:这段代码必须由"没有加载安装目录运行时"的进程来跑:
//   更新器/执行体只要是 WinUI 程序,它启动时就会加载并映射**自己所在目录**的
//   Microsoft.ui.xaml.dll、Microsoft.WindowsAppRuntime.dll 与 *.pri。若它从安装
//   目录运行,这些文件在它运行期间被锁,覆盖必然失败;把失败当"内容不变"
//   静默跳过就会装出"新 exe + 旧运行时"的混合安装(启动数秒即 0xC000027B /
//   0xC0000005 闪退,且不弹任何错误框)。
//   本执行体由更新流程从 <目标>\.update\new\ 启动 —— 那里是新包自己的目录,运行时
//   随之从新包加载,安装目录里的文件对它零占用,因此它可以是一个正常的 WinUI
//   程序:界面照常显示,替换照常完成。
#pragma once

#include <windows.h>

// 退出码协议(与更新器 CCGSLUpdater **同一份**)—— 原来这里各写一份、名字还不同
// (smell-check B6/F-631)。
#include "../UpdateExitCodes.h"

#include <functional>
#include <string>
#include <vector>

namespace ccgslapply {

enum class Phase {
    Waiting,    // 等待主程序/更新器退出
    Copying,    // 替换程序文件
    Pruning,    // 清理上一个版本留下的文件
    Verifying,  // 校验关键文件
    Launching,  // 启动新版本
    Done,
    Failed,
};

struct Progress {
    Phase phase = Phase::Waiting;
    int percent = 0;          // 0..100,仅用于进度条
    std::wstring detail;      // 面向用户的说明
    std::wstring error;       // 失败原因(仅 Phase::Failed)
};

struct Options {
    std::wstring staging;                 // <...>\.update(其下 new\ 为新版文件)
    std::wstring target;                  // 安装目录
    std::vector<DWORD> waitPids;          // 需要先退出的进程
    bool runningFromTarget = false;       // 从安装目录直接运行(手动双击):如实提示
};

using ProgressFn = std::function<void(const Progress&)>;

// 同步执行完整更新流程,返回值即进程退出码(0 成功)。
UINT runApply(const Options& options, const ProgressFn& onProgress);

// 读取主程序的主题设置(0=浅色 1=深色 2=跟随系统),用于让更新窗口与主程序一致。
// 取自 <target>\CCGSL\CCGSL_Config.json 的 QFluentWidgets.ThemeMode;读不到则返回 2。
int readThemeMode(const std::wstring& target);

// 退出码协议见 updater/UpdateExitCodes.h(ccgsl_update::kExit*),与更新器共用一份。

} // namespace ccgslapply
