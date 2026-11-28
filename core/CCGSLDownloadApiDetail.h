/*
 * CCGSL - CoreCreateGameServerLauncher
 * F-103:CCGSLDownloadApi 的**内部**共享声明 —— 只给 core/CCGSLDownloadApi*.cpp 用,
 * 不属于公开接口(类声明仍在 core/CCGSLDownloadApi.h,未改动)。
 *
 * 原先 539 行一个编译单元里同时装着「通用 HTTP 核心」「FastMirror 后端」
 * 「创云后端」三条互不相关的变化轴,任一后端调整都要动这条中枢。现在按
 * 变更轴拆成 3 个 .cpp;这里只放两个后端**都会用到**的两样东西:分页硬上限
 * 与版本降序排序(其余 helper 仍是各自 .cpp 的匿名命名空间成员)。
 */
#pragma once

#include <cstddef>

#include "nlohmann/json.hpp"

namespace ccgsl {

// 分页硬上限(单一常量:创云/FastMirror 两条分页链共用)。镜像返回的
// count 可能缺失、为 null 或与 builds 长度不一致 —— count=null 的镜像
// 每次只返回少量条目且 offset 持续增长,分页永不收敛:
// 无限请求 + offset 无上限增长(整机被网络/内存拖垮)。上限内正常收敛,
// 超限按「已取到的部分」返回。
constexpr size_t kMaxPaginationPages = 200;
constexpr size_t kMaxPaginationItems = 5000;

// 版本比较统一实现见 core/CCGSLVersion.h(支持 v 前缀/_ 分隔语义);所有排序必须用它。
void sortVersionsDesc(json& versions);

} // namespace ccgsl
