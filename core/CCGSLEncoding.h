/*
 * CCGSL - CoreCreateGameServerLauncher
 * F-76:从 core/CCGSLCommon.h 按变更轴拆出的「编码转换 + UTF-8 路径助手」。
 * 这一簇只关心字节/宽字符/路径的表示,不含任何业务知识。
 */
#pragma once

#include <string>
#include <filesystem>

namespace ccgsl {

// --- encoding helpers -----------------------------------------------------
// 宽窄转换一律走 UTF-8。utf8ToWide/wideToUtf8 是「宽容」版本:输入不是合法
// UTF-8(例如旧配置/第三方工具写入的 GBK 路径)时回退按 CP_ACP 解释一次,
// 并在 lastEncodingError() 里留下中文诊断,绝不静默返回空串。
std::wstring utf8ToWide(const std::string& s);
std::string wideToUtf8(const std::wstring& s);
std::wstring decodeServerOutput(const std::string& data, const std::string& encoding);

// 「严格」版本:失败时保持 out 不变、返回 false 并填充中文 error,
// 不会返回半成品,便于调用方给出明确提示。
bool utf8ToWideChecked(const std::string& s, std::wstring& out, std::string& error);
bool wideToUtf8Checked(const std::wstring& s, std::string& out, std::string& error);
// 最近一次转换失败的中文诊断(空 = 上次转换成功)。线程局部,可随时读取。
const std::string& lastEncodingError();
void clearEncodingError();

// --- UTF-8 路径助手(全仓库唯一入口)----------------------------------------
// 约定:进程内部所有路径一律是 UTF-8 std::string。禁止把 UTF-8 std::string
// 直接交给 std::filesystem(它按 CP_ACP 解释窄字符,中文路径在中文系统上
// 会被解析成乱码路径);也禁止用 path::string()/generic_string() 取窄路径
// (它按 CP_ACP 反向窄化,非 ANSI 可表示的字符会抛
// "No mapping for the Unicode character..." 或被替换成 '?')。
std::filesystem::path fsPath(const std::string& utf8Path);
std::string fsPathUtf8(const std::filesystem::path& p);
// 目录项文件名(UTF-8):server 目录名、核心 jar 名、steam 安装目录名等。
std::string fsFileNameUtf8(const std::filesystem::path& p);

} // namespace ccgsl
