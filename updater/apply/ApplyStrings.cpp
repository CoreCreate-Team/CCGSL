// CCGSLApply.exe 的界面文案表(实现,说明见 ApplyStrings.h)。
#include "pch.h"
#include "ApplyStrings.h"

#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace ccgslapply {
namespace {

namespace fs = std::filesystem;

struct Entry {
    const wchar_t* zh;   // 中文原文 = key(与主程序 core/CCGSLI18nDict.cpp 同一口径)
    const wchar_t* en;   // en_US 译文
};

// 本工具**全部面向用户的**文案。顺序照着界面/流程走(窗口标题 → 大标题 → 阶段细节
// → footnote → InfoBar → 按钮 → 失败原因),不按字母排 —— 这张表是给人对着界面核对的。
//
// ⚠ 加条目时:key 必须与调用点的字面量**逐字节相同**(含中英文标点、空格)。
//   写错一个字符不会报错,只会静默回落中文(表现为"en_US 下这一条还是汉字")。
//   静态判据在 scripts/i18n_literal_scan.py 的 [apply-dict-miss] 一节:
//   它把 updater/apply 下每处 tr(L"…")/trf(L"…") 的正文反过来查这张表。
constexpr Entry kEntries[] = {
    // —— 窗口标题 / 大标题(Phase 切换时换的那几行)——
    {L"CCGSL 更新", L"CCGSL Update"},
    {L"正在更新 CCGSL", L"Updating CCGSL"},
    {L"正在替换程序文件", L"Replacing program files"},
    {L"更新完成", L"Update complete"},
    {L"更新未完成", L"Update incomplete"},
    {L"更新失败", L"Update failed"},
    // —— 阶段细节 / footnote ——
    {L"正在准备…", L"Preparing…"},
    {L"更新期间请勿关闭电脑。更新完成后 CCGSL 会自动启动。",
     L"Do not turn off your computer during the update. CCGSL will start automatically when it "
     L"finishes."},
    {L"正在等待 CCGSL 退出…", L"Waiting for CCGSL to exit…"},
    {L"正在等待 CCGSL 退出…(请关闭程序与托盘图标)",
     L"Waiting for CCGSL to exit… (close the app and its tray icon)"},
    {L"正在替换程序文件 {0} / {1}", L"Replacing program files {0} / {1}"},
    {L"正在清理旧版本文件…", L"Removing files left by the previous version…"},
    {L"正在校验…", L"Verifying…"},
    {L"正在启动 CCGSL…", L"Starting CCGSL…"},
    // —— 两个按钮 ——
    {L"打开日志文件夹", L"Open log folder"},
    {L"关闭", L"Close"},
    // —— 「从安装目录直接运行」的提示(运行目录 == 目标目录时弹的 InfoBar)——
    {L"提示", L"Tip"},
    {L"当前是从安装目录直接运行的更新程序。个别正在被占用的文件可能无法替换,"
     L"建议改用软件内的「检查更新」。",
     L"This updater is running directly from the installation folder. Files that are in use may "
     L"not be replaceable; use \"Check for updates\" inside the app instead."},
    // —— 失败原因:detail = 大标题下面那一行;error = InfoBar 正文 ——
    {L"更新包不完整", L"Update package is incomplete"},
    {L"更新包缺少 CCGSL.exe,请重新下载完整安装包。",
     L"The update package is missing CCGSL.exe. Please download the full package again."},
    {L"找不到安装目录", L"Installation folder not found"},
    {L"找不到安装目录,请重新下载完整安装包解压到空目录。",
     L"The installation folder was not found. Please download the full package again and extract "
     L"it to an empty folder."},
    {L"更新已中止", L"Update aborted"},
    {L"CCGSL 或更新程序仍在运行。请完全退出 CCGSL(含托盘图标)后重试。",
     L"CCGSL or the updater is still running. Fully exit CCGSL (including its tray icon), then try "
     L"again."},
    {L"以下文件替换失败:\n{0}\n{1}", L"These files could not be replaced:\n{0}\n{1}"},
    {L"请关闭杀毒软件后重试;若仍失败,请重新下载完整安装包解压到空目录。",
     L"Turn off your antivirus and try again; if it still fails, please download the full package "
     L"again and extract it to an empty folder."},
    {L"更新校验失败", L"Update verification failed"},
    {L"校验失败({0})。请重新下载完整安装包,解压到空目录使用。",
     L"Verification failed ({0}). Please download the full package again and extract it to an "
     L"empty folder."},
    {L"缺少 {0}", L"Missing {0}"},
    {L"文件大小不符 {0}", L"Size mismatch: {0}"},
    {L"启动失败", L"Could not start"},
    {L"更新已完成,但启动新版本失败。请手动运行安装目录里的 CCGSL.exe。",
     L"The update finished, but the new version could not be started. Please run CCGSL.exe in the "
     L"installation folder manually."},
};

// 当前语言。只在启动时(建线程之前)写一次,之后全进程只读 ——
// 因此 ApplyCore.cpp 的工作线程读它不需要加锁。
std::wstring g_lang = L"zh_CN";

const Entry* findEntry(const std::wstring& zh)
{
    for (const Entry& e : kEntries) {
        if (zh == e.zh) {
            return &e;
        }
    }
    return nullptr;
}

// 把整句模板里的 {0}/{1} 换成实参。**只换第一次出现**:模板里每个占位符只用一次,
// 也只该用一次(用两次是模板作者的错,不是这里的锅)。
void substitute(std::wstring& s, const wchar_t* token, const std::wstring& value)
{
    const size_t at = s.find(token);
    if (at == std::wstring::npos) {
        return;
    }
    s.replace(at, std::wcslen(token), value);
}

// 从 CCGSL_Config.json 的正文里取 Software.language 的值。
//
// 为什么是"找键名 + 跳到冒号"这种朴素扫描,而不是引 JSON 库:
//   与 apply/ApplyCore.cpp::readThemeMode() 读**同一个文件**用的是同一套办法。
//   CCGSLApply 这个工程刻意不依赖 nlohmann(为了一行配置把一个 JSON 库拉进一个
//   400 KB 的更新执行体不划算);而且它读的是主程序自己写出来的文件,格式稳定。
// ⚠ 边界(如实写下来):取**第一个** "language" 键。配置里只有 Software.language
//   一个 language 键(见 core/CCGSLConfigDefaults.cpp:67)。
std::wstring languageFromConfigText(const std::string& s)
{
    const size_t p = s.find("\"language\"");
    if (p == std::string::npos) {
        return std::wstring();
    }
    size_t i = p + 10;   // 跳过 "\"language\""
    while (i < s.size() && s[i] != ':') {
        ++i;
    }
    if (i >= s.size()) {
        return std::wstring();
    }
    ++i;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
        ++i;
    }
    if (i >= s.size() || s[i] != '"') {
        return std::wstring();
    }
    ++i;
    std::string v;
    while (i < s.size() && s[i] != '"') {
        v.push_back(s[i]);
        ++i;
    }
    // 语言码是 ASCII:逐字节加宽即可(没必要引 WideCharToMultiByte)。
    return std::wstring(v.begin(), v.end());
}

// 某个目录下的 CCGSL\CCGSL_Config.json 里的 Software.language;读不到返回空串。
std::wstring languageFromDir(const std::wstring& dir)
{
    if (dir.empty()) {
        return std::wstring();
    }
    std::wstring path = dir;
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    path += L"\\CCGSL\\CCGSL_Config.json";
    std::ifstream f(fs::path(path), std::ios::binary);
    if (!f) {
        return std::wstring();
    }
    const std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return languageFromConfigText(s);
}

// 本程序自己所在目录(无末尾分隔符)。
std::wstring ownDir()
{
    wchar_t mod[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, mod, MAX_PATH) == 0) {
        return std::wstring();
    }
    std::wstring dir(mod);
    const size_t p = dir.find_last_of(L"\\/");
    return (p == std::wstring::npos) ? std::wstring() : dir.substr(0, p);
}

} // namespace

void setLanguage(const std::wstring& lang)
{
    g_lang = (lang == L"en_US") ? L"en_US" : L"zh_CN";
}

void setLanguageFromConfig(const std::wstring& target)
{
    std::wstring lang = languageFromDir(target);
    if (lang.empty()) {
        // 兜底:本程序自己所在目录。**只在安装目录那边读不到时**才用得上 ——
        // 真实的那个场景就是「找不到安装目录」:目标目录不存在(被移走/删掉),
        // initLog 连 CCGSL\Logs 都建不出来,自然也没有 CCGSL_Config.json,
        // 于是 en_US 用户会看到一条中文报错(实测就是这么发现的)。
        // 正常流程里本程序在 <target>\.update\new\,那儿没有配置 ⇒ 这一兜底不生效,
        // 语言仍然只由安装目录决定;从安装目录直接双击运行时两边是同一个目录,
        // 也等于没有变化。
        lang = languageFromDir(ownDir());
    }
    if (!lang.empty()) {
        setLanguage(lang);
    }
}

const wchar_t* language()
{
    return g_lang.c_str();
}

std::wstring tr(const wchar_t* zh)
{
    if (zh == nullptr) {
        return std::wstring();
    }
    if (g_lang != L"en_US") {
        return zh;
    }
    if (const Entry* e = findEntry(zh)) {
        return e->en;
    }
    return zh;
}

std::wstring trf(const wchar_t* zh, const std::wstring& a0)
{
    std::wstring s = tr(zh);
    substitute(s, L"{0}", a0);
    return s;
}

std::wstring trf(const wchar_t* zh, const std::wstring& a0, const std::wstring& a1)
{
    std::wstring s = tr(zh);
    substitute(s, L"{0}", a0);
    substitute(s, L"{1}", a1);
    return s;
}

} // namespace ccgslapply
