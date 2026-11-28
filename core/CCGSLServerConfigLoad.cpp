/*
 * CCGSL - CoreCreateGameServerLauncher
 * 每服务器配置的读取回退判定(缺口修复)。设计与纪律见头文件。
 */
#include "CCGSLServerConfigLoad.h"

namespace ccgsl {
namespace cloud {

namespace {

// 一份"磁盘原文"的解析结果。空串 = 文件不存在(**不是**损坏)。
struct TextProbe {
    bool absent = true;    // 原文为空
    bool parsed = false;   // 解析成对象成功
    ccgsl::json value = ccgsl::json::object();
    std::string why;       // 损坏原因(parsed=false 且 !absent 时非空)
};

TextProbe probeText(const std::string& text)
{
    TextProbe p;
    if (text.empty()) {
        return p;
    }
    p.absent = false;
    try {
        ccgsl::json parsed = ccgsl::json::parse(text);
        if (parsed.is_object()) {
            p.parsed = true;
            p.value = parsed;
            return p;
        }
        p.why = "JSON 根不是对象";
        return p;
    } catch (const ccgsl::json::parse_error& e) {
        // Never echo a malformed config through parse_error::what(). Only its
        // numeric byte position may reach the status line or audit log.
        p.why = std::string("解析失败(非法 JSON 或半截文件):位置 byte=") + std::to_string(e.byte);
        return p;
    } catch (const std::exception&) {
        p.why = "解析失败(非法 JSON 或半截文件):无法确定位置";
        return p;
    }
}

} // namespace

std::string unreadableConfigNotice(const std::string& displayPath, const std::string& why)
{
    // 这句话要同时说清三件事(用户看不到别的地方会说):
    //   ① 哪一份配置读不出来;② 当前屏幕上这份是**回退拷贝**(不是你的文件);
    //   ③ 不会写回磁盘(所以你在界面上改什么都不会覆盖原文件)。
    std::string s = "这份配置读不出来(";
    s += displayPath.empty() ? std::string("serverconfig/<name>/CCGSLServerConfig.json")
                             : displayPath;
    s += ")";
    if (!why.empty()) {
        s += ":" + why;
    }
    s += ";当前显示的是一份**回退拷贝**(全局服务器列表里的同名条目),不会写回磁盘";
    return s;
}

ServerConfigLoad resolveServerConfigLoad(const std::string& perServerText,
                                         const std::string& legacyPerServerText,
                                         const std::string& serverDirText,
                                         const ccgsl::json& globalEntry,
                                         const std::string& displayPath)
{
    ServerConfigLoad out;
    struct Candidate {
        const std::string* text;
        const char* source;
    };
    const Candidate candidates[] = {
        { &perServerText, "per_server" },
        { &legacyPerServerText, "legacy_dir" },
        { &serverDirText, "server_dir" },
    };
    std::string firstWhy;
    bool sawDamaged = false;
    for (const Candidate& c : candidates) {
        const TextProbe p = probeText(*c.text);
        if (p.parsed) {
            out.cfg = p.value;
            out.diskReadable = true;
            out.fallbackUsed = false;
            out.allowWriteBack = true;
            out.source = c.source;
            return out; // 与历史行为一致:第一份能用的磁盘配置赢
        }
        if (!p.absent) {
            sawDamaged = true;
            if (firstWhy.empty()) {
                firstWhy = p.why;
            }
        }
    }
    // 磁盘上没有一份能用的 ⇒ 回退到全局列表里的同一份拷贝(**保留回退**:
    // 配置损坏时应用不能直接不可用;变的是"说出来 + 不回写")。
    if (globalEntry.is_object() && !globalEntry.empty()) {
        out.cfg = globalEntry;
        out.fallbackUsed = true;
        out.diskReadable = false;
        // ★ 关键:回退内容**不许**写回磁盘。否则下一次保存就把用户那份(损坏但可能
        //   还有救的)文件覆盖成回退拷贝 —— 静默的数据丢失。
        out.allowWriteBack = false;
        out.source = "global_list";
        out.detail = unreadableConfigNotice(displayPath, sawDamaged ? firstWhy : std::string());
        return out;
    }
    // 连回退都没有:空配置(调用方按"读不到配置"处理)。损坏过 ⇒ 同样禁止回写。
    out.cfg = ccgsl::json::object();
    out.diskReadable = false;
    out.fallbackUsed = false;
    out.allowWriteBack = !sawDamaged;
    out.source = "empty";
    if (sawDamaged) {
        out.detail = unreadableConfigNotice(displayPath, firstWhy);
    }
    return out;
}

} // namespace cloud
} // namespace ccgsl
