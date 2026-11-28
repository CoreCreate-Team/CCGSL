// CCGSLApply.exe 的界面文案表(**只含本工具自己那几十条**)。
//
// 为什么单独一张表、而不是把主程序 core/CCGSLI18nDict.cpp 的词表搬过来:
//   CCGSLApply.exe 是**独立进程**、也是**独立工程**(updater/apply/CCGSLApply.vcxproj):
//   它不编译主程序的任何 TU(整个工程只有 pch.cpp / ApplyCore.cpp / ApplyApp.xaml.cpp),
//   把主程序那张 999 条词表搬进来 = 给这个 400 KB 的小工具再挂一份 1000 条的常量数据,
//   而那 999 条里 990 多条它一辈子用不到。所以这里只有它真的会显示的条目。
//
// 语言从哪来(与主程序**同一个来源、同一个键**):
//   <target>\CCGSL\CCGSL_Config.json 的 Software.language("zh_CN" / "en_US")。
//   键名与归一化口径见 core/CCGSLConfigDefaults.cpp:67(默认 "zh_CN")与
//   core/CCGSLI18n.cpp:66-68(不是 "en_US" 一律当 "zh_CN")。读不到 = 中文。
//
// 三条口径(写下来,免得下一个人误会):
//   1. **日志不跟界面语言**。ApplyCore.cpp 里所有 logLine(...) 一律保持中文,不经本表。
//      与主程序同一条口径(台账第十七轮 §④:`coreFlavorLabel()` 的返回值还被日志用,
//      所以只在界面入口替换)。日志是给排查问题的人看的,不是界面。
//   2. 中文原文即 key,查不到返回**原文** —— 与主程序 tr() 同一口径:漏加词条时
//      表现为"显示中文",而不是"显示空白/空指针"。
//   3. 整句入库,参数用 {0}/{1} 占位(不拼半句),译文才能整句调整语序。
#pragma once

#include <string>

namespace ccgslapply {

// 按主程序配置设定界面语言。target = 安装目录(其下有 CCGSL\CCGSL_Config.json)。
// 安装目录读不到时**再试本程序自己所在目录**(只对「找不到安装目录」那条有意义:
// 那时目标目录不存在,配置自然也读不到);两处都读不到 / 没这个键 / 值不是 "en_US"
// ⇒ 一律回落 zh_CN(默认中文)。
void setLanguageFromConfig(const std::wstring& target);

// 直接设定(显式覆盖用):只认 "en_US",其余当 zh_CN。
void setLanguage(const std::wstring& lang);

// 当前语言代码("zh_CN" / "en_US")。
const wchar_t* language();

// 查表:en_US 且表里有译文 ⇒ 英文;否则返回中文原文。
std::wstring tr(const wchar_t* zh);

// 同上,并把整句模板里的 {0}(/ {1})换成实参。
std::wstring trf(const wchar_t* zh, const std::wstring& a0);
std::wstring trf(const wchar_t* zh, const std::wstring& a0, const std::wstring& a1);

} // namespace ccgslapply
