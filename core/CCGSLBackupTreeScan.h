/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 「按目录自定义勾选」的 **Windows 侧目录扫描**(SPEC §B8.1 / §B8.2,P7)
 *
 * 这一层只干一件事:把服务器目录**列举成一行行相对路径**,交给纯逻辑层
 * (core/CCGSLBackupTree.h)建树。判不判、勾不勾、能不能勾,**都不在这里** ——
 * 那是纯逻辑层 + core/CCGSLBackupFilter.h 的事(它们的红/绿能在 macOS 上跑,
 * 这一层只做"读文件系统")。
 *
 * ★★ 五条与打包收集器**必须逐条对齐**的口径(§B8.1 的硬要求:两边语义不一致就会出现
 *    "界面上有、包里没有"或反过来 —— 那种分叉用户永远查不清):
 *   1) **不跟随链接/junction**:`entry.is_symlink()` ⇒ 收下这条但**不进它**
 *      (`disable_recursion_pending()`),与 core/CCGSLCloudBackup.cpp:265-267 的
 *      `if (entry.is_symlink(ec2)) continue; // 不跟随链接:避免自指/越界` 同语义。
 *   2) **相对路径用词法相对**,绝不用 fs::relative/weakly_canonical —— 后者会**解析
 *      符号链接**,一个 `linked -> world` 的链接会把相对路径算成 "world",于是链接节点
 *      **顶替**掉真实目录节点、整棵子树凭空消失(这是 P5+P7 批次用真实目录夹具实测
 *      踩出来的坑,core/CCGSLFileUtils.cpp:508 的 listFilesRecursive 用的也是
 *      lexically_relative ⇒ 与既有实现同一套做法)。
 *   3) **名字是 UTF-8**:回填路径走 fsPathUtf8(不是 path::string(),那是 ANSI 窄化,
 *      中文名会变 '?' 或抛异常 —— core/CCGSLFileUtils.cpp:487-490 记着这条)。
 *   4) **目录自己也占一条**(空目录要在树上看得见;与收集器 collectEntry 一样对
 *      目录条目也做判定)。
 *   5) **枚举失败要说出来**(error 非空 + readable=false),不许把"读不到"当成"空的"。
 *
 * 上限:一次最多收 maxEntries 条(默认 20 万,与 TreeLimits::maxNodes 同一量级);
 * 超出 ⇒ truncated=true,**显式告知**而不是假装看全了。
 */
#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "CCGSLBackupTree.h"   // TreeInputEntry / worldDirsFromServerProperties
#include "CCGSLEncoding.h"     // fsPath / fsPathUtf8(UTF-8 ⇄ 宽路径的唯一转换点)
#include "CCGSLFileUtils.h"    // readFile(读 server.properties 原文)

namespace ccgsl {
namespace cloud {

struct TreeScanResult {
    std::vector<TreeInputEntry> entries;
    bool dirExists = false;   // false ⇒ §B7.2 错误态①:目录不存在
    bool readable = true;     // false ⇒ §B7.2 错误态②:不可读/无权限
    bool truncated = false;   // 条目数达上限(显式告知)
    std::size_t linkCount = 0;
    std::string error;        // 人话原因(空 = 没有异常)
};

// 扫一台服务器的目录。serverDirUtf8 = CCGSLServerManager::serverDir(name)。
// **必须在后台线程调用**(仓库实测:基岩版数千小文件的全量递归列举曾阻塞 UI 线程
// 导致卡死,生产反馈 #1/#15,见 ui/Pages/ServerFilesPage.xaml.cpp:34-38)。
inline TreeScanResult scanServerDirForBackupTree(const std::string& serverDirUtf8,
                                                 std::size_t maxEntries = 200000)
{
    TreeScanResult out;
    std::error_code ec;
    const std::filesystem::path root = fsPath(serverDirUtf8);
    out.dirExists = std::filesystem::is_directory(root, ec);
    if (!out.dirExists) {
        out.error = "服务器目录不存在或不是目录:" + serverDirUtf8;
        return out;
    }
    for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end;
         it.increment(ec)) {
        if (ec) {
            // 中途读不动了(权限/被占用):留下已经收到的东西 + 明确说出来。
            out.readable = false;
            out.error = "目录列举中途失败(权限或占用):" + serverDirUtf8;
            break;
        }
        std::error_code ec2;
        const bool isLink = it->is_symlink(ec2);
        // ★ 口径 2:词法相对(不解析链接),再统一成 '/' 分隔。
        std::string rel = fsPathUtf8(it->path().lexically_relative(root));
        for (char& ch : rel) {
            if (ch == '\\') {
                ch = '/';
            }
        }
        if (rel.empty() || rel.rfind("..", 0) == 0) {
            continue; // 理论上不会(根之下的词法相对路径不会是 ..);宁可少收,不收脏的
        }
        out.entries.push_back(TreeInputEntry{ rel, it->is_directory(ec2), isLink });
        if (isLink) {
            ++out.linkCount;
            it.disable_recursion_pending(); // ★ 口径 1:不进链接(收集器也不进)
        }
        if (out.entries.size() >= maxEntries) {
            out.truncated = true;
            out.error = "目录项超过 " + std::to_string(maxEntries) + " 条,勾选树只列出前面这些";
            break;
        }
    }
    return out;
}

// level-name 家族(给迁移投影用,见 CCGSLBackupFilter.h 的 MigrationInputs)。
// 读**原文**再交给纯逻辑解析:读文件与解析各一份职责,迁移投影与收集阶段
// (core/CCGSLCloudBackup.cpp:132-158)因此看到同一个 level-name。
inline std::vector<std::string> worldDirsForServer(const std::string& serverDirUtf8)
{
    return worldDirsFromServerProperties(readFile(serverDirUtf8 + "/server.properties"));
}

} // namespace cloud
} // namespace ccgsl

using ccgsl::cloud::scanServerDirForBackupTree;
using ccgsl::cloud::worldDirsForServer;
