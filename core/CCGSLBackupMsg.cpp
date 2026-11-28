/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 安全措辞纯逻辑实现(见 CCGSLBackupMsg.h 头部对两条问题的说明)
 */
#include "CCGSLBackupMsg.h"

namespace ccgsl {
namespace cloud {

std::string restoreCompletionStatusText(const std::string& targetServer)
{
    // 与既有文案逐字对齐(改动前是 ui/Pages/CloudSavePageCards.cpp:436 那一句
    // 「已恢复到服务器: <name>」),只**追加**指引,不替换用户的已知信息。
    std::string out = "已恢复到服务器: " + targetServer;
    out += " · ";
    out += kRestoreGuidanceRcon;
    return out;
}

std::string restoreCompletionDialogBody(const std::string& targetServer)
{
    // 原正文(改动前是 ui/Pages/CloudSavePageCards.cpp:437-439)+ 指引。
    // targetServer 目前不用在正文里(标题已经说了"恢复完成"),参数留着是为了将来
    // 要在正文里点名服务器时**不必再开第二个合成函数**(那时两处文案又会漂)。
    (void)targetServer;
    std::string out = "备份已经合并进目标服务器的目录。";
    out += "\n\n";
    out += "提示:恢复只覆盖同名文件,不会删除目标目录里已有的其它文件;"
           "如果该服务器正在运行,建议停止后再启动,让它重新读取存档。";
    out += "\n\n";
    out += kRestoreGuidanceRcon;
    return out;
}

bool isSecurityRejectionText(const std::string& text)
{
    return text.find(kCredentialBlockedPrefix) != std::string::npos;
}

bool applyStatusUpdate(StatusGate& gate, const std::string& incoming, StatusOrigin origin)
{
    if (gate.sticky && origin == StatusOrigin::BackgroundRefresh
        && !isSecurityRejectionText(incoming)) {
        // 安全拒绝 + 无关刷新 ⇒ 不覆盖。为什么不做"超时自清":那条规则需要墙钟,
        // 而"用户下一个动作才清"既不需要时间源,也正好是用户能理解的口径
        // (他做了一件事,状态行换成那件事的结果)。
        return false;
    }
    if (gate.text == incoming && gate.sticky == isSecurityRejectionText(incoming)) {
        return false; // 一字未变:不重画(与上游 SetStatus 的调用频率无关)
    }
    gate.text = incoming;
    gate.sticky = isSecurityRejectionText(incoming);
    return true;
}

} // namespace cloud
} // namespace ccgsl
