#pragma once

// 服务器 MC 版本识别(策略 1–7)—— 声明。实现与缓存都在
// ui/Pages/ModPageVersionDetect.cpp 的**单一定义**里。
//
// 为什么单独成文件(smell-check B7 / F-505):这段逻辑原来住在
// ui/Pages/ModPageDetail.h 的匿名命名空间里,内部再持一个函数局部 static 缓存。
// 该头被 4 个 TU 包含,匿名命名空间是**内部链接** → 每个 TU 各持一份互不可见的
// 函数与缓存:同一台服务器在一次会话里会被两条路径分别做最多 7 种磁盘探测
// (服务器选择弹窗 ModPageCards.cpp 与开始安装 ModPageInstall.cpp),
// 而且没有任何共享/失效入口。
//
// 必须在**文件作用域**包含本头(ModPageDetail.h 是在 implementation 命名空间内
// 包含的;在实现命名空间里再声明 namespace ccgsl 会造出嵌套 ccgsl 遮蔽,
// 详见台账「踩坑备忘 1」)。

#include <filesystem>
#include <string>
#include "nlohmann/json.hpp"

namespace ccgsl::ui {

// Shared by the server picker, install options and commit step.
struct ModInstallTarget {
    std::string root;
    std::string type;
    std::string coreName;
    std::wstring error;
};

ModInstallTarget resolveModInstallTarget(const nlohmann::json& registeredServer);
ModInstallTarget resolveModInstallTarget(const std::string& serverName);
struct ModInstallEnvironment {
    std::string directory;
    std::string loader;
    int cfLoader = 0;
    std::wstring error;
};
ModInstallEnvironment modInstallEnvironment(const ModInstallTarget& target,
                                           const std::string& source,
                                           const std::string& projectKind);
std::filesystem::path prepareModInstallFile(const std::filesystem::path& directory,
                                            const std::string& fileName, std::wstring& error);

// 识别服务器目录里的 MC 版本:核心文件名 → version.json → versions/ →
// .fabric/server/ → libraries/ → logs/latest.log → 核心 jar 内部元数据。
// 命中即返回,全部落空返回空串。结果按实际目录与核心文件名缓存。
//
// **调用前提(F-505):只能在 UI 线程调用本函数与 clearMcVersionCache()。**
// 缓存是进程级、无锁的(与移出前一致,刻意不加锁)。移出之前"每个 TU 各一份"
// 让这个前提在每个调用方内部天然成立;现在它是跨 TU 共享的一份,前提变成
// **所有调用方都必须成立** —— 页面构造期、按钮点击、弹窗打开都在 UI 线程,
// 满足该前提;新增调用方必须同样保证。Debug 构建里访问线程会被断言钉住
// (见 ModPageVersionDetect.cpp 的 assertUiThreadAccess)。
std::string mcVersionForServer(const std::string& root, const std::string& coreName);

// 清空上述缓存。用途:磁盘状态变化后强制重新探测(例如服务器刚启动过、
// version.json 才出现),以及无头夹具里对"缓存命中/清空"做断言。
// 生产接线点:ModPage::OpenServerPicker —— 用户主动打开"下载到服务器"弹窗时
// 清一次,保证版本提示反映当前磁盘,而不是本次会话里更早那次探测的结果。
void clearMcVersionCache();

} // namespace ccgsl::ui
