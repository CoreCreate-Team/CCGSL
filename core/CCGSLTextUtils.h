/*
 * CCGSL - CoreCreateGameServerLauncher
 * F-76:从 core/CCGSLCommon.h 按变更轴拆出的「字符串工具 + 显示文本
 * 净化/格式化 + key=value 解析」。纯文本层,不碰 Win32、不碰业务表。
 */
#pragma once

#include <string>
#include <vector>
#include <map>
#include <utility>
#include <cstddef>

namespace ccgsl {

// --- string helpers -------------------------------------------------------
std::string toLower(std::string s);
bool iequals(const std::string& a, const std::string& b);
std::string trim(const std::string& s);
std::vector<std::string> splitLines(const std::string& s);
bool startsWith(const std::string& s, const std::string& prefix);
bool endsWith(const std::string& s, const std::string& suffix);

// 字节数人性化格式(单一实现:DownloadPage/IconUtils/Steam 服务共用)。
// 例:humanBytes(48234496) -> "46.0 MB";<=0 返回空串。
std::string humanBytes(double bytes);

// URL 百分号编码(单一实现:AiClient/McSearch/McpServer 共用):
// 保留 alnum 与 -_.~,其余按 UTF-8 字节 %XX 编码(空格为 %20)。
std::string urlEncode(const std::string& s);

// 任意字节序列 → 合法 UTF-8(单一实现:Agent 边界与 MCP 工具结果共用):
// 非法序列整体替换为 U+FFFD,防止第三方 GBK 字节让 nlohmann dump 抛
// type_error.316。
std::string sanitizeUtf8(const std::string& s);

// 按 UTF-8 字符边界截断(单一实现:MC 搜索描述、Agent 工具结果/旧思考、
// 技能文件正文、净化后的文件名共用):返回不超过 maxBytes 字节、且不以续
// 字节结尾的前缀;不追加省略号,需要提示文案由调用方自己加。
std::string utf8Truncate(const std::string& s, size_t maxBytes);

// 镜像/接口返回的显示文本净化 + 按字符边界截断(单一实现:下载页卡片共用):
// sanitizeUtf8 之后再剔掉 UTF-16 代理对区(U+D800–U+DFFF —— 某些服务端把
// 截断的 emoji 直接塞进 JSON,换到 hstring/XAML 文本会得到乱码或异常),
// 最后按 maxChars 个字符截断(绝不切断多字节序列,避免 nlohmann dump 抛
// type_error.316,与 ccgsl::utf8Truncate 同一约定)。
std::string sanitizeUiText(const std::string& s, size_t maxChars);

// 日志级别(F-546):原先全仓用裸 int 0/1/2/3/4 编码 —— 级别表、控制台着色、
// 编辑器高亮取色各自 switch 同一套数字,没有任何共享类型,改一处忘一处不报错。
// 现在是一个共享枚举(取值刻意与历史数字一一对应,便于核对)。
enum class LogLevel
{
    None = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
    Debug = 4,
};

// 日志行 → 级别(单一实现:控制台着色等共用级别分类;子串关键字匹配)。
LogLevel logLevelForLine(const std::wstring& line);

// 服务器/文件名净化(单一实现:新建/AI 开服/下载队列/基岩校验共用):
// 剔除控制字符,Windows 非法文件名字符 <>"|?*:/\ 替换为 '_',
// 去尾随空格/点,结果为空用 fallback,超 maxLen 截断。
std::string sanitizeFileName(const std::string& name, size_t maxLen,
                             const std::string& fallback);

// Windows 文件名非法字符检查(单一实现:「拒绝式」校验用,如基岩版创建)。
bool hasIllegalFileNameChars(const std::string& name);

// Java 下拉项显示标签(单一实现:新建页与服务器设置页共用):
// path + "  (Java <version>)"(version 为空时仅 path)。
std::string javaDisplayLabel(const std::string& path, const std::string& version);

// server.properties 风格 key=value 解析(单一实现:备份/基岩/Fabric/MCP/
// 端口提示共用):# 注释与空行跳过,key/value 去空白,重复 key 后者覆盖。
std::map<std::string, std::string> parseKeyValueLines(const std::string& content);

// 同一规则,但**保留文件中的出现顺序**(供"按行渲染配置项"的页面用:
// ServerOverviewPage 的配置总览原来自己抄了一遍同样的循环,而且那份副本是
// 按文件顺序建行的 —— 换用 map 会变成按 key 排序,那是没被要求的可见变化)。
// 重复 key 两条都保留(后出现的那条在 map 视图里胜出,与上面一致);
// key 为空的条目在两处都不产出。parseKeyValueLines 就是它的 map 视图。
std::vector<std::pair<std::string, std::string>> parseKeyValueLinesOrdered(
    const std::string& content);

} // namespace ccgsl
