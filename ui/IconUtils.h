/*
 * CCGSL - CoreCreateGameServerLauncher
 * 窗口图标工具:
 *  - appLogoPath:           软件 Logo(CCGSL/CoreLogos/CCGSL.png)
 *  - serverIconPathFor:     服务器图标解析(游戏/核心图标)
 *  - iconHandleFromImageFile: 图片文件 -> HICON(托盘等原生图标)
 */
#pragma once

#include <string>

namespace ccgsl::ui {

// 软件 Logo 文件路径(相对工作目录 CCGSL/CoreLogos/CCGSL.png)。
// 文件不存在时返回空串。
std::string appLogoPath();

// 核心类型(如 paper/forge,大小写不敏感)→ 内置核心 Logo 路径
// (CCGSL/CoreLogos/<key>.png);无对应图标或文件缺失时返回空串。
std::string coreLogoPath(const std::string& coreType);

// 核心名归一化(小写 + 非字母数字转下划线):Logo 文件名与简介表的统一
// key(DownloadPage 等共用;单一实现)。
std::string coreKeyOf(const std::string& coreName);

// 服务器图标路径:steam 服务器用游戏图标(服务器本地
// steam_<appid>.jpg,其次仓库 SteamIcons);MC 服务器用核心 Logo
// (CCGSL/CoreLogos/<core>.png,按 core_file_name / server_type 匹配)。
// 全部找不到时回退软件 Logo;仍无文件则返回空串。
std::string serverIconPathFor(const std::string& serverName);

// 从图片文件(PNG/JPG 等 WIC 支持格式)解码并缩放到 size×size,
// 创建 HICON(32bpp alpha)。失败返回 nullptr;调用方负责 DestroyIcon。
void* iconHandleFromImageFile(const std::string& path, int size);

// 把图片设为指定 HWND 的窗口图标(WM_SETICON ICON_BIG/ICON_SMALL)。
// AppWindow.SetIcon 在当前 WindowsAppSDK 版本不更新任务栏(窗口类
// 默认图标优先),必须直接发 WM_SETICON 任务栏才会显示自定义图标。
// 图标句柄随进程存活(窗口不接管所有权),进程结束时由系统回收。
void applyHwndIcon(void* hwnd, const std::string& imagePath, int size = 32);

} // namespace ccgsl::ui
