#include "pch.h"
#include "CCGSLServerErrorHandler.h"
#include "CCGSLCommon.h"

#include <functional>
#include <map>
#include <regex>
#include <string>
#include <vector>

namespace ccgsl {

namespace {

std::string cleanColorCodes(const std::string& msg)
{
    // Minecraft color codes: &x / §x prefix per segment.
    std::string cleaned;
    bool skipNext = false;
    for (char c : msg) {
        if (skipNext) {
            skipNext = false;
            continue;
        }
        if (c == '&' || c == '\xC2') {
            // '&' always escapes the next char; UTF-8 § is C2 A7.
            skipNext = true;
            continue;
        }
        cleaned.push_back(c);
    }
    return cleaned;
}


struct ErrorRule {
    std::vector<std::string> needles; // 全部命中才匹配
    std::function<std::string(const std::string&)> explain;
};

std::string explainClassVersion(const std::string& msg)
{
    std::string out = "Java 版本不正确，请更换 Java。\n";
    const size_t idx = msg.find("(class file version ");
    if (idx == std::string::npos) {
        return out;
    }
    try {
        const int ver = std::stoi(msg.substr(idx + 20, 2));
        static const std::map<int, std::string> mapping = {
            {52, "Java 8"}, {53, "Java 9"}, {54, "Java 10"}, {55, "Java 11"},
            {56, "Java 12"}, {57, "Java 13"}, {58, "Java 14"}, {59, "Java 15"},
            {60, "Java 16"}, {61, "Java 17"}, {62, "Java 18"}, {63, "Java 19"},
            {64, "Java 20"},
        };
        const auto it = mapping.find(ver);
        if (it != mapping.end()) {
            out += "根据错误报告，推荐使用 " + it->second + "。\n";
        }
    } catch (...) {
    }
    return out;
}

std::string explainUnsupportedJava(const std::string& msg)
{
    std::string out = "该服务器正在使用的 Java 与服务器不兼容。\n";
    const size_t idx = msg.find("Only up to ");
    if (idx != std::string::npos) {
        out += "请使用 " + trim(msg.substr(idx + 11, 7)) + "\n";
    }
    return out;
}

std::string explainJavaMismatch(const std::string& msg)
{
    std::string out = "该服务器正在使用的 Java 与服务器不匹配。\n";
    // "Minecraft 26.1 and newer requires running the server with
    //  Java 25 or above" → 提取要求的 Java 大版本。
    const size_t idx = msg.find("requires running the server with Java");
    if (idx != std::string::npos) {
        const std::string rest = msg.substr(idx + 38);
        const size_t s = rest.find_first_of("0123456789");
        if (s != std::string::npos) {
            size_t e = s;
            while (e < rest.size() && rest[e] >= '0' && rest[e] <= '9') {
                ++e;
            }
            out += "请使用 Java " + rest.substr(s, e - s)
                 + " 或更高版本！（可到「Java 下载」页安装后重新启动）\n";
        }
    }
    return out;
}

std::string explainUnrecognizedVmOption(const std::string& msg)
{
    std::string out = "服务器 JVM 参数有误，请前往服务器管理页修改或删除以下参数: \n";
    const size_t s = msg.find('\'');
    const size_t e = msg.rfind(" '");
    if (s != std::string::npos && e > s) {
        out += msg.substr(s + 1, e - s - 1) + "\n";
    }
    return out;
}

std::string explainPluginLoad(const std::string& msg)
{
    std::string out = "无法加载下列插件:\n";
    const size_t s = msg.find("Could not load '");
    if (s != std::string::npos) {
        const size_t e = msg.find("' ", s + 16);
        if (e > s) {
            out += msg.substr(s + 16, e - s - 16) + "\n";
        }
    }
    return out;
}

std::string explainPluginError(const std::string& msg)
{
    std::string out = "无法加载下列插件:\n";
    const size_t s = msg.find(" '");
    if (s != std::string::npos) {
        const size_t e = msg.find("' ", s + 2);
        if (e > s) {
            out += msg.substr(s + 2, e - s - 2) + "\n";
        }
    }
    return out;
}

std::string explainPluginEnabling(const std::string& msg)
{
    const size_t s = msg.find("enabling ");
    const size_t e = msg.find(" (", s);
    if (s != std::string::npos && e > s) {
        return "在启用 " + msg.substr(s + 9, e - s - 9) + " 时发生了错误\n";
    }
    return std::string();
}

std::string explainModRequires(const std::string& msg)
{
    const std::string cleaned = cleanColorCodes(msg);
    static const std::regex modName("Mod (\\w+) requires");
    static const std::regex preMod("requires (\\w+ \\d+\\.\\d+\\.\\d+)");
    std::smatch mn;
    std::smatch pm;
    if (std::regex_search(cleaned, mn, modName) && std::regex_search(cleaned, pm, preMod)) {
        if (cleaned.find("or above") != std::string::npos) {
            return "*" + mn[1].str() + " 模组出现问题！该模组需要前置 " + pm[1].str()
                 + " 或以上版本！\n";
        }
        return "*" + mn[1].str() + " 模组出现问题！该模组需要前置 " + pm[1].str() + "！\n";
    }
    return std::string();
}

const auto fixed = [](const std::string& text) {
    return [text](const std::string&) { return text; };
};

// 主错误规则(顺序即优先级,首个命中生效)。
const std::vector<ErrorRule>& mainErrorRules()
{
    static const std::vector<ErrorRule> rules = {
        {{"UnsupportedClassVersionError"}, explainClassVersion},
        {{"Unsupported Java detected"}, explainUnsupportedJava},
        {{"requires running the server with"}, explainJavaMismatch},
        {{"OutOfMemoryError"},
         fixed("服务器内存溢出。请检查服务器内存设置，不要超出可用内存，也不要太小。\n")},
        {{"Invalid maximum heap size"},
         [](const std::string& m) { return "服务器最大内存分配有误：\n" + m + "\n"; }},
        {{"Unrecognized VM option"}, explainUnrecognizedVmOption},
        {{"There is insufficient memory for the Java Runtime Environment to continue"},
         fixed("JVM内存分配不足，请尝试增加系统的虚拟内存。\n")},
        {{"进程无法访问"},
         fixed("文件被占用，您的服务器可能多开，请检查任务管理器等。\n")},
        {{"FAILED TO BIND TO PORT"},
         fixed("此服务器使用的端口已被占用，请使用第三方分析软件查找占用进程并解决。\n")},
        {{"Unable to access jarfile"},
         fixed("无法访问 Jar 可执行文件，请检查文件是否存在，或更换服务器核心或名称。\n")},
        {{"加载 Java 代理时出错"},
         fixed("无法访问 Jar 可执行文件，请检查文件是否存在，或更换服务器核心或名称。\n")},
        {{"ArraylndexOutOfBoundsException"},
         fixed("服务器发生数组越界错误，请尝试更换服务端。\n")},
        {{"ClassCastException"},
         fixed("服务器发生类转换异常，请检查 Java 版本是否匹配。\n")},
        {{"could not open", "jvm.cfg"},
         fixed("Java 环境异常，请检查 Java 的安装是否完整，若无法确定原因，请尝试重装Java。\n")},
        {{"Failed to download vanilla jar"},
         fixed("服务器下载原版核心文件失败，请检查网络，必要的情况下请使用代理。\n")},
        {{"Exception in thread \"main\""},
         fixed("服务端给出了如下报错：\nException in thread \"main\"\n请尝试更换 Java 版本或服务端。\n")},
    };
    return rules;
}

// 插件错误规则(与主规则并列的第二组匹配)。
const std::vector<ErrorRule>& pluginErrorRules()
{
    static const std::vector<ErrorRule> rules = {
        {{"Could not load", "plugin"}, explainPluginLoad},
        {{"Error loading plugin"}, explainPluginError},
        {{"Error occurred while enabling "}, explainPluginEnabling},
        {{"Encountered an unexpected exception"},
         fixed("服务器出现意外崩溃，可能是由于模组冲突，请检查您的模组列表。\n"
               "如果使用的是整合包，请使用整合包制作方提供的服务器专用包开服。\n")},
        {{"Mod", "requires"}, explainModRequires},
    };
    return rules;
}

const auto matchRuleSet = [](const std::vector<ErrorRule>& rules, const std::string& msg) {
    for (const auto& rule : rules) {
        bool hit = true;
        for (const auto& needle : rule.needles) {
            if (msg.find(needle) == std::string::npos) {
                hit = false;
                break;
            }
        }
        if (hit) {
            return rule.explain(msg);
        }
    }
    return std::string();
};

} // namespace

std::string CCGSLServerErrorHandler::detect(const std::string& errMsg)
{
    std::string added;
    if (m_lineCount <= 50) {
        m_lineCount += 1;
        added += matchRuleSet(mainErrorRules(), errMsg);
        added += matchRuleSet(pluginErrorRules(), errMsg);
    }
    m_msg += added;
    return added;
}

} // namespace ccgsl
