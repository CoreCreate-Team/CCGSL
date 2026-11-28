#pragma once
// core/CCGSLConfigDefaults.h - 全局配置的**默认键表**声明(F-82 从
// CCGSLConfigManager.cpp 的 initialize() 里搬出来的那块纯数据)。
//
// 为什么单独一个 TU:默认表只在「增删配置键」时动,而 initialize() 里的
// 另一件事 —— AIAnalyzer → AiDirect 的迁移规则 —— 只在改迁移逻辑时动。
// 两者变化轴不同,搬开后改默认值不再碰迁移逻辑所在的文件。
//
// 这张表的**语义**是「首次启动补齐缺失键」:只补 m_root 里没有的键,
// 已存在的值一律不动(见 CCGSLConfigManager::initialize())。

#include "nlohmann/json.hpp"

namespace ccgsl {
namespace configdetail {

// group -> { key: default }。返回值是**新对象**,调用方随意改。
nlohmann::json defaultConfigTable();

} // namespace configdetail
} // namespace ccgsl
