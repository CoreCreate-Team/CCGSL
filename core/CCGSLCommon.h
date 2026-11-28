/*
 * CCGSL - CoreCreateGameServerLauncher
 * F-76:本头原先同时装着编码转换、UTF-8 路径助手、字符串工具、Win32 命令行、
 * 开服目录、核心家族目录、UI 文本净化、properties 解析、核心文件名解析九条
 * 互不相关的变化轴(99 个源文件 include 它,任一簇的改动都压在这一个文件上)。
 *
 * 现在实现按变更轴搬进 5 个小模块,本头只做**伞形包含** + 保留真正通用的
 * HRESULT 格式化与远端地址常量 —— 既有消费者一行都不用改。
 */
#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <map>

#include <windows.h>
#include "core/CCGSLEncoding.h"
#include "core/CCGSLTextUtils.h"
#include "core/CCGSLWin32Shell.h"
#include "core/CCGSLCoreCatalog.h"
#include "core/CCGSLServerPaths.h"

namespace ccgsl {
// --- HRESULT 十六进制格式化(全仓单一来源)----------------------------------
// 以前 15+ 处各写一遍 `snprintf(buf, sizeof(buf), "%08X", (unsigned)e.code())`:
// 缓冲长度、大小写、窄/宽三件事每处都要重新想一遍(实际出现过 buf[16] 与 buf[9]
// 混用、以及带不带 0x 前缀两种写法)。统一成两个实现:
//   hresultHex  -> 窄字符串(日志)
//   hresultHexW -> 宽字符串(界面文案)
// 取值保持**无前缀 8 位大写十六进制**(与历史输出逐字节相同);
// 需要 0x 前缀的调用点自己拼前缀,例如 L"0x" + hresultHexW(...)。
inline std::string hresultHex(unsigned code)
{
    char buf[9] = {};
    std::snprintf(buf, sizeof(buf), "%08X", code);
    return std::string(buf);
}

inline std::wstring hresultHexW(unsigned code)
{
    wchar_t buf[9] = {};
    std::swprintf(buf, 9, L"%08X", code);
    return std::wstring(buf);
}

// --- HTTP / 远端地址常量(全仓单一来源)-------------------------------------
// 统一 User-Agent:下载任务、探针、资源仓库、图标缓存、通用下载器与 Java 页
// 共用一份。各处自己抄字面量时,改 UA 会漏掉几处(表现为"某个源突然 403")。
// 注意:ModpackConvertManifest/ForgeInstallerDetail/SteamServiceDetail 的
// kUserAgent 是**取值不同**的专用 UA,MCP 也有自己的 UA,都不并入这里。
constexpr wchar_t kHttpUserAgent[] = L"Mozilla/5.0 CCGSL/1.0";

// 镜像/官方源根地址(下载回退链、maven 重写、清单抓取共用一份)。
constexpr auto kBmclapiRoot = "https://bmclapi2.bangbang93.com";
constexpr auto kMojangManifest = "https://launchermeta.mojang.com/mc/game/version_manifest.json";

} // namespace ccgsl
