/*
 * CCGSL - CoreCreateGameServerLauncher
 * AI 开服/AI 操作卡的后台执行器(从 ui/Pages/AiServerPage.xaml.cpp 搬出)。
 *
 * 为什么搬家:AI 开服任务现在要进「任务中心」并能从那里取消/重跑,而任务中心
 * 与 AI 开服页互不相识 —— 执行入口不能只活在某个页面里(页面没建 = 重跑就没了)。
 * 搬运是逐字节的:五步流水线的函数体与拆分前一致,只在每步之间插入
 * 「任务记录推进 + 取消检查点」。
 *
 * 取消粒度:**步骤边界**(每步开始前、每步返回后、逐个附加包之间)。
 * 正在进行的单个 MCP 工具调用不中断 —— 见 core/CCGSLAiTaskStore.h 的说明。
 */
#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace ccgsl::ui {

// 执行 AI 开服方案(与 AI 开服页「同意并执行」同一条路径):登记任务中心记录、
// 逐步推进、可被取消,结束后写入结果。
void startAiPlan(nlohmann::json plan, const std::string& sessionId);

// 执行 AI 操作卡(多工具动作清单)。
void startAiOp(nlohmann::json op);

// 任务中心「重跑(整体)」:按记录里持久化的方案/操作卡**整体重跑**一遍
// (不是从失败步续跑 —— MCP 工具没有步级快照,create_server 等非幂等)。
// 返回 false = 记录不存在或没有可重跑的执行依据。
bool retryAiTask(const std::string& server, const std::string& id);

} // namespace ccgsl::ui
