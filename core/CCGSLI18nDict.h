#pragma once
// core/CCGSLI18nDict.h - i18n 词条表的声明(F-159 从 CCGSLI18n.cpp 的 dict() 里
// 搬出来的那 879 条纯数据)。
//
// 为什么单独一个 TU:这张表只在「加/改 UI 文案」时动;而 CCGSLI18n.cpp 里剩下的
// 东西(语言状态、tr()/trs() 查表、setLanguageFromConfig() 的体检日志、makeDict()
// 的重复键计数)只在改查表/体检逻辑时动。两者变化轴不同。
//
// 顺序是语义的一部分:makeDict() 是「先插入者胜」,所以这里返回的序列必须保持
// 词条在源码里的**原始顺序**(见 CCGSLI18nDict.cpp 的分片说明)。

#include <string>
#include <utility>
#include <vector>

namespace ccgsl {
namespace i18ndetail {

// 879 条词条,按源码里的原始顺序(4 片按 shard1→2→3→4 拼接)。
std::vector<std::pair<std::wstring, std::wstring>> dictItems();

} // namespace i18ndetail
} // namespace ccgsl
