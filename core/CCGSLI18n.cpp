#include "pch.h"
#include "core/CCGSLI18n.h"

#include "core/CCGSLI18nDict.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLLogger.h"

#include <unordered_map>

namespace ccgsl {
namespace {
std::string g_lang = "zh_CN";

I18nDictStats g_dictStats;

// 从词条序列显式构造词条表:语义与"直接初始化 std::unordered_map"
// 完全一致(**先插入者胜**),但能把被丢弃的重复键数出来 —— 以前这里是一个
// 裸的初始化列表,重复键静默消失,只能靠人工比对才发现。
// F-159:填表的 879 条数据搬到了 CCGSLI18nDict.cpp(见那里的分片说明);
// 这里的"先插入者胜"依赖 dictItems() 保持原顺序。
std::unordered_map<std::wstring, std::wstring> makeDict(
    const std::vector<std::pair<std::wstring, std::wstring>>& items)
{
    std::unordered_map<std::wstring, std::wstring> d;
    d.reserve(items.size() * 2);
    for (const auto& it : items) {
        const auto r = d.emplace(it.first, it.second);
        if (!r.second) {
            ++g_dictStats.duplicates;
            if (r.first->second != it.second) {
                ++g_dictStats.conflicts;
            }
        }
    }
    g_dictStats.entries = static_cast<int>(items.size());
    g_dictStats.uniqueKeys = static_cast<int>(d.size());
    return d;
}

const std::unordered_map<std::wstring, std::wstring>& dict()
{
    static const std::unordered_map<std::wstring, std::wstring> d = makeDict(i18ndetail::dictItems());
    return d;
}
} // namespace

winrt::hstring tr(const wchar_t* zh)
{
    if (g_lang == "en_US") {
        const auto& d = dict();
        const auto it = d.find(zh);
        if (it != d.end()) {
            return winrt::hstring(it->second);
        }
    }
    return winrt::hstring(zh);
}

std::wstring trs(const wchar_t* zh)
{
    return std::wstring(tr(zh));
}

void setLanguageFromConfig()
{
    g_lang = CCGSLConfigManager::instance().value("Software", "language", "zh_CN");
    if (g_lang != "en_US") {
        g_lang = "zh_CN";
    }
    // 词条表体检:重复键数必须是 0(重复意味着有词条永远不生效)。
    // 这里只落日志;断言在 --dev-i18n 自测里(--dev-* 之外不该因为词表问题拦启动)。
    const I18nDictStats st = i18nStats();
    CCGSL_LOG_INFO("i18n: language=" + g_lang + " entries=" + std::to_string(st.entries)
                   + " unique=" + std::to_string(st.uniqueKeys)
                   + " duplicates=" + std::to_string(st.duplicates)
                   + " conflicts=" + std::to_string(st.conflicts));
}

std::string currentLanguage()
{
    return g_lang;
}

const std::unordered_map<std::wstring, std::wstring>& i18nDict()
{
    return dict();
}

I18nDictStats i18nStats()
{
    dict(); // 确保已构造(统计在构造时写入)
    return g_dictStats;
}
} // namespace ccgsl
