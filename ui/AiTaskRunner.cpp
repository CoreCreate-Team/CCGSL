// AiTaskRunner.cpp - AI 开服方案 / AI 操作卡的后台执行器。
//
// 从 ui/Pages/AiServerPage.xaml.cpp 搬出(五步流水线与操作卡循环逐字节搬运),
// 目的:执行入口不能只活在页面里 —— 任务中心要能取消/重跑,而任务中心与
// AI 开服页互不相识(页面没建 = 重跑入口就没有了)。
//
// 相对搬出前只有两处增量:
//   1. 每步之间写「任务中心记录」(core/CCGSLAiTaskStore);
//   2. 每步之间查取消标志(步骤边界;不打断正在进行的单个 MCP 工具调用)。

#include "pch.h"
#include "AiTaskRunner.h"

#include <algorithm>
#include <string>
#include <vector>

#include "core/CCGSLAiSession.h"
#include "core/CCGSLAiTaskStore.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLMcpServer.h"
#include "core/CCGSLServerManager.h"  // 内存策略常量(kAiMemory*)
#include "ui/AppBus.h"

namespace ccgsl::ui {

using nlohmann::json;

namespace {

// 任务记录 + 进度推进 + 取消检查点。原来散在各处的 `status(...)` 调用统一走
// 这里:页面状态(AppBus)与任务中心记录一次写全,不会出现两份进度不一致。
struct RunLog {
    std::string id;        // 任务中心记录 id(空 = 落盘失败,只推进页面状态)
    std::string server;    // 记录归属
    std::wstring prefix;   // 页面状态前缀(操作卡带操作名)
    int total = 0;
    int index = 0;

    void push(const std::wstring& text) const
    {
        const std::wstring full = prefix + text;
        ccgsl::AppBus::instance().dispatch([full]() {
            ccgsl::AppBus::instance().setAiTaskRunning(true, full);
        });
    }

    bool cancelled() const
    {
        return !id.empty() && ccgsl::CCGSLAiTaskStore::instance().cancelled(id);
    }

    // 进入下一步。返回 false = 已被取消,调用方必须立刻停止。
    bool step(const std::wstring& text)
    {
        if (cancelled()) {
            return false;
        }
        ++index;
        if (!id.empty()) {
            ccgsl::CCGSLAiTaskStore::instance().setStep(id, server, index, total, text);
        }
        push(text);
        return true;
    }

    // 同一步内的子进度(逐个附加包),不推进步号。
    void note(const std::wstring& text) const
    {
        if (!id.empty()) {
            ccgsl::CCGSLAiTaskStore::instance().setStep(id, server, index, total, text);
        }
        push(text);
    }

    // 归属改挂:方案里的服务器名要等核心推荐之后才最终确定。
    void rebindTo(const std::string& newServer)
    {
        if (id.empty() || newServer.empty() || newServer == server) {
            return;
        }
        ccgsl::CCGSLAiTaskStore::instance().rebind(id, server, newServer);
        server = newServer;
    }
};

// 方案里的服务器名:与「创建服务器」那一步用的是**同一个函数**,记录归属与
// 真正建出来的服务器不可能对不上。
std::string planServerName(const json& plan, const std::string& mcVersion)
{
    std::string name = plan.value("server_name", std::string());
    if (name.empty()) {
        name = "AI服务器-" + mcVersion;
    }
    return ccgsl::sanitizeFileName(name, 40, "AI服务器");
}

std::string planTitle(const json& plan)
{
    std::string t = ccgsl::wideToUtf8(ccgsl::trs(L"开服方案 · "))
                    + plan.value("loader", std::string("paper"));
    const std::string mc = plan.value("mc_version", std::string());
    if (!mc.empty()) {
        t += " " + mc;
    }
    return t;
}

// 操作卡的目标服务器:工具参数里的 server_name 优先,其次"当前服务器"。
// 都没有 → 空桶(记录进 CCGSL/AI/ai_tasks.json,任务中心显示"未绑定服务器")。
std::string opServerName(const json& tools)
{
    if (tools.is_array()) {
        for (const auto& t : tools) {
            if (!t.is_object()) {
                continue;
            }
            const json args = t.value("arguments", json::object());
            if (args.is_object()) {
                const std::string s = args.value("server_name", std::string());
                if (!s.empty()) {
                    return s;
                }
            }
        }
    }
    return ccgsl::AppBus::instance().currentServerName();
}

std::string joinFailures(const std::vector<std::string>& failures)
{
    std::string out;
    for (const auto& f : failures) {
        if (!out.empty()) {
            out += "\n";
        }
        out += f;
    }
    return out;
}

// 收尾:把结果写进任务中心记录并注销 worker。
void finishRecord(const RunLog& log, bool ok, const std::string& summary,
                  const std::string& error)
{
    if (log.id.empty()) {
        return;
    }
    auto& store = ccgsl::CCGSLAiTaskStore::instance();
    store.finish(log.id, log.server, ok, ccgsl::utf8ToWide(summary), error);
    store.detachRunner(log.id);
}

// 页面侧收尾(与搬出前逐字节相同:结果 + 关闭运行态 + 落一条助手消息)。
void publishResult(const std::string& summary, bool error)
{
    ccgsl::AppBus::instance().dispatch([summary, error]() {
        auto& bus = ccgsl::AppBus::instance();
        bus.setAiTaskResult(ccgsl::utf8ToWide(summary), error);
        bus.setAiTaskRunning(false, L"");
        ccgsl::CCGSLAiSession::instance().appendMessage("assistant", summary);
    });
}

// runPlanTask 步骤状态(五步流水线共用)。
struct PlanState {
    std::string loader;
    std::string typeKey;
    std::string build;
    std::string chosenMc;
    std::string serverName;
};

// 步骤 1:核心推荐。
void planRecommendCore(ccgsl::CCGSLMcpServer& mcp, PlanState& st, int players,
                       std::vector<std::string>& failures)
{
    std::string reqText = "开服:" + st.loader;
    if (!st.chosenMc.empty()) {
        reqText += " " + st.chosenMc;
    }
    const json rec = mcp.callTool(
        "ccgsl.recommend_core",
        json{{"requirements", reqText},
             {"mod_loader", st.loader},
             {"mc_version", st.chosenMc},
             {"player_count", players}});
    if (rec.is_object() && rec.contains("error")) {
        failures.push_back(rec["error"].get<std::string>());
    } else {
        st.typeKey = rec.value("type_key", "");
        st.build = rec.value("build", "");
        st.chosenMc = rec.value("mc_version", st.chosenMc);
    }
}

// 步骤 2:下载核心。
void planDownloadCore(ccgsl::CCGSLMcpServer& mcp, const PlanState& st,
                      std::vector<std::string>& failures)
{
    const json dl = mcp.callTool(
        "ccgsl.download_core",
        json{{"type", st.typeKey}, {"mc_version", st.chosenMc}, {"build", st.build}});
    if (!dl.value("ok", false)) {
        failures.push_back(ccgsl::wideToUtf8(ccgsl::trs(L"核心下载失败:"))
                           + dl.value("error", std::string("未知错误")));
    }
}

// 步骤 3:Java 检测/安装。
void planEnsureJava(ccgsl::CCGSLMcpServer& mcp, const RunLog& log, const PlanState& st,
                    std::vector<std::string>& failures)
{
    const json jc = mcp.callTool("ccgsl.check_java", json{{"mc_version", st.chosenMc}});
    const int need = jc.value("required_major", 21);
    if (!jc.value("satisfied", false)) {
        log.note(L"未找到合适 Java,正在自动下载安装 Temurin JDK "
                 + ccgsl::utf8ToWide(std::to_string(need)) + L"…");
        const json ji = mcp.callTool("ccgsl.install_java", json{{"major", need}});
        if (!ji.value("ok", false)) {
            failures.push_back(ccgsl::wideToUtf8(ccgsl::trs(L"Java 安装失败:"))
                               + ji.value("error", std::string("未知错误")));
        }
    }
}

// 步骤 4:创建服务器。
void planCreateServer(ccgsl::CCGSLMcpServer& mcp, const json& plan, const PlanState& st,
                      std::vector<std::string>& failures)
{
    const int memMb = plan.value("memory_mb", ccgsl::kAiMemoryDefaultMb);
    const json cs = mcp.callTool(
        "ccgsl.create_server",
        json{{"name", st.serverName},
             {"type", st.typeKey},
             {"mc_version", st.chosenMc},
             {"build", st.build},
             {"min_memory_mb", std::max(ccgsl::kAiMemoryMinFloorMb, memMb / 2)},
             {"max_memory_mb", std::max(ccgsl::kAiMemoryMaxFloorMb, memMb)},
             {"accept_eula", true}});
    if (!cs.value("ok", false)) {
        failures.push_back(ccgsl::wideToUtf8(ccgsl::trs(L"创建服务器失败:"))
                           + cs.value("error", std::string("未知错误")));
    }
}

// 步骤 5:安装附加包(逐个之间是取消检查点)。
void planInstallAddons(ccgsl::CCGSLMcpServer& mcp, const json& plan, const RunLog& log,
                       const PlanState& st, std::vector<std::string>& failures,
                       std::vector<std::string>& installed)
{
    const auto addons = plan.value("addons", json::array());
    if (!failures.empty() || !addons.is_array()) {
        return;
    }
    for (const auto& a : addons) {
        if (!a.is_object()) {
            continue;
        }
        if (log.cancelled()) {
            return;
        }
        const std::string aname = a.value("name", "");
        if (aname.empty()) {
            continue;
        }
        const std::string cat = a.value("category", std::string("plugin"));
        log.note(L"正在安装 " + ccgsl::utf8ToWide(aname) + L"…");
        const json r = mcp.callTool(
            "ccgsl.install_addon",
            json{{"server_name", st.serverName},
                 {"query", aname},
                 {"category", cat},
                 {"mc_version", st.chosenMc}});
        if (r.value("ok", false)) {
            installed.push_back(aname);
        } else {
            failures.push_back(aname + ":"
                               + r.value("error",
                                         ccgsl::wideToUtf8(ccgsl::trs(L"安装失败"))));
        }
    }
}

void runPlanTask(const json& plan, const std::string& sessionId)
{
    (void)sessionId;   // 与搬出前一致:会话 id 目前不参与执行
    const json addons = plan.value("addons", json::array());
    const bool hasAddons = addons.is_array() && !addons.empty();
    RunLog log;
    log.server = planServerName(plan, plan.value("mc_version", std::string()));
    log.total = 4 + (hasAddons ? 1 : 0);
    log.id = ccgsl::CCGSLAiTaskStore::instance().begin(log.server, "plan",
                                                       planTitle(plan), plan);
    if (log.id.empty()) {
        CCGSL_LOG_WARNING("ai: 任务记录落盘失败,继续执行(任务中心看不到这条)");
    }
    try {
        auto& mcp = ccgsl::CCGSLMcpServer::instance();
        std::vector<std::string> failures;
        PlanState st;
        st.loader = plan.value("loader", std::string("paper"));
        st.chosenMc = plan.value("mc_version", "");
        const int players = plan.value("player_count", 0);

        if (log.step(L"正在解析核心推荐…")) {
            planRecommendCore(mcp, st, players, failures);
        }
        if (!log.cancelled() && failures.empty() && !st.typeKey.empty() && !st.build.empty()) {
            if (log.step(L"正在下载服务端核心…")) {
                planDownloadCore(mcp, st, failures);
            }
        }
        if (!log.cancelled() && failures.empty()) {
            if (log.step(L"正在检测 Java 环境…")) {
                planEnsureJava(mcp, log, st, failures);
            }
        }
        st.serverName = planServerName(plan, st.chosenMc);
        log.rebindTo(st.serverName);
        if (!log.cancelled() && failures.empty()) {
            if (log.step(L"正在创建服务器…")) {
                planCreateServer(mcp, plan, st, failures);
            }
        }
        std::vector<std::string> installed;
        // 与搬出前等价:planInstallAddons 自己会在 failures 非空/没有 addons 时
        // 立刻返回,这里只是不再为"不会发生的步骤"占一个步号。
        if (failures.empty() && hasAddons && !log.cancelled()
            && log.step(L"正在安装插件/模组…")) {
            planInstallAddons(mcp, plan, log, st, failures, installed);
        }

        if (log.cancelled()) {
            const std::string summary =
                ccgsl::wideToUtf8(ccgsl::trs(L"开服任务已取消(当前步骤跑完后停止,未再启动后续步骤)。"));
            finishRecord(log, false, summary, "");
            publishResult(summary, false);
            return;
        }

        // 汇总并写入全局任务状态(后台完成,页面可能已销毁)。
        std::string summary;
        if (failures.empty()) {
            summary = ccgsl::wideToUtf8(ccgsl::trs(L"开服方案已执行完成!\n服务器「"))
                      + st.serverName
                      + ccgsl::wideToUtf8(ccgsl::trs(L"」已创建"))
                      + ccgsl::wideToUtf8(ccgsl::trs(L"(核心 "))
                      + st.loader + " " + st.chosenMc
                      + ccgsl::wideToUtf8(ccgsl::trs(L",EULA 已同意"));
            if (!installed.empty()) {
                summary += ccgsl::wideToUtf8(ccgsl::trs(L",已安装 "))
                           + std::to_string(installed.size())
                           + ccgsl::wideToUtf8(ccgsl::trs(L" 个插件/模组"));
            }
            summary += ccgsl::wideToUtf8(
                ccgsl::trs(L")。\n可以到「管理」页启动服务器;是否启动由你决定。"));
        } else {
            summary = ccgsl::wideToUtf8(ccgsl::trs(L"方案执行完成,但存在以下问题:\n"));
            for (const auto& f : failures) {
                summary += "• " + f + "\n";
            }
            summary += ccgsl::wideToUtf8(
                ccgsl::trs(L"可以在「管理」页手动处理,或让 AI 重新规划。"));
        }
        finishRecord(log, failures.empty(), summary, joinFailures(failures));
        publishResult(summary, !failures.empty());
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        finishRecord(log, false, std::string(), msg);
        ccgsl::AppBus::instance().dispatch([msg]() {
            auto& bus = ccgsl::AppBus::instance();
            bus.setAiTaskResult(ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"执行方案时出错:")) + msg), true);
            bus.setAiTaskRunning(false, L"");
            ccgsl::CCGSLAiSession::instance().appendMessage("assistant",
                                                            "执行方案时出错:" + msg);
        });
    } catch (...) {
        finishRecord(log, false, std::string(), "执行方案时发生未知错误。");
        ccgsl::AppBus::instance().dispatch([]() {
            auto& bus = ccgsl::AppBus::instance();
            bus.setAiTaskResult(L"执行方案时发生未知错误。", true);
            bus.setAiTaskRunning(false, L"");
            ccgsl::CCGSLAiSession::instance().appendMessage(
                "assistant", "执行方案时发生未知错误。");
        });
    }
}

void runOpTask(const json& op)
{
    const std::string title = op.value("title", std::string("AI 操作"));
    const auto tools = op.value("tools", json::array());
    RunLog log;
    log.server = opServerName(tools);
    log.prefix = ccgsl::utf8ToWide(title) + L": ";
    log.total = tools.is_array() ? static_cast<int>(tools.size()) : 0;
    log.id = ccgsl::CCGSLAiTaskStore::instance().begin(log.server, "op", title, op);
    if (log.id.empty()) {
        CCGSL_LOG_WARNING("ai: 任务记录落盘失败,继续执行(任务中心看不到这条)");
    }
    try {
        auto& mcp = ccgsl::CCGSLMcpServer::instance();
        std::vector<std::string> fails;
        int done = 0;
        for (const auto& t : tools) {
            if (!t.is_object()) {
                continue;
            }
            if (log.cancelled()) {
                break;
            }
            const std::string name = t.value("name", "");
            const json args = t.value("arguments", json::object());
            ++done;
            // 与搬出前同一句文案;拆成临时量只是为了"!, 括号"不再叠在一行里。
            const std::wstring stepText =
                ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"正在执行第 "))
                                  + std::to_string(done) + "/" + std::to_string(tools.size())
                                  + ccgsl::wideToUtf8(ccgsl::trs(L" 步…")));
            if (!log.step(stepText)) {
                break;
            }
            const json r = mcp.callTool(name, args);
            if (!r.value("ok", false) && r.contains("error")) {
                fails.push_back(name + ": "
                                + r.value("error",
                                          ccgsl::wideToUtf8(ccgsl::trs(L"失败"))));
            }
        }
        if (log.cancelled()) {
            const std::string cancelled =
                ccgsl::wideToUtf8(ccgsl::trs(L"操作「")) + title
                + ccgsl::wideToUtf8(ccgsl::trs(L"」已取消(当前步骤跑完后停止)。"));
            finishRecord(log, false, cancelled, "");
            publishResult(cancelled, false);
            return;
        }
        std::string summary;
        if (fails.empty()) {
            summary = ccgsl::wideToUtf8(ccgsl::trs(L"操作「")) + title
                      + ccgsl::wideToUtf8(ccgsl::trs(L"」已全部执行完成。"));
        } else {
            summary = ccgsl::wideToUtf8(ccgsl::trs(L"操作「")) + title
                      + ccgsl::wideToUtf8(ccgsl::trs(L"」部分失败:\n"));
            for (const auto& f : fails) {
                summary += "• " + f + "\n";
            }
        }
        finishRecord(log, fails.empty(), summary, joinFailures(fails));
        publishResult(summary, !fails.empty());
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        finishRecord(log, false, std::string(), msg);
        ccgsl::AppBus::instance().dispatch([msg]() {
            auto& bus = ccgsl::AppBus::instance();
            bus.setAiTaskResult(ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"执行操作时出错:")) + msg), true);
            bus.setAiTaskRunning(false, L"");
            ccgsl::CCGSLAiSession::instance().appendMessage("assistant", "执行操作时出错:" + msg);
        });
    } catch (...) {
        finishRecord(log, false, std::string(), "执行操作时发生未知错误。");
        ccgsl::AppBus::instance().dispatch([]() {
            auto& bus = ccgsl::AppBus::instance();
            bus.setAiTaskResult(L"执行操作时发生未知错误。", true);
            bus.setAiTaskRunning(false, L"");
            ccgsl::CCGSLAiSession::instance().appendMessage("assistant",
                                                            "执行操作时发生未知错误。");
        });
    }
}

} // namespace

void startAiPlan(json plan, const std::string& sessionId)
{
    ccgsl::AppBus::instance().runWorker([plan, sessionId]() {
        runPlanTask(plan, sessionId);
    });
}

void startAiOp(json op)
{
    ccgsl::AppBus::instance().runWorker([op]() {
        runOpTask(op);
    });
}

bool retryAiTask(const std::string& server, const std::string& id)
{
    const json rec = ccgsl::CCGSLAiTaskStore::instance().get(server, id);
    if (!rec.is_object()) {
        return false;
    }
    const std::string status = ccgsl::jget(rec, "status", std::string());
    if (status == ccgsl::CCGSLAiTaskStore::kQueued
        || status == ccgsl::CCGSLAiTaskStore::kRunning
        || status == ccgsl::CCGSLAiTaskStore::kCancelling) {
        return false;   // 还在跑的记录不许重跑(会变成同一件事跑两遍)
    }
    const json payload = ccgsl::jget(rec, "payload", json::object());
    if (!payload.is_object() || payload.empty()) {
        return false;
    }
    const std::string kind = ccgsl::jget(rec, "kind", std::string());
    if (kind == "plan") {
        startAiPlan(payload, std::string());
        return true;
    }
    if (kind == "op") {
        startAiOp(payload);
        return true;
    }
    return false;
}

} // namespace ccgsl::ui
