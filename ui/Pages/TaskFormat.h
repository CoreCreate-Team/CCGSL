#pragma once

// 计划任务显示格式(ServerSchedulerPage 与 TaskCenterPage 共用单一实现):
// 秒数人类化、间隔单位选择、触发方式描述。

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace ccgsl::ui {

// 秒数 → 人类可读时长(3660 → "1 小时 1 分钟")。
std::string formatDuration(int64_t seconds);

// 把秒数拆成 数值+单位 时的最大整单位(86400/3600/60,否则 1)。
int64_t intervalUnitFor(int64_t seconds);

// 任务触发方式描述(cron/pattern/interval/once;未知类型回退原始 tag)。
std::string schedulerTriggerText(const nlohmann::json& task);

} // namespace ccgsl::ui
