#include "pch.h"
#include "TaskFormat.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"

#include <algorithm>
#include <ctime>

namespace ccgsl::ui {

std::string formatDuration(int64_t seconds)
{
    if (seconds <= 0) {
        return ccgsl::wideToUtf8(ccgsl::trs(L"0 秒"));
    }
    const int64_t d = seconds / 86400;
    const int64_t h = (seconds % 86400) / 3600;
    const int64_t m = (seconds % 3600) / 60;
    const int64_t s = seconds % 60;
    std::wstring out;
    if (d > 0) out += std::to_wstring(d) + ccgsl::trs(L" 天 ");
    if (h > 0) out += std::to_wstring(h) + ccgsl::trs(L" 小时 ");
    if (m > 0) out += std::to_wstring(m) + ccgsl::trs(L" 分钟 ");
    if (s > 0 || out.empty()) out += std::to_wstring(s) + ccgsl::trs(L" 秒");
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return ccgsl::wideToUtf8(out);
}

int64_t intervalUnitFor(int64_t seconds)
{
    if (seconds > 0 && seconds % 86400 == 0) return 86400;
    if (seconds > 0 && seconds % 3600 == 0) return 3600;
    if (seconds > 0 && seconds % 60 == 0) return 60;
    return 1;
}

std::string schedulerTriggerText(const nlohmann::json& task)
{
    const std::string type = ccgsl::jget(task, "type", std::string("cron"));
    if (type == "cron") {
        return "Cron: " + ccgsl::jget(task, "cron", std::string());
    }
    if (type == "pattern") {
        return ccgsl::wideToUtf8(ccgsl::trs(L"匹配: ")) + ccgsl::jget(task, "pattern", std::string());
    }
    const json extra = ccgsl::jget(task, "extra_data", json::object());
    if (type == "interval") {
        return ccgsl::wideToUtf8(ccgsl::trs(L"间隔执行: 每 "))
               + formatDuration(ccgsl::jget(extra, "interval_seconds", 0LL))
               + ccgsl::wideToUtf8(ccgsl::trs(L" 一次"));
    }
    if (type == "once") {
        if (ccgsl::jget(extra, "executed", false)) {
            return ccgsl::wideToUtf8(ccgsl::trs(L"延时单次: 已执行"));
        }
        const long long at = ccgsl::jget(extra, "run_at", 0LL);
        const long long now = static_cast<long long>(std::time(nullptr));
        return ccgsl::wideToUtf8(ccgsl::trs(L"延时单次: "))
               + formatDuration(std::max(0LL, at - now))
               + ccgsl::wideToUtf8(ccgsl::trs(L" 后执行一次"));
    }
    return type;
}

} // namespace ccgsl::ui
