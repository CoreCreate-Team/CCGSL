/*
 * CCGSL - CoreCreateGameServerLauncher
 * 更新日志(更新完成后的首次启动展示):
 *   检查更新时取发行说明正文 → 应用更新前写入 CCGSL/pending-changelog.json →
 *   更新器替换文件并重启 → 首启读回,版本与当前程序一致且没展示过才弹一次。
 * 只认自己写下的这个文件:更新失败/回退时版本对不上,首启直接跳过(不弹空窗)。
 */
#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace ccgsl {

// 发行版 JSON → 更新说明纯文本:正文优先 body(Markdown),
// 接口只给 body_html 时转纯文本;都没有则返回空串。
std::string changelogFromReleaseJson(const nlohmann::json& release);

// HTML → 纯文本:去注释/脚本/样式与标签,块级标签转换行,常见实体还原。
std::string htmlToPlainText(const std::string& html);

// 抓取侧净化:HTML 转换 + 去 Markdown 装饰符 + 压缩空行 + 按字符上限截断。
// 只在拿到原始正文时调用一次 —— 结果里可能含 '<'、'>'(由实体还原而来),
// 重复调用会把它们当标签吃掉。
std::string normalizeChangelog(const std::string& raw, size_t maxChars);

// 展示侧裁剪:只做长度截断与非法字符清理,不再做 Markdown/HTML 转换。
// truncated 非空时回填是否发生了截断(供界面追加"内容较长"的说明)。
std::string clampChangelogForDisplay(const std::string& text, size_t maxChars,
                                     bool* truncated = nullptr);

// 待展示的更新日志。
struct PendingChangelog
{
    bool found = false;             // 文件存在且解析成功
    bool forCurrentVersion = false; // version == 当前程序版本(即确实刚更新到这一版)
    std::string version;            // 对应的版本号
    std::string changelog;          // 纯文本正文
    std::string error;              // 失败原因(只写日志,不展示给用户)
};

std::string pendingChangelogPath();

// 写入待展示日志(应用更新开始前调用)。版本或正文为空视为没有说明,返回 false。
bool writePendingChangelog(const std::string& version, const std::string& changelog);

// 读回待展示日志。文件不存在/JSON 损坏/读取异常都返回 found=false + error,
// 绝不抛异常(启动路径上的异常会终结进程)。
PendingChangelog readPendingChangelog();

// 删除待展示文件(展示完或确认不再需要时调用)。
void clearPendingChangelog();

// 已展示过的版本号(配置 Other/lastShownChangelogVersion)。
std::string lastShownChangelogVersion();

// 记下已展示版本并删除待展示文件(弹窗关闭后调用,保证只弹一次)。
void markChangelogShown(const std::string& version);

// 首启展示决策(纯逻辑、不碰 UI:无头自测要能逐个分支覆盖)。
enum class ChangelogDecision
{
    Show,            // 有正文、版本匹配、没展示过:该弹窗
    NoRecord,        // 没有待展示文件(常规启动)
    Corrupt,         // 文件损坏/读取异常
    Empty,           // 正文为空
    VersionMismatch, // 版本对不上(更新失败/回退)
    AlreadyShown,    // 这一版已经展示过
};

const char* changelogDecisionName(ChangelogDecision decision);

struct ChangelogDisplay
{
    ChangelogDecision decision = ChangelogDecision::NoRecord;
    std::string version; // Show 时有效
    std::string text;    // Show 时有效(已按上限裁剪)
    std::string detail;  // 只写日志:损坏原因 / 版本号
    bool truncated = false;
};

// 判断这次启动要不要展示更新日志。除 Show 外的分支都会顺手清掉待展示记录
// (留着只会每次启动重复读同一个文件、重复写同一条日志);Show 时保留文件,
// 等弹窗关闭后由 markChangelogShown 记账并删除。
ChangelogDisplay takePendingChangelogForDisplay(size_t maxChars);

} // namespace ccgsl
