/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 每服务器配置的**读取回退判定**(缺口修复:非法 JSON 的响亮回退)
 *
 * 真机实测发现的缺口(上一批 §C2-1):把某服务器的
 * `serverconfig/<name>/CCGSLServerConfig.json` 写成**非法 JSON** 时,
 * `CCGSLServerManager::readServerConfig()` 会静默回退到**全局服务器列表里的同一份拷贝**
 * (`core/CCGSLServerManager.cpp:206-215`),于是卡片 3 秒内正常出现、**没有任何只读提示**
 * ⇒「只读:配置读不出来」这条**实际不可达**,而且下一次保存会把回退内容写回磁盘
 * (**覆盖用户那份磁盘文件**)。
 *
 * 修法(三条一起):
 *   ① 回退**保留**(否则应用在配置损坏时直接不可用 —— 这比损坏本身更糟);
 *   ② 磁盘上那份读不出来 ⇒ `allowWriteBack=false`,并且给出**响亮**的 detail
 *      (卡片/提示上显示"这份配置读不出来,当前用的是一份回退拷贝");
 *   ③ 这一判定放在**纯逻辑**里(本文件不 include winrt/Windows/<filesystem>)
 *      ⇒ 判据能在 macOS 上直接跑红/绿(带变异负控制)。
 */
#pragma once

#include <string>

#include "CCGSLJsonSafe.h"
#include "nlohmann/json.hpp"

namespace ccgsl {
namespace cloud {

struct ServerConfigLoad {
    ccgsl::json cfg = ccgsl::json::object(); // 可用的配置(可能来自回退拷贝)
    // 磁盘上那份(新位置/旧位置/服务器目录)有没有一份**能解析成对象**的配置。
    bool diskReadable = false;
    // 用了"全局服务器列表里的同一份拷贝"(旧 only-global 布局 / 历史数据)。
    bool fallbackUsed = false;
    // false ⇒ 调用方**不许**把 cfg 写回磁盘(回退内容绝不许覆盖用户文件)。
    bool allowWriteBack = true;
    // "per_server" | "legacy_dir" | "server_dir" | "global_list" | "empty"
    std::string source;
    // 响亮原因(人话;不含凭据)。可空 = 没有异常。
    std::string detail;
};

// 判定顺序与 readServerConfig() 的历史布局回退**逐条一致**(新位置 → 旧位置 → 服务器目录
// → 全局列表),只是把"静默"变成"说出来 + 禁止回写"。
//   perServerText      : serverconfig/<name>/CCGSLServerConfig.json 的**原文**
//   legacyPerServerText: ServersConfig/<name>/CCGSLServerConfig.json 的原文
//   serverDirText      : <服务器目录>/CCGSLServerConfig.json 的原文
//   globalEntry        : 全局服务器列表里同名条目(可能为空对象)
//   displayPath        : 给人看的路径(进 detail;统一用正斜杠)
// 空串 = 文件不存在(与 CCGSLFileUtils 的 readFile 语义一致);非空但解析不出对象 = 损坏。
ServerConfigLoad resolveServerConfigLoad(const std::string& perServerText,
                                         const std::string& legacyPerServerText,
                                         const std::string& serverDirText,
                                         const ccgsl::json& globalEntry,
                                         const std::string& displayPath);

// "回退拷贝"这句话的**唯一实现**(判据与 UI 都读它,不许各写一句)。
std::string unreadableConfigNotice(const std::string& displayPath, const std::string& why);

} // namespace cloud

using cloud::resolveServerConfigLoad;
using cloud::ServerConfigLoad;
using cloud::unreadableConfigNotice;

} // namespace ccgsl
