#pragma once

// ServerManagerPage 内部小工具(主题画刷/页面级 helper)。
// 注:这里的 readLevelName 已删 —— F-570/F-559 之后页面不再自带 properties
// 解析,level-name 由 core 的 backupWorldSaves 按 core 语义处理(缺键兜底 world)。
// 仅在 ServerManagerPage 相关 cpp 的 implementation 命名空间内包含。

namespace {
    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    

} // namespace

