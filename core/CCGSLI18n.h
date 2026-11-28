/*
 * CCGSL - CoreCreateGameServerLauncher
 * 轻量 i18n:UI 文本以中文原文为 key,en_US 时查表返回英文,查不到回退原文。
 * 语言配置 Software.language(zh_CN / en_US),启动时由 setLanguageFromConfig 读取。
 */
#pragma once

#include <string>
#include <unordered_map>
#include <winrt/base.h>

namespace ccgsl {

// 词条表(中文原文 → 英文译文):供遍历可视树批量替换 XAML 静态文本。
const std::unordered_map<std::wstring, std::wstring>& i18nDict();

// 词条表自检结果(构造时统计)。
// duplicates = 同一个中文 key 出现多次的次数(后出现者被丢弃);
// conflicts  = 这些重复里**译文还不一样**的组数 —— 同一句中文承载两种英文,
//             只有先插入的那条生效,靠人眼几乎不可能发现(历史上积累到 68/45)。
// 两者都应为 0:`--dev-i18n` 就是这么断言的。
struct I18nDictStats {
    int entries = 0;      // 声明了多少条词条
    int uniqueKeys = 0;   // 实际生效的 key 数
    int duplicates = 0;   // 重复 key 次数
    int conflicts = 0;    // 重复且译文不同的次数
};
I18nDictStats i18nStats();

// 按当前语言翻译;en_US 且词条存在时返回英文,否则返回原文(hstring 版,
// 用于 Text/Content 等 XAML 属性直接赋值)。
winrt::hstring tr(const wchar_t* zh);

// std::wstring 版:用于与其他 std::wstring 拼接的场景。
std::wstring trs(const wchar_t* zh);

// 从配置读取当前语言(应用启动时调用一次)。
void setLanguageFromConfig();

// 当前语言代码(zh_CN / en_US)。
std::string currentLanguage();

} // namespace ccgsl
