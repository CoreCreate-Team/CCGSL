#pragma once

// 更新退出码协议 —— 更新器(CCGSLUpdater)与更新执行体(CCGSLApply)**唯一来源**。
//
// 为什么抽出来(smell-check B6 / F-631;与 F-633 受保护目录清单同一批):
// 同一套"安装阶段退出码协议"原来在两个子工程里各写一份 ——
//   updater/UpdaterApp.xaml.cpp:32-35  kExitOk=0 / kExitUsageError=2 / kExitInstallFailed=4
//   updater/apply/ApplyCore.h:55-61    kExitOk=0 / kExitUsage=2 / kExitWaitTimeout=3 /
//                                      kExitCopyFailed=4 / kExitVerifyFailed=5 / kExitLaunchFailed=6
// 数值 0/2/4 重合但**常量名不同、集合也不同**:两个 exe 由同一个仓库一起构建、
// 一起打包,一旦有人只改一边(或重编号),协议会静默分叉 —— 而退出码是跨进程
// 唯一可观察的结论,分叉后没有任何编译期信号。
//
// 语义与抽取前逐条相同(值一字未改,只是名字收敛成一份):
//   | 值 | 本头文件的名字     | 更新器旧名           | 执行体旧名         | 含义 |
//   | 0  | kExitOk            | kExitOk              | kExitOk            | 成功 |
//   | 2  | kExitUsage         | kExitUsageError      | kExitUsage         | 命令行参数缺失/非法 |
//   | 3  | kExitWaitTimeout   | —(更新器不用)        | kExitWaitTimeout   | 等待前序进程退出超时 |
//   | 4  | kExitCopyFailed    | kExitInstallFailed   | kExitCopyFailed    | 复制/替换文件失败(更新器"就地安装失败"同此值) |
//   | 5  | kExitVerifyFailed  | —                    | kExitVerifyFailed  | 关键文件校验失败 |
//   | 6  | kExitLaunchFailed  | —                    | kExitLaunchFailed  | 启动新版本失败 |
//
// **今天没有任何进程读取这两个 exe 的退出码**:core/CCGSLUpdateService.cpp 的
// launchUpdater 只 CreateProcessW + CloseHandle(pi.hThread/hProcess) 就返回
// (旧注释"主程序按此判断是否提示重试"与事实不符,抽取时已一并改正)。退出码
// 目前只对**人工排查与日志**有意义;"失败 → 主程序提示重试"是需要单独决策的接线。
//
// 注意:改动本协议后必须重新构建三个工程 —— 两个子工程各自把本头文件登记在
// vcxproj 的 ClInclude 里,否则 MSBuild 不会因本头变化而重编对应 TU。

#include <windows.h>

namespace ccgsl_update {

inline constexpr UINT kExitOk = 0;
inline constexpr UINT kExitUsage = 2;
inline constexpr UINT kExitWaitTimeout = 3;
inline constexpr UINT kExitCopyFailed = 4;
inline constexpr UINT kExitVerifyFailed = 5;
inline constexpr UINT kExitLaunchFailed = 6;

} // namespace ccgsl_update
