/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 两条**安全措辞**的纯逻辑层(云存档批次追加项,来自真机验收 run10)
 *
 * 这一层解决两件事,都是"安全修复自身的完整性"问题(机制已经做对了,用户却看不到):
 *
 *   ① **恢复侧的 RCON 指引必须真的显示出来**。
 *      §B9.3(b) 把 `server.properties` 的 `rcon.password` 剥成空、`PalWorldSettings.ini`
 *      的 `AdminPassword` 同理(§A7 的最高优先级缺陷)。剥离本身在收集期就做完了,但
 *      真机验收(run10-341)确认:恢复落地后用户拿到的是**一台没有 RCON 密码的服务器**
 *      (服务器能起来、25575 不监听;用备份前原件对照才监听),而恢复页一个字都没提。
 *      字面量 `kRestoreGuidanceRcon` 早就在 exe 里、也有自测断言(那断言只证明字符串
 *      存在),**没有任何 UI 引用** ⇒ 缺的就是"显示"。文案合成必须**只有一份**:
 *      放在这里,UI 只负责把它贴出去(两处各写一遍的下场见 CCGSLBackupFilter.h:13-15)。
 *
 *   ② **被凭据闸门拦下的消息不许被刷新覆盖掉**。
 *      真机采样(15.7 ms 采样器)抓到原文:`云备份结束:成功 0 / 1;最近一次失败:
 *      accept-gate1: credential_blocked: 检测到敏感内容:plugin-auth.conf 的
 *      password=<已隐藏>(第 2 行)。已中止上传 —— 这些凭据不会被上传。`
 *      —— 文案准确、完整、不含凭据原文,但它**只活了 67~75 ms**:紧接着
 *      `RefreshBackups()` 把状态行改成了「云端备份列表已更新。」。
 *      安全拒绝是用户**必须读到**的信息(它解释了"为什么什么都没上传"),被一次
 *      **无关的后台刷新**冲掉等于没提示。这里给状态行一个"粘性"闸门:
 *        · 安全拒绝消息 ⇒ sticky;后面来的**后台刷新**消息盖不动它;
 *        · 普通消息(成功/进度/提示)⇒ 不 sticky,照旧可以被任何消息覆盖;
 *        · 用户自己的下一个动作 ⇒ 照常覆盖(不然界面会永久钉着一句话)。
 *      判定按**结构化前缀**(`credential_blocked:`;CCGSLBackupFilter.h:211-212 明写
 *      UI/自测按它分派)而不是猜中文子串。
 *
 * 两条纪律:不 include 任何 winrt/Windows 头(能在 macOS 上单编回归);不许在这里
 * 另写一份"敏感内容长什么样"的规则(那是 CCGSLBackupFilter 的唯一职责)。
 */
#pragma once

#include <string>

#include "CCGSLBackupFilter.h" // kRestoreGuidanceRcon / kCredentialBlockedPrefix

namespace ccgsl {
namespace cloud {

// ============================================================================
// 一、恢复完成文案(唯一合成点;UI 只显示)
// ============================================================================

// 状态行(持久可读的那一行)。**必须**含 kRestoreGuidanceRcon。
std::string restoreCompletionStatusText(const std::string& targetServer);

// 完成弹窗正文。**必须**含 kRestoreGuidanceRcon,且保留原来的两条提示。
std::string restoreCompletionDialogBody(const std::string& targetServer);

// ============================================================================
// 二、状态行的"粘性"闸门(安全拒绝不被无关刷新覆盖)
// ============================================================================

// 这次更新是"用户自己的动作"(可以覆盖任何消息),还是"后台刷新"(盖不动安全拒绝)。
enum class StatusOrigin {
    UserAction,        // 用户点了什么 ⇒ 它的结果最相关,允许覆盖粘性消息
    BackgroundRefresh, // 自动/无关的列表刷新 ⇒ 不许盖掉安全拒绝
};

// 按**结构化前缀**判:文案由 credentialBlockedMessage() 合成,前缀是 kCredentialBlockedPrefix。
// 不做中文子串猜测(改一句中文就会静默失效的那种判据不算判据)。
bool isSecurityRejectionText(const std::string& text);

struct StatusGate {
    std::string text;
    bool sticky = false; // 当前这句是"安全拒绝",不许被后台刷新覆盖
};

// 应用一次状态更新。返回 true = 状态真的变了(UI 需要重画)。
// 规则(就这一条,别处不许再判一遍):
//   sticky && origin==BackgroundRefresh && incoming 不是安全拒绝 ⇒ **忽略**(保持原句)
//   其它情况 ⇒ 用 incoming 替换,并按它是不是安全拒绝决定新的 sticky
bool applyStatusUpdate(StatusGate& gate, const std::string& incoming, StatusOrigin origin);

} // namespace cloud
} // namespace ccgsl

using ccgsl::cloud::StatusGate;
using ccgsl::cloud::StatusOrigin;
