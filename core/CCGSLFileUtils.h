/*
 * CCGSL - CoreCreateGameServerLauncher
 * File helpers + app initialization.
 */
#pragma once

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

#include <windows.h>   // HWND(F-372:句柄类型一路带到对话框 API,不再用 void*)

namespace ccgsl {

// 宽路径安全的 FILE* 写/关辅助:规避 std::ofstream 把宽路径按 ANSI 代码页
// 转窄,路径含 emoji 等字符时抛 "No mapping for the Unicode character..."
inline bool file_write(FILE* f, const char* data, size_t n)
{
    return f != nullptr && n > 0 && fwrite(data, 1, n, f) == n;
}

inline void file_close(FILE*& f)
{
    if (f) {
        fflush(f);
        fclose(f);
        f = nullptr;
    }
}

void openWebUrl(const std::string& url);
// 与 openWebUrl 的唯一区别:把失败**暴露出来**(ShellExecuteW 返回值 <= 32)。
// 返回 false = 系统没有可用的 http(s) 处理器 / 关联被破坏。
// 为什么需要它:浏览器打不开是一个必须被用户看见的失败模式(浏览器登录流程要把
// "无法打开系统浏览器"当成独立的用户可见结果 + 给出可手工复制的 URL),不是
// "静默什么都没发生"。openWebUrl 保持原签名不动(6 个既有调用点零改动)。
// 唯一入口处做一次形状闸门:只允许 http/https,且不含控制字符 / 引号 / 空格。
// ⚠ 日志纪律:调用方**绝不**把 url 原文写进日志(本流程的 URL 带一次性 state)。
bool openWebUrlChecked(const std::string& url);
void openLocalFile(const std::string& path);

bool writeFile(const std::string& file, const std::string& content);
// 整文件读取的唯一实现。打开失败返回 false 且不改 out —— "打不开"与
// "文件为空"必须可区分:sha1 校验把前者当失败,若退化成空串会算成
// SHA1("")=da39a3ee…(对 == 比较虽等价,但日志与重试判定会失真)。
bool readFileEx(const std::string& file, std::string& out);
std::string readFile(const std::string& file);

// 读取一个"可能正被别的进程整体重写"的小文件,要求拿到**稳定快照**。
//
// 为什么需要(用户 2026-09-27 报:「服务器开启状态下,在终端发一次指令后返回概览页,
// 配置概览显示未找到 server.properties」):重写方(如 Minecraft 服务端处理会改配置
// 的指令时的 Properties.store)是"先截断、再写入",中间有两个窗口 ——
// ①文件存在但内容为空;②只写进去一部分。旧的 readFile 一次读,调用方又把"空"
// 当成"文件不存在",于是"这一刻读不到"被报成"未找到"。
//
// 语义:每次尝试**连续读两遍**,两遍都非空且一致才算成功(热路径不 sleep,只多一次
// 读);读到空或不一致才 sleep delayMs 再试,最多 tries 次。耗尽后返回 false 且 out
// 为空,不能把已观察到不一致的非空片段当成稳定成功。false 时调用方可稍后重试。
// 这是观测到的双读一致性,不是写入方已完成全部业务内容的证明;不新增锁或延长句柄寿命。
// 文件**根本不存在**时立即返回 false(不空等):首次启动前就是这个状态,调用方有独立提示。
// 适用范围:会被整体重写的小文件(server.properties / 配置 json)。
// **不适用于持续追加的日志** —— 那种文件永远"不一致",会白白耗尽重试次数。
// attempts(可选出参):实际尝试了几轮。>1 表示命中了重写窗口(现场证据)。
bool readFileStable(const std::string& file, std::string& out, int tries = 4, int delayMs = 40,
                    int* attempts = nullptr);

std::string readBytesFile(const std::string& file);
bool writeBytesFile(const std::string& file, const std::string& content);

// 安装根目录(exe 所在目录;MSIX 打包时为只读的 WindowsApps 目录,仅读资源)。
std::string appRootDir();
// 应用数据根目录:MSIX 打包时写到 %LOCALAPPDATA%\CCGSL,解压版直接放
// exe 目录(可移植)。所有相对路径(CCGSL/Servers/serverconfig/SteamServers)
// 以此为基准。
std::string appDataRootDir();
// 把安装根下的资源相对路径转成绝对路径(CoreLogos 图标等打包后不可写
// 但仍可读,读取必须回到安装目录)。
std::string assetPath(const std::string& rel);
// 数据相对路径转绝对(appDataRootDir 为基准:解压版=exe 目录,MSIX=%LOCALAPPDATA%\CCGSL)。
std::string dataPath(const std::string& rel);

// Creates runtime folders + default global server list.
// Folders: Servers, SteamServers, serverconfig, CCGSL, CCGSL/Downloads, CCGSL/Logs
void initializeCCGSL();

// List file names (recursive, relative paths) with the given extensions under a dir.
// Used by the config editor page (extension whitelist).
std::vector<std::string> listFilesRecursive(const std::string& dir, const std::vector<std::string>& extensions, int depthLimit = 6);

// Remove a file or an entire directory tree (recursive).
bool removePath(const std::string& path);
bool copyPath(const std::string& from, const std::string& to);
bool fileExists(const std::string& path);
int64_t fileSize(const std::string& path);

// Win32 common open-file dialog (IFileOpenDialog). Returns true and fills
// outPath when the user picks a file. owner 是宿主窗口句柄(HWND,不再是 void*:
// F-372 —— 句柄以 void* 传递时每个调用点都要 reinterpret_cast,类型信息每次
// 跨界都丢一次;现在类型一路带到底层的对话框 API)。
bool pickOpenFile(HWND owner, std::string& outPath);

// Win32 common open-file dialog with a custom filter/title (used by the
// .bat/.cmd startup-script picker, so scripts are visible by default).
bool pickOpenFileFiltered(HWND owner, const wchar_t* filter, const wchar_t* title,
                          std::string& outPath);

// Win32 common save-file dialog (GetSaveFileNameW). defaultName pre-fills the
// file name box; returns true and fills outPath when the user picks a path.
bool pickSaveFile(HWND owner, const std::string& defaultName, std::string& outPath);

// Win32 folder browser (SHBrowseForFolder). Returns true and fills outPath
// when the user picks a folder.
bool pickFolder(HWND owner, std::string& outPath);

// 句柄的**日志文本**:全仓唯一一处把 HWND 数值化的地方(句柄本身不再以整数
// 形式传递,只有日志要打十进制)。
inline std::string hwndText(HWND h)
{
    return std::to_string(reinterpret_cast<uintptr_t>(h));
}

} // namespace ccgsl
