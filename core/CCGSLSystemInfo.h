/*
 * CCGSL - CoreCreateGameServerLauncher
 * System information helpers. OS display name, CPU model, architecture and
 * the app's memory footprint, assembled into a plain-text system report.
 */
#pragma once

#include <cstdint>
#include <string>

namespace ccgsl {

// 实际使用的 Windows App SDK 版本(从已加载的 Microsoft.ui.xaml.dll 读),
// 如 "3.2.0.2511"。不要写死常量:升级 SDK 后写死的值会变成假信息。
std::string winAppSdkVersion();

// 软件版本号,如 "1.0.0.131"。唯一来源是 CCGSLSystemInfo.cpp 里的
// kCcgslVersion(构建流程自动递增的就是它),这里只做对外暴露,
// 不新增需要同步维护的版本字面量。
std::string appVersion();

// e.g. "Windows 11 26100.xxxx"
std::string osDisplayName();

// Processor name from the registry (ProcessorNameString).
std::string cpuName();

// "x64" / "ARM64" / "x86".
std::string systemArchitecture();

// Working set of the current process in MiB.
uint64_t processMemoryMB();

// 安装完整性自检。更新包会在安装根目录留一份 runtime-stamp.txt(打包时生成,
// 记录本次发布本当使用的运行时版本、resources.pri 大小与包版本)。启动时对照
// 实际文件:不一致就说明安装目录是新旧混杂 —— 常见于把 zip 解压到旧目录上、
// 更新中途失败、被杀毒软件拦下。这种安装会以 0xC000027B / 0xC0000005 闪退,
// 必须明确告诉用户重装,而不是让他继续猜"为什么老是崩"。
// 返回空串 = 一致(或包太旧、没有清单,不做判断);非空 = 不一致的说明。
std::string installIntegrityIssue();

// Full report, one field per line.
std::string systemReport();

} // namespace ccgsl
