#include "pch.h"
#include "CCGSLCoreProfile.h"

#include "CCGSLCommon.h"
#include "CCGSLCoreRules.h"

#include <algorithm>
#include <filesystem>

namespace ccgsl {

std::string coreFlavorLabel(CoreFlavor flavor, CoreEdition edition)
{
    switch (flavor) {
    case CoreFlavor::Vanilla: return "Java 原版";
    case CoreFlavor::Plugin: return "Java 插件端";
    case CoreFlavor::Modded: return "Java 模组端";
    case CoreFlavor::Hybrid: return "混合端(模组+插件)";
    case CoreFlavor::ProxyServer: return "代理端(不承载世界)";
    case CoreFlavor::BedrockNative: return "基岩版(官方 BDS)";
    case CoreFlavor::BedrockJava: return "基岩版(Nukkit 系 / 需 Java)";
    case CoreFlavor::BedrockPhp: return "基岩版(PocketMine / PHP)";
    case CoreFlavor::Steam: return "Steam 服务端";
    case CoreFlavor::Unknown:
    default:
        return edition == CoreEdition::Bedrock ? "基岩版" : "Java 服务端";
    }
}

namespace {

// 分型分支 → CoreProfile 字段(单一映射:分支定义在 core/CCGSLCoreRules.h,
// 名字规则的 family/typeKey 也在那张表里)。改前这段 switch 的每个分支都自己
// 写一遍 needsEula/passNoGui/stopCommand,漏一处就是"代理端被当成服务端门禁"。
void applyCoreCategory(CoreProfile& p, CoreNameCategory category)
{
    switch (category) {
    case CoreNameCategory::Steam:
        p.flavor = CoreFlavor::Steam;
        p.needsEula = false;
        p.passNoGui = false;
        break;
    case CoreNameCategory::BedrockNative:
        p.edition = CoreEdition::Bedrock;
        p.runtime = CoreRuntime::Native;
        p.flavor = CoreFlavor::BedrockNative;
        p.needsEula = false;
        p.passNoGui = false;
        break;
    case CoreNameCategory::BedrockPhp:
        p.edition = CoreEdition::Bedrock;
        p.runtime = CoreRuntime::Php;
        p.flavor = CoreFlavor::BedrockPhp;
        p.needsEula = false;
        p.passNoGui = false;
        break;
    case CoreNameCategory::BedrockJava:
        p.edition = CoreEdition::Bedrock;
        p.runtime = CoreRuntime::Java;
        p.flavor = CoreFlavor::BedrockJava;
        p.needsEula = false;
        p.passNoGui = false;
        break;
    case CoreNameCategory::Proxy:
        p.role = CoreRole::Proxy;
        p.flavor = CoreFlavor::ProxyServer;
        p.needsEula = false;   // 代理端没有 eula.txt:不得当服务端门禁(否则直接拒绝启动)
        p.passNoGui = false;   // 代理端不接受 nogui
        p.stopCommand = "end";
        break;
    case CoreNameCategory::Hybrid:
        p.flavor = CoreFlavor::Hybrid;
        break;
    case CoreNameCategory::Modded:
        p.flavor = CoreFlavor::Modded;
        break;
    case CoreNameCategory::Plugin:
        p.flavor = CoreFlavor::Plugin;
        break;
    case CoreNameCategory::Vanilla:
        p.flavor = CoreFlavor::Vanilla;
        break;
    }
}

} // namespace

CoreProfile coreProfileFor(const std::string& nameOrType, const std::string& serverType)
{
    CoreProfile p;
    const std::string f = toLower(trim(nameOrType));
    const std::string st = toLower(trim(serverType));

    const auto finish = [&](CoreProfile& q) {
        q.label = coreFlavorLabel(q.flavor, q.edition);
        return q;
    };

    // ---- server_type 优先(创建时写入的判定,比文件名可靠)----
    // 这里只做"server_type 字符串 → 分支"的转发,字段填充走 applyCoreCategory。
    if (st == "steam") {
        applyCoreCategory(p, CoreNameCategory::Steam);
        p.family = "steam";
        return finish(p);
    }
    if (st == "bedrock") {
        // 基岩版官方 BDS:原生可执行程序,不用 Java、没有 eula.txt。
        applyCoreCategory(p, CoreNameCategory::BedrockNative);
        p.family = "bedrock";
        return finish(p);
    }
    if (st == "proxy" || st == "velocity" || st == "bungeecord" || st == "waterfall") {
        applyCoreCategory(p, CoreNameCategory::Proxy);
        p.family = st == "velocity" ? "velocity" : "bungeecord";
        // Velocity 的关闭命令是 shutdown(其余代理端是 end)。
        p.stopCommand = (p.family == "velocity") ? "shutdown" : "end";
        return finish(p);
    }
    if (st == "nukkit" || st == "pocketmine") {
        applyCoreCategory(p, st == "pocketmine" ? CoreNameCategory::BedrockPhp
                                                : CoreNameCategory::BedrockJava);
        p.family = st;
        return finish(p);
    }
    if (st == "hybrid") {
        applyCoreCategory(p, CoreNameCategory::Hybrid);
        p.family = "hybrid";
        return finish(p);
    }
    if (st == "forge" || st == "neoforge" || st == "fabric" || st == "quilt") {
        applyCoreCategory(p, CoreNameCategory::Modded);
        p.family = st;
        return finish(p);
    }
    if (st == "leaf") {
        applyCoreCategory(p, CoreNameCategory::Plugin);
        p.family = "plugin";
        return finish(p);
    }

    // ---- 按名字/文件名判定:顺序与 family 结果全部来自单一规则表 ----
    const CoreNameRule* rule = matchCoreNameRule(f);
    if (rule == nullptr) {
        // 未识别:按普通 Java 服务端(与改造前一致,不让既有服务器启动不了)。
        return finish(p);
    }
    applyCoreCategory(p, rule->category);
    p.family = rule->family;
    // Velocity 单点差异:表里 Proxy 分支统一 end,velocity 用 shutdown。
    if (p.family == "velocity") {
        p.stopCommand = "shutdown";
    }
    return finish(p);
}

std::vector<std::wstring> buildPocketMineCommand(const std::string& serverDir,
                                                 const std::string& coreFileName,
                                                 std::string* errorOut)
{
    namespace fs = std::filesystem;
    const auto setError = [&](const std::string& text) {
        if (errorOut) {
            *errorOut = text;
        }
        return std::vector<std::wstring>();
    };
    std::error_code ec;
    const fs::path root = fs::path(utf8ToWide(serverDir));
    if (!fs::exists(root, ec)) {
        return setError("服务器目录不存在");
    }
    // Windows 版 PocketMine 自带 PHP;不同版本放的位置不一样,逐个找。
    // 只列 **Windows 可执行** 布局:曾经把 Linux 版布局(bin\php\php、
    // bin/php7/bin/php)也写进候选表,循环会先命中它们并返回一个 Windows 上
    // 跑不起来的命令 —— 下面"这个包是 Linux 版"的诊断因此永远不可达,用户
    // 只会看到 php.exe is not recognized 之类的启动失败。
    const wchar_t* kPhpCandidates[] = {
        L"bin\\php\\php.exe", L"bin\\php7\\php.exe", L"php\\php.exe",
    };
    for (const wchar_t* rel : kPhpCandidates) {
        const fs::path candidate = root / rel;
        if (fs::exists(candidate, ec)) {
            std::vector<std::wstring> cmd;
            cmd.push_back(candidate.wstring());
            const std::string low = toLower(coreFileName);
            if (low.size() > 5 && low.substr(low.size() - 5) == ".phar") {
                cmd.push_back((root / utf8ToWide(coreFileName)).wstring());
            }
            return cmd;
        }
    }
    // 包里带 Linux 版 PHP(被镜像当作通用包发布):明确说清楚,别让用户对着
    // "Java 不存在/启动失败"猜。
    if (fs::exists(root / L"bin/php7/bin/php", ec) || fs::exists(root / L"bin/php/php", ec)) {
        return setError("这个 PocketMine 包是 Linux 版(自带的是 Linux 版 PHP),"
                        "Windows 上无法运行。请改用 PocketMine-MP 官方 Windows 版"
                        "(自带 bin\\php\\php.exe),或把服务器核心换成包内的 start.cmd。");
    }
    // 包里只有启动脚本时,交给 .bat/.cmd 通用分支处理(核心文件本身是脚本)。
    if (fs::exists(root / L"start.cmd", ec) || fs::exists(root / L"start.bat", ec)) {
        return setError("请把服务器核心改为包内的 start.cmd(该 PocketMine 包没有可用的 PHP 解释器,"
                        "只带启动脚本)。");
    }
    return setError("PocketMine 需要 PHP 解释器:包内未找到 bin\\php\\php.exe,"
                    "请下载 PocketMine-MP 官方 Windows 版。");
}

namespace {

// 分型标签是**应用内置文案**(唯一调用点是下载页卡片),所以英文模式走词条表、
// 未命中回退中文 —— 与 ui/Pages/DownloadPageDetail.h 的 coreDescriptionZh 同一口径。
//
// 为什么不直接把 coreFlavorLabel() 改成走词条表:那一个的返回值还被**日志**用
// (core/CCGSLServerProcessStart.cpp「服务端分型: …」),日志内容不该跟着界面语言变。
//
// F-233(第十七轮):这一类是扫描器**按构造报不到**的 —— 调用点
// `familyTb.Text(H(familyLabel))` 里没有任何中文字面量,中文在函数体里 `return`。
// 实测证据:en_US 探针的下载页 dump 里 12 条卡片标签是中文(其余 28 条 .xaml
// 静态文本反而早就是英文),而 `scripts/i18n_literal_scan.py` 一条都没报。
std::string familyLabelText(const std::string& zh)
{
    return ccgsl::wideToUtf8(ccgsl::trs(ccgsl::utf8ToWide(zh).c_str()));
}

} // namespace

std::string coreFamilyLabel(const std::string& coreName, const std::string& mirrorTag)
{
    const std::string tag = toLower(trim(mirrorTag));
    const CoreProfile p = coreProfileFor(coreName);

    // 名字能判定的,以名字为准(基岩版/代理端/混合端必须显式区分出来)。
    if (p.flavor != CoreFlavor::Unknown) {
        return familyLabelText(p.label);
    }
    // 名字判定不出来时,用镜像给的 tag。
    if (tag == "bedrock") {
        return familyLabelText("基岩版");
    }
    if (tag == "proxy") {
        return familyLabelText("代理端(不承载世界)");
    }
    if (tag == "mod") {
        return familyLabelText("Java 模组/混合端");
    }
    if (tag == "pure") {
        return familyLabelText("Java 插件端");
    }
    if (tag == "vanilla") {
        return familyLabelText("Java 原版");
    }
    return familyLabelText("Java 服务端");
}

} // namespace ccgsl
