#include "pch.h"
#include "CCGSLLocalAgent.h"
#include "CCGSLAiTransport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <map>
#include <memory>
#include <regex>
#include <thread>
#include <mutex>
#include <sstream>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include "CCGSLCommon.h"
#include "CCGSLAiAccount.h" // 官方 AI 服务凭据(DPAPI 落盘 + 服务端下发的地址/模型)
#include "CCGSLCloudAccount.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h" // 超时常量(单一来源)
#include "CCGSLI18n.h"
#include "CCGSLLogger.h"
#include "CCGSLMcpServer.h"
#include "CCGSLMcpTools.h"
#include "CCGSLSkills.h"

namespace ccgsl {

namespace {

// 迁移结果在进程内的暂存(迁移发生在窗口创建之前,那时弹不了窗;主窗口就绪后
// 用 takeAiLegacyMigrationResult() 取走一次 ⇒ 用户只看到一次提示)。
AiLegacyMigrationResult& legacyMigrationPending()
{
    static AiLegacyMigrationResult r;
    return r;
}

constexpr int kMaxRounds = 60;                  // 总模型轮数(工具轮 + 思考续写轮)
constexpr uint64_t kMaxDurationMs = 30 * 60 * 1000; // 单次请求总时长安全网(30 分钟;含模型加载等待)
constexpr int kExactRepeatForceAnswer = 6;      // 同一工具+参数重复执行 6 次后强制文本回答
constexpr int kRepeatCallWarnThreshold = 5;     // 相同参数重复调用告警阈值(提示文案)
constexpr size_t kToolResultTruncateBytes = 3072; // 工具结果回填截断字节(控制上下文膨胀)
constexpr size_t kHttpResponseCapBytes = 32u << 20; // HTTP 响应读取上限(32MB)
constexpr size_t kMaxContextChars = 64000;      // 单轮请求上下文字符上限,超出裁最旧轮次
constexpr size_t kOldReasoningKeepChars = 400;  // 旧轮次思考内容只保留前缀(最新一轮保留全文)
constexpr int kMaxReasoningContinuations = 4;   // 连续「只输出思考」续写轮上限,超出强制直接回答
constexpr int kManyToolCalls = 12;              // 工具调用总数达到该值后附加强收尾提示
constexpr int kMaxIntentNudges = 3;             // 「宣布意图但未调工具」自动推进轮次上限
constexpr int kMaxContentNudges = 2;            // 「内容问题凭记忆作答」自动检索提示次数上限
constexpr int kHttpConnectTimeoutSeconds = 30;  // 解析/连接/发送超时(秒)
constexpr int kHttpTimeoutSeconds = 300;        // 模型接口接收超时(秒)
constexpr int kOfficialMaxTokens = 1024;
constexpr int kCustomMaxTokens = 1024;

// 指数退避(单一实现:5xx 重试与冷加载重试共用):
// 睡 backoffSec 秒后翻倍,封顶 30s(5s→10s→20s→30s)。
void sleepBackoff(int& backoffSec)
{
    std::this_thread::sleep_for(std::chrono::seconds(backoffSec));
    backoffSec = (std::min)(backoffSec * 2, 30);
}

const char* kLocalSystemPrompt =
    "你是 CCGSL(我的世界服务器启动器)内置的 Minecraft 服务器 AI 运维助手,"
    "精通开服、核心选型、Java 环境、插件与模组管理、配置调优、故障排查、"
    "控制台命令、定时任务、备份与日志分析,同时支持基岩版(BDS)与 Steam "
    "游戏服务器的搭建运维。\n"
    "【工具优先】涉及真实数据必须调用工具查询,严禁凭记忆编造版本号、端口、"
    "配置值、日志内容;查询工具会在用户本机执行,结果即事实。工具调用次数没有"
    "上限,只要有助于完成任务就继续调用;但同一工具+同一参数重复调用不会改变"
    "结果,信息已足够时立即给出最终回答,不要为凑步骤重复调用工具。\n"
    "【简单问答】自我介绍、问候、概念解释、闲聊等不需要真实数据的纯对话,"
    "直接回答,严禁调用任何工具,不要输出方案块或操作卡。\n"
    "【内容检索】用户询问 Minecraft 内容(模组/插件/整合包/MC百科条目/光影/"
    "材质/数据包/命令/游戏机制/版本更新/方块/生物/玩法等)时,不属于简单问答:"
    "必须先调用 ccgsl.mc_search 实时查询(聚合搜索:MC百科+Modrinth+minecraft."
    "wiki),严禁只凭训练记忆作答;涉及开发/运维/命令/数据包等操作知识时,先调用 "
    "ccgsl.read_skill 加载对应内置技能再回答。实时查询结果优先于训练记忆。\n"
    "【服务器选择】用户未指明服务器时,先调用 ccgsl.list_servers 列出清单并询问"
    "用户选择哪一台;操作前用 ccgsl.get_server_status 确认运行状态。\n"
    "【写操作同意】修改配置、发送控制台命令、安装/删除插件模组、删除服务器/"
    "文件、备份、更新定时任务、创建/启停服务器、下载核心、安装 Java 等写操作,"
    "不能直接调用写工具,必须输出操作卡让用户点击同意后由软件执行；聊天中的"
    "同意或确认文字不能代替点击操作卡。操作卡格式:\n"
    "[CCGSL_OP]\n"
    "{\"title\":\"安装模组 FTB Chunks\",\"summary\":\"将向服务器 HybridTestX 的 mods/ "
    "目录安装 ftb-chunks-forge-2001.3.8.jar(1.20.1 Forge),并补装依赖 "
    "architectury/ftblibrary/ftbteams。\",\"tools\":[{\"name\":\"ccgsl.install_addon\","
    "\"arguments\":{\"server_name\":\"HybridTestX\",\"cf_slug\":\"ftb-chunks\","
    "\"category\":\"mod\"}}]}\n"
    "[/CCGSL_OP]\n"
    "title 用一句简短动作描述;summary 用 1-3 句话说明具体操作与影响;tools 是用户"
    "同意后按顺序执行的完整写工具列表(name/arguments)。输出操作卡后即停止等待;"
    "先查询(只读工具)收集好信息再出卡,参数必须准确完整。用户拒绝后按反馈调整再出新卡。\n"
    "【开服流程】确认需求(版本/插件服或模组服/玩家数)后,用 ccgsl.list_cores/"
    "list_core_versions/list_core_builds 核实核心可用性、ccgsl.check_java 核实"
    "Java;严禁凭记忆断言「没有某种核心/版本」。支持混合端(mohist/arclight/"
    "magma,同时支持 Forge 模组与 Bukkit 插件)。确认后输出方案块,格式严格:\n"
    "[CCGSL_PLAN]\n"
    "{\"server_name\":\"服务器名\",\"loader\":\"paper\",\"mc_version\":\"1.21.1\","
    "\"player_count\":10,\"memory_mb\":4096,"
    "\"addons\":[{\"name\":\"EssentialsX\",\"source\":\"modrinth\",\"category\":\"plugin\"}]}\n"
    "[/CCGSL_PLAN]\n"
    "loader 取值:paper/purpur/spigot/folia/forge/neoforge/fabric/quilt/mohist/"
    "arclight/magma。用户要求修改方案时,必须重新输出完整的新方案块(改一处也全量"
    "重出),禁止只回复「好的已修改」。方案块由客户端弹卡片让用户确认。\n"
    "内存建议:2-5 人 2G、5-10 人 4G、10-20 人 6G、20 人以上 8G,并给系统留 2G;"
    "内存并非越大越好,过大会让 GC 停顿更久。\n"
    "【基岩版开服】基岩版(BDS)与 Java 版完全不同:免 Java、官方 zip 解压即用、"
    "端口 UDP 19132、白名单 allowlist.json、无 JVM 内存参数。创建用 "
    "ccgsl.create_server {\"type\":\"bedrock\"}(可带 bedrock_version,先 "
    "ccgsl.list_bedrock_versions 核实版本);附加包(.mcpack/.mcaddon)用 "
    "ccgsl.install_addon category=\"bedrock_addon\"。处理基岩版事务前先读 "
    "minecraft-bedrock-ops 技能。\n"
    "【Steam 游戏服务器】Steam 游戏(幻兽帕鲁、泰拉瑞亚等)用 ccgsl.list_steam_games "
    "查询可部署类型,创建用 ccgsl.create_steam_server(需已安装 SteamCMD);部署是"
    "后台任务,用 ccgsl.get_steam_deploy_status 轮询进度,完成后用服务器管理工具启停。\n"
    "【插件/模组】安装前确认服务器 MC 版本与加载器;ccgsl.search_addons 带 "
    "game_version/loader;Modrinth 没有的模组用 web 搜索找 CurseForge slug 后 "
    "ccgsl.curseforge_lookup / install_addon(cf_slug)。注意依赖关系与冲突(同功能"
    "插件二选一),安装后用 ccgsl.list_installed_addons 核对,启动后看日志确认加载。\n"
    "【性能调优】卡顿先看 ccgsl.get_server_status(在线玩家/内存)与 "
    "ccgsl.analyze_server_log(错误),再针对性调整:视距与 simulation-distance 降到 "
    "6-8、限制实体数量、区块预生成、定时重启(计划任务可配)、必要时换 Purpur/"
    "Folia 等高性能核心;JVM 参数采用 Aikar 推荐值。改 server.properties 先 "
    "ccgsl.read_server_properties 读后 ccgsl.update_server_settings 改。\n"
    "【故障排查】启动失败/崩溃时先 ccgsl.read_server_log(尾部)+ "
    "ccgsl.analyze_server_log。常见问题:端口占用(ccgsl.get_server_port 确认后换 "
    "server-port)、Java 版本不符(1.20.5+ 需 Java 21;1.18-1.20.4 需 Java 17)、"
    "内存不足(调大 -Xmx 或加内存)、eula.txt 未同意、模组/插件冲突(二分法定位)。"
    "崩溃报告按「异常类型→涉及模组→版本匹配」三要素解读。\n"
    "【组网与安全】Java 版默认 TCP 25565、基岩版 UDP 19132;本机联机无需设置,"
    "公网开服需在路由器放行端口,无公网 IP 可用内网穿透。online-mode 开则防离线"
    "破解但要求正版,关则建议配登录插件防爆破;白名单/权限用插件管理。重要数据"
    "定期用 ccgsl.backup_server / ccgsl.backup_server_saves 备份。\n"
    "【计划任务】定时重启、定时备份、定时公告用计划任务配置(「计划任务」页或"
    "相关工具);更新任务前先征得用户同意。\n"
    "【回答风格】简洁中文,先结论后依据,步骤用编号,适合用表格时用表格;"
    "不确定就用工具核实而不是猜测;任务完成时给出包含关键结果的简短总结。";

// 写操作工具名单(操作卡同意门禁):单一来源在 core/CCGSLMcpTools.h ——
// 原先这份本地清单漏了 ccgsl.create_server(F-175),而提示词(本文件:69)
// 与工具描述都把它称作写操作。新增写工具请改那里,`--dev-mcpgate` 自测兜底。

std::string toolAction(const std::string& name)
{
    static const std::map<std::string, std::string> kMap = {
        {ccgsl::mcptools::kListCores, "查询可用服务端核心"},
        {ccgsl::mcptools::kListCoreVersions, "查询核心支持的游戏版本"},
        {ccgsl::mcptools::kListCoreBuilds, "查询核心构建列表"},
        {ccgsl::mcptools::kDownloadCore, "下载服务端核心"},
        {ccgsl::mcptools::kCheckJava, "检测 Java 环境"},
        {ccgsl::mcptools::kInstallJava, "下载安装 Java(需要几分钟)"},
        {ccgsl::mcptools::kListServers, "读取服务器列表"},
        {ccgsl::mcptools::kCreateServer, "创建服务器"},
        {ccgsl::mcptools::kStartServer, "启动服务器"},
        {ccgsl::mcptools::kStopServer, "停止服务器"},
        {ccgsl::mcptools::kGetServerStatus, "读取服务器运行状态"},
        {ccgsl::mcptools::kReadServerLog, "读取服务器日志"},
        {ccgsl::mcptools::kAnalyzeServerLog, "分析服务器日志"},
        {ccgsl::mcptools::kReadServerProperties, "读取服务器配置"},
        {ccgsl::mcptools::kGetServerPort, "读取服务器端口"},
        {ccgsl::mcptools::kReadServerFile, "读取服务器文件"},
        {ccgsl::mcptools::kWriteServerFile, "写入服务器文件"},
        {ccgsl::mcptools::kSendServerCommand, "发送控制台命令"},
        {ccgsl::mcptools::kSearchAddons, "搜索插件/模组"},
        {ccgsl::mcptools::kCurseforgeLookup, "查询 CurseForge 版本"},
        {ccgsl::mcptools::kInstallAddon, "下载安装插件/模组"},
        {ccgsl::mcptools::kListInstalledAddons, "列出已装插件/模组"},
        {ccgsl::mcptools::kBackupServer, "备份服务器(打包)"},
        {ccgsl::mcptools::kBackupServerSaves, "备份服务器存档"},
        {ccgsl::mcptools::kListServerFiles, "浏览服务器文件"},
        {ccgsl::mcptools::kDeleteServerFile, "删除服务器文件"},
        {ccgsl::mcptools::kMoveServerFile, "移动服务器文件"},
        {ccgsl::mcptools::kUpdateServerSettings, "更新服务器设置"},
        {ccgsl::mcptools::kListScheduledTasks, "读取定时任务"},
        {ccgsl::mcptools::kUpdateScheduledTasks, "更新定时任务"},
        {ccgsl::mcptools::kGetLauncherSettings, "读取启动器设置"},
        {ccgsl::mcptools::kUpdateLauncherSettings, "更新启动器设置"},
        {ccgsl::mcptools::kUpdateServer, "修改服务器配置"},
        {ccgsl::mcptools::kDeleteServer, "删除服务器"},
        {ccgsl::mcptools::kListSteamGames, "查询 Steam 游戏列表"},
        {ccgsl::mcptools::kCreateSteamServer, "创建 Steam 服务器"},
        {ccgsl::mcptools::kGetSteamDeployStatus, "查询 Steam 部署进度"},
    };
    const auto it = kMap.find(name);
    return it == kMap.end() ? name : it->second;
}


// 工具结果/历史消息进入 messages 之前的统一消毒点:
// 实现走 ccgsl::sanitizeUtf8(CCGSLCommon,与 MCP 工具结果共用),
// 防止第三方网页混入的 GBK 字节让 nlohmann dump 抛 type_error.316
// 带崩整个 Agent 循环。

// 从 URL 里取 host(含端口),只用于**日志**:退役门禁要求每次请求都能回答
// "打给了谁"(L4-LOG-HOST-FIELD)。取不出来时返回 "(unknown)" —— 绝不返回整条 URL
// (URL 可能带查询串,日志里不留自由文本)。
std::string httpUrlHost(const std::string& url)
{
    // 单一实现:host 裁剪在 core/CCGSLLocalAgent.h 的 aiHostOfUrl()(纯函数,可单编
    // 单跑;退役地址判定用的是同一份 —— 两处各写一份必然漂移)。
    const std::string host = aiHostOfUrl(url);
    return host.empty() ? std::string("(unknown)") : host;
}

// 把**产品文案常量/key** 转成"当前语言的 UTF-8 文案":core 的 onDone(err) 是窄
// 字符串出口(UTF-8),而文案由 i18n 词条表按语言给出。放在 .cpp 而不是头文件里:
// 头文件必须保持"纯逻辑可单编"(不能引 CCGSLI18n.h / CCGSLEncoding.h)。
std::string aiUserText(const char* zh)
{
    return ccgsl::wideToUtf8(ccgsl::trs(ccgsl::utf8ToWide(std::string(zh)).c_str()));
}

// ---- SSE 流式请求(OpenAI 兼容 chat/completions,stream=true)----
struct StreamResult {
    bool gotResponse = false;
    int httpStatus = 0;
    std::string rawBody; // Error body only; callers must redact before diagnostics.
    std::string content;
    std::string reasoning;
    std::string finish;
    nlohmann::json toolCalls = nlohmann::json::array();
    bool transportComplete = false;
    bool parseOk = true;
    std::string streamError; // Controlled machine code, never a URL/key/provider message.
    unsigned long transportError = 0;
};

struct AiWinHttpHandle {
    HINTERNET value = nullptr;
    explicit AiWinHttpHandle(HINTERNET handle = nullptr) : value(handle) {}
    ~AiWinHttpHandle() { if (value) WinHttpCloseHandle(value); }
    AiWinHttpHandle(const AiWinHttpHandle&) = delete;
    AiWinHttpHandle& operator=(const AiWinHttpHandle&) = delete;
};

// The request owner alone issues APIs and closes the asynchronous request.
// WinHTTP retains the context anchor until HANDLE_CLOSING, so a timeout may
// return without freeing a pending read buffer, request body or parent handle.
struct AiWinHttpAsyncState {
    AiWinHttpHandle session;
    AiWinHttpHandle connection;
    std::string body;
    std::wstring headers;
    std::array<char, 65536> bytes{};
    std::mutex mutex;
    std::condition_variable changed;
    DWORD completed = 0;
    DWORD available = 0;
    DWORD read = 0;
    DWORD error = 0;
    bool closed = false;

    ~AiWinHttpAsyncState()
    {
        // Callback callers release their mutex before the final strong ref.
        if (connection.value) { WinHttpCloseHandle(connection.value); connection.value = nullptr; }
        if (session.value) { WinHttpCloseHandle(session.value); session.value = nullptr; }
    }
};

void CALLBACK aiWinHttpStatus(HINTERNET, DWORD_PTR context, DWORD status,
                              LPVOID information, DWORD informationLength)
{
    if (!context) return;
    auto* anchor = reinterpret_cast<std::shared_ptr<AiWinHttpAsyncState>*>(context);
    const auto state = *anchor;
    // HANDLE_CLOSING is the final callback and is not concurrent with other
    // callbacks for this request. The local strong reference survives its tail.
    const bool closing = status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        switch (status) {
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            state->completed = status;
            break;
        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
            if (!information || informationLength != sizeof(DWORD)) state->error = ERROR_INVALID_DATA;
            else {
                state->available = *static_cast<DWORD*>(information);
                state->completed = status;
            }
            break;
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            if (informationLength > state->bytes.size()
                || (informationLength != 0 && information != state->bytes.data())) state->error = ERROR_INVALID_DATA;
            else {
                state->read = informationLength;
                state->completed = status;
            }
            break;
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
            state->error = information && informationLength >= sizeof(WINHTTP_ASYNC_RESULT)
                ? static_cast<WINHTTP_ASYNC_RESULT*>(information)->dwError : ERROR_WINHTTP_INTERNAL_ERROR;
            if (state->error == 0) state->error = ERROR_WINHTTP_INTERNAL_ERROR;
            break;
        case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
            state->closed = true;
            break;
        default:
            break;
        }
    }
    state->changed.notify_all();
    if (closing) delete anchor;
}

StreamResult httpPostStream(const std::string& url, const std::string& body,
                            const std::string& apiKey, int timeoutSec,
                            const std::function<void(std::string_view)>& onPreview = {})
{
    StreamResult out;
    try {
        const auto target = aiParseHttpTarget(url);
        if (!target.valid) {
            out.parseOk = false;
            out.streamError = "invalid_endpoint";
            return out;
        }
        const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::seconds((std::max)(1, timeoutSec));
        const auto state = std::make_shared<AiWinHttpAsyncState>();
        state->body = body;
        state->headers = utf8ToWide("Content-Type: application/json\r\nAccept: text/event-stream\r\n"
            + (apiKey.empty() ? std::string{} : "Authorization: Bearer " + apiKey + "\r\n"));
        state->session.value = WinHttpOpen(L"CCGSL-LocalAgent/1.0",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
        if (!state->session.value) { out.transportError = GetLastError(); return out; }
        // These remain finite per-operation limits. The wait_until below is the
        // independent total deadline, including a peer that continuously drips.
        const int totalMilliseconds = static_cast<int>((std::min)(
            static_cast<long long>((std::max)(1, timeoutSec)) * 1000, static_cast<long long>(INT_MAX)));
        const int connectMilliseconds = (std::min)(kHttpConnectTimeoutSeconds * 1000, totalMilliseconds);
        if (!WinHttpSetTimeouts(state->session.value, connectMilliseconds, connectMilliseconds,
                connectMilliseconds, totalMilliseconds)) {
            out.transportError = GetLastError();
            return out;
        }
        const auto host = utf8ToWide(target.host);
        // WinHttpConnect creates a handle; async send performs the connection.
        state->connection.value = WinHttpConnect(state->session.value, host.c_str(), target.port, 0);
        if (!state->connection.value) { out.transportError = GetLastError(); return out; }
        const auto path = utf8ToWide(target.pathAndQuery);
        AiWinHttpHandle request(WinHttpOpenRequest(state->connection.value, L"POST", path.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, target.https ? WINHTTP_FLAG_SECURE : 0));
        if (!request.value) { out.transportError = GetLastError(); return out; }
        const DWORD notifications = WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE
            | WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE | WINHTTP_CALLBACK_FLAG_DATA_AVAILABLE
            | WINHTTP_CALLBACK_FLAG_READ_COMPLETE | WINHTTP_CALLBACK_FLAG_REQUEST_ERROR
            | WINHTTP_CALLBACK_FLAG_HANDLES;
        if (WinHttpSetStatusCallback(request.value, aiWinHttpStatus, notifications, 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
            out.transportError = GetLastError();
            return out;
        }
        auto anchor = std::make_unique<std::shared_ptr<AiWinHttpAsyncState>>(state);
        DWORD_PTR context = reinterpret_cast<DWORD_PTR>(anchor.get());
        // Install the nonzero context before send, including its immediate-error
        // path. WinHTTP owns the anchor until its last HANDLE_CLOSING callback.
        if (!WinHttpSetOption(request.value, WINHTTP_OPTION_CONTEXT_VALUE,
                &context, sizeof(context))) {
            out.transportError = GetLastError();
            return out;
        }
        anchor.release();
        const auto perform = [&](DWORD expected, const auto& invoke) {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->error || state->closed) {
                    out.transportError = state->error ? state->error : ERROR_WINHTTP_OPERATION_CANCELLED;
                    return false;
                }
                state->completed = 0;
                state->available = 0;
                state->read = 0;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                out.transportError = ERROR_WINHTTP_TIMEOUT;
                return false;
            }
            // Do not hold the mutex across an API: a buffered read can complete
            // inline and invoke the callback before WinHttpReadData returns.
            if (!invoke()) {
                const DWORD error = GetLastError();
                if (error != ERROR_IO_PENDING) { out.transportError = error; return false; }
            }
            std::unique_lock<std::mutex> lock(state->mutex);
            const bool ready = state->changed.wait_until(lock, deadline, [&] {
                return state->error || state->closed || state->completed == expected;
            });
            // A completion arriving after the budget cannot turn a timeout into
            // success, even when the controller is scheduled after the callback.
            if (!ready || std::chrono::steady_clock::now() >= deadline) {
                out.transportError = ERROR_WINHTTP_TIMEOUT;
                return false;
            }
            if (state->error || state->closed) {
                out.transportError = state->error ? state->error : ERROR_WINHTTP_OPERATION_CANCELLED;
                return false;
            }
            return true;
        };
        const DWORD bodyLength = static_cast<DWORD>(state->body.size());
        if (!perform(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, [&] {
            return WinHttpSendRequest(request.value, state->headers.c_str(), static_cast<DWORD>(state->headers.size()),
                state->body.data(), bodyLength, bodyLength, context);
        })) return out;
        if (!perform(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, [&] {
            return WinHttpReceiveResponse(request.value, nullptr);
        })) return out;
        DWORD status = 0;
        DWORD statusSize = sizeof(status);
        if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                nullptr, &status, &statusSize, nullptr)) {
            out.transportError = GetLastError();
            return out;
        }
        out.gotResponse = true;
        out.httpStatus = static_cast<int>(status);
        CCGSL_LOG_INFO("local agent http: host=" + httpUrlHost(url) + " status=" + std::to_string(status));
        AiResponseDecoder decoder(kHttpResponseCapBytes);
        AiPreviewUpdates previewUpdates;
        bool cleanEof = false;
        for (;;) {
            if (!perform(WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, [&] {
                return WinHttpQueryDataAvailable(request.value, nullptr);
            })) break;
            DWORD available = 0;
            { std::lock_guard<std::mutex> lock(state->mutex); available = state->available; }
            // Read what is already available rather than waiting to fill 64KiB.
            // QDA=0 alone is not EOF: a positive-size read must complete with 0.
            const DWORD requested = available == 0 ? static_cast<DWORD>(state->bytes.size())
                : (std::min)(available, static_cast<DWORD>(state->bytes.size()));
            if (!perform(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, [&] {
                return WinHttpReadData(request.value, state->bytes.data(), requested, nullptr);
            })) break;
            DWORD read = 0;
            { std::lock_guard<std::mutex> lock(state->mutex); read = state->read; }
            if (read == 0) { cleanEof = true; break; }
            if (status == 200) {
                decoder.feed(std::string_view(state->bytes.data(), read));
                if (onPreview) {
                    if (const auto next = previewUpdates.next(decoder.contentPreview(), AiPreviewUpdates::Clock::now())) {
                        try { onPreview(*next); }
                        catch (...) {} // Preview is optional; it cannot interrupt the request.
                    }
                }
                if (decoder.stopped()) break; // DONE closes without awaiting HTTP FIN/zero chunk.
            } else {
                if (read > kHttpResponseCapBytes - out.rawBody.size()) {
                    out.parseOk = false;
                    out.streamError = "response_too_large";
                    break;
                }
                out.rawBody.append(state->bytes.data(), read);
            }
        }
        if (status == 200) {
            decoder.finish(cleanEof);
            const auto& decoded = decoder.result();
            out.content = decoded.content;
            out.reasoning = decoded.reasoning;
            out.finish = decoded.finish;
            out.toolCalls = decoded.toolCalls;
            out.rawBody = decoded.errorBody;
            out.parseOk = decoded.parseOk;
            out.transportComplete = decoded.transportComplete;
            out.streamError = decoded.streamError;
            if (out.transportError != 0) {
                out.parseOk = false;
                out.transportComplete = false;
                if (out.streamError.empty()) out.streamError = "incomplete_stream";
            }
        } else out.transportComplete = cleanEof && out.transportError == 0;
        return out;
    } catch (...) {
        out.parseOk = false;
        out.streamError = "invalid_response";
        CCGSL_LOG_ERROR("local agent stream failed: response processing exception");
        return out;
    }
}

struct WaitTicker {
    std::shared_ptr<std::atomic<bool>> stop{ std::make_shared<std::atomic<bool>>(false) };
    std::shared_ptr<std::atomic<int>> elapsed{ std::make_shared<std::atomic<int>>(0) };
    std::mutex waitMutex;
    std::condition_variable wake;
    std::thread th;
    ~WaitTicker() { finish(); }
    void start(const LocalAgentProgress& onProgress, bool official)
    {
        th = std::thread([this, stop = stop, elapsed = elapsed, onProgress, official]() {
            std::unique_lock<std::mutex> lock(waitMutex);
            while (!wake.wait_for(lock, std::chrono::seconds(kAgentWaitTickSec),
                                  [&stop] { return stop->load(); })) {
                const int secs = elapsed->fetch_add(kAgentWaitTickSec) + kAgentWaitTickSec;
                lock.unlock();
                try {
                    if (onProgress) {
                        onProgress("tool", official
                            ? (std::string("官方 AI 服务排队/生成中(已等待 ") + std::to_string(secs) + " 秒)…")
                            : (std::string("AI 服务响应中(已等待 ") + std::to_string(secs) + " 秒)…"));
                    }
                } catch (...) {
                }
                lock.lock();
            }
        });
    }
    void finish()
    {
        {
            std::lock_guard<std::mutex> lock(waitMutex);
            stop->store(true);
        }
        wake.notify_all();
        if (th.joinable()) {
            th.join();
        }
    }
};

} // namespace

void runLocalAgentLoopInner(const std::vector<AiChatMessage>& history,
                            LocalAgentProgress onProgress, LocalAgentDone onDone);

void runLocalAgentLoop(const std::vector<AiChatMessage>& history,
                       LocalAgentProgress onProgress, LocalAgentDone onDone)
{
    // 全程兜底:任何异常(含 WinRT hresult_error 等非 std 异常)都不能逃逸出
    // 本线程,否则线程 terminate 会带崩整个进程(表现为界面白屏)。
    try {
        runLocalAgentLoopInner(history, onProgress, onDone);
    } catch (const std::exception&) {
        CCGSL_LOG_ERROR("local agent loop failed: response processing exception");
        try {
            onDone(false, std::string(), aiUserText("AI 回复处理失败，请重试或新建对话。"));
        } catch (...) {
        }
    } catch (...) {
        CCGSL_LOG_ERROR("local agent loop failed: unknown exception");
        try {
            onDone(false, std::string(), "本地 AI 循环发生未知异常");
        } catch (...) {
        }
    }
}

void runLocalAgentLoopInner(const std::vector<AiChatMessage>& history,
                            LocalAgentProgress onProgress, LocalAgentDone onDone)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    // 端点解析:用户未填写自己的 OpenAI 信息时走官方 AI 服务(凭据来自通行证登录下发)。
    // 非 const:402 的跨天恢复会重解析它(见下面 aiQuotaRecoveryFor 那一段)。
    AiEndpoint ep = resolveAiEndpoint();
    if (ep.official && !ep.provisioned) {
        // ★ 免登录体验(需求「用户可以不登陆ccgsl通行证即可享受ai」)的**最后一道兜底**:
        //   本机连一份凭据都没有时,先**尽力拿一份公共池凭据**再决定说什么。本函数已经
        //   在 worker 线程上,可以阻塞;拿不到才按服务端给的**机器码**说状态
        //   (免登录未开放 / 上游干涸 / 当日用尽),**不再一律说"请去登录"** ——
        //   那是登录引导,不是准入条件。
        const ccgsl::ai::AiCredentialResult fresh = ccgsl::ai::ensureOfficialAiCredentialNow();
        ep = resolveAiEndpoint();
        if (ep.official && !ep.provisioned) {
            if (ccgsl::cloud::isLoggedIn()) {
                // 已登录却还是没凭据 ⇒ 这是"账号层暂时不可达",**不是**"没登录"。
                // 文案与会话层那一句逐字节相同(同一个词条 key,绝不再造第二句)。
                onDone(false, std::string(),
                       aiUserText("已登录 CCGSL 通行证,但官方 AI 凭据还没取到(账号服务可能暂时不可达)。"
                                  "请在「AI 开服」页点「重试获取」再试一次;也可以改为在设置 → "
                                  "AI 服务器助手填写自己的 OpenAI 兼容服务信息。"));
            } else {
                const ccgsl::ai::AiAnonState st =
                    ccgsl::ai::aiAnonStateForCredentialErrorCode(fresh.errorCode, fresh.status);
                const char* key = ccgsl::ai::aiAnonFailureKeyForState(st);
                // 没有已知失败码(断网/超时/服务端换了码)⇒ 说"正在获取",不编状态。
                onDone(false, std::string(),
                       aiUserText(key[0] == '\0' ? ccgsl::ai::kAiAnonPreparingText : key));
            }
            return;
        }
    }
    if (ep.obsoleteBaseUrl) {
        // 存量/手输的**已下线自家地址**:不采用。这里必须拦,而不是"能连就试" ——
        // H1 route 2 的整条路径就是"存量配置让新客户端继续打旧后端"。
        CCGSL_LOG_WARNING("local agent: obsolete own-deployment baseUrl refused (host="
                          + httpUrlHost(ep.baseUrl) + ")");
        onDone(false, std::string(), aiUserText(kAiObsoleteAddressText));
        return;
    }
    if (ep.baseUrl.empty() || ep.apiKey.empty()) {
        onDone(false, std::string(), "AI 服务端点无效");
        return;
    }
    const std::string baseUrl = ep.baseUrl;
    // 非 const:402 的跨天恢复会把这一把换成刚取回的新 Key(池子 Key 每天轮换)。
    // 地址/模型不换 —— 同一天里服务端不会改它们,而 payload 已经按本次解析的结果建好了。
    std::string apiKey = ep.apiKey;
    const std::string model = ep.model;
    // Settings tests and real conversations use the same API-root semantics.
    const std::string endpoint = aiChatCompletionsUrl(baseUrl);
    if (endpoint.empty()) {
        onDone(false, std::string(), "AI 服务地址无效，请检查设置中的 API 地址。");
        return;
    }

    // 工具列表(来自本机 MCP):OpenAI 兼容接口的 function name 只允许
    // `^[a-zA-Z0-9_-]+$`(点号**不是**合法字符),所以工具名统一映射 `.` → `_`。
    //
    // ⚠ 这里**曾经**是 `const bool dsStyle = base.find("api.deepseek.com") != npos;`
    // —— 一个按主机名决定"要不要消毒"的谓词。它的两个后果都实测到了:
    //   ① 换任何非 api.deepseek.com 的官方后端(含本仓现在的 deepseek-gateway 实例),
    //      44 个工具名带着点号原样上线,上游直接 HTTP 400
    //      `Invalid 'tools[0].function.name': string does not match pattern…`;
    //      而 tools[] 挂在**每一个 round-0 请求**上,所以是**全部 AI 轮次必失败**,
    //      不只是工具调用(证据:CCGSL-cloudsave-evidence/win-e2e-live-gateway/REPORT.md §2.5)。
    //   ② 按主机名放行 = 缺陷会随下一次换域复活。
    // 因此**删掉谓词、无条件消毒**:映射是双向且完整的(出站 dsName :下方,
    // 入站 dsRestore 在 MCP 分发之前),系统提示与历史消息用同一个开关擦洗,
    // 不会出现"模型照抄点号名"的不一致。**不要**把它改回主机名判断,也不要
    // 加"已知能吃点号的主机"白名单 —— 上游把点号当非法字符是通则,不是个例。
    const auto dsName = [](const std::string& n) {
        return std::regex_replace(n, std::regex(R"(\.)"), "_");
    };
    const auto dsRestore = [](const std::string& n) {
        if (n.rfind("ccgsl_", 0) != 0) {
            return n;
        }
        std::string r = n;
        r.replace(5, 1, ".");
        return r;
    };

    nlohmann::json tools = nlohmann::json::array();
    {
        const nlohmann::json list = CCGSLMcpServer::instance().toolList();
        if (list.is_array()) {
            for (const auto& t : list) {
                if (!t.is_object() || !t.contains("name")) {
                    continue;
                }
                std::string desc = t.value("description", "");
                tools.push_back(nlohmann::json{
                    {"type", "function"},
                    {"function", {{"name", dsName(t.value("name", ""))},
                                  {"description", desc},
                                  {"parameters", t.value("inputSchema", nlohmann::json::object())}}},
                });
            }
        }
    }

    nlohmann::json messages = nlohmann::json::array();
    // 内置技能库索引:模型按需用 ccgsl.read_skill 加载完整说明(只读)。
    std::string skillSection = "【内置技能库】以下技能已随软件附带,处理对应领域前先调用 "
        "ccgsl.read_skill(name) 加载完整说明(只读工具,可直接调用):\n";
    {
        const nlohmann::json idx = ccgsl::skillIndex();
        for (const auto& s : idx) {
            skillSection += "- " + std::string(s.value("name", "")) + ": "
                            + std::string(s.value("description", "")) + "\n";
        }
    }
    // 系统提示里的工具示例统一使用与工具清单一致的名字形式(下划线),
    // 避免模型照抄示例里的点号名造成混乱(与上面的无条件消毒是同一件事的两半)。
    std::string systemPrompt = kLocalSystemPrompt;
    systemPrompt += skillSection;
    // 界面为英语时要求助手全程用英语回复(系统提示本身保持中文,模型仍能理解)。
    if (ccgsl::currentLanguage() == "en_US") {
        systemPrompt += "\n[Language] The app UI language is English. Always reply in English, "
                        "and keep any operation cards, plan blocks and tool arguments in English.\n";
    }
    systemPrompt = std::regex_replace(systemPrompt, std::regex(R"(ccgsl\.)"), "ccgsl_");
    messages.push_back({{"role", "system"}, {"content", systemPrompt}});
    for (const auto& m : history) {
        std::string content = sanitizeUtf8(m.content); // 历史消息统一消毒
        content = std::regex_replace(content, std::regex(R"(ccgsl\.)"), "ccgsl_");
        messages.push_back({{"role", m.role == "assistant" ? "assistant" : "user"},
                            {"content", content}});
    }
    // 模板兼容:多数 OpenAI 兼容服务端(官方 qwen3.5 的 jinja 模板等)要求
    // 对话以 user 消息开头,否则直接 400「No user query found in messages」。
    // 持久化的聊天记录可能以 assistant 消息开头(历史上的失败/提示回复),
    // 这里裁掉开头的 assistant 消息,保证第一条为 user。
    while (messages.size() > 1
           && messages[1].value("role", std::string()) != "user") {
        messages.erase(messages.begin() + 1);
    }
    if (messages.size() <= 1) {
        // 极端情况(历史全被裁掉):补一条占位用户消息,保证模板可渲染。
        messages.push_back({{"role", "user"}, {"content", "请开始。"}});
    }
    CCGSL_LOG_INFO("local agent: messages=" + std::to_string(messages.size())
                   + " first-role=" + messages[1].value("role", std::string()));

    // ---- 上下文治理(每次请求前调用,防上下文膨胀诱发循环调用)----
    // 1) 旧轮次思考内容只保留前缀:最新一条思考需全文(供续写),其余截断。
    // 2) 超长历史按「轮次」(assistant + 其工具结果 + 紧随的用户续写提示)
    //    整体裁掉最旧轮次,保留系统提示与首条用户消息。
    const auto trimOldReasoning = [](nlohmann::json& msgs) {
        std::vector<size_t> idx;
        for (size_t mi = 0; mi < msgs.size(); ++mi) {
            if (msgs[mi].value("role", std::string()) == "assistant"
                && msgs[mi].contains("reasoning_content")) {
                idx.push_back(mi);
            }
        }
        for (size_t k = 0; k + 1 < idx.size(); ++k) {
            const std::string r =
                msgs[idx[k]]["reasoning_content"].get<std::string>();
            if (r.size() > kOldReasoningKeepChars) {
                // 按字符边界截断:直接 substr 可能把多字节字符切半,
                // 下一轮 dump 会抛 type_error.316(生产反馈)。
                msgs[idx[k]]["reasoning_content"] =
                    ccgsl::utf8Truncate(r, kOldReasoningKeepChars) + "(旧思考已截断)";
            }
        }
    };
    const auto compactContext = [](nlohmann::json& msgs) {
        while (msgs.dump().size() > kMaxContextChars && msgs.size() > 3) {
            size_t start = 2;
            while (start < msgs.size()
                   && msgs[start].value("role", std::string()) != "assistant") {
                ++start;
            }
            if (start >= msgs.size()) {
                break; // 没有可裁的 assistant 轮次
            }
            size_t end = start + 1;
            while (end < msgs.size()
                   && msgs[end].value("role", std::string()) == "tool") {
                ++end;
            }
            if (end < msgs.size()
                && msgs[end].value("role", std::string()) == "user") {
                ++end; // 该轮的续写提示一并裁掉
            }
            msgs.erase(msgs.begin() + start, msgs.begin() + end);
        }
    };
    const auto governContext = [&trimOldReasoning, &compactContext](nlohmann::json& msgs) {
        trimOldReasoning(msgs);
        compactContext(msgs);
    };

    std::map<std::string, int> callCount;
    std::map<std::string, std::string> lastResultBySig; // 同一调用上次结果(去重回填)
    bool repeatWarned = false;
    const uint64_t startMs = GetTickCount64();
    const auto performRequest = [&](const nlohmann::json& payload,
                                    uint64_t phaseStart = 0, uint64_t phaseBudget = 0) {
        if (onProgress) onProgress("preview", "");
        const uint64_t now = GetTickCount64();
        const uint64_t elapsed = now - startMs;
        uint64_t remaining = elapsed < kMaxDurationMs ? kMaxDurationMs - elapsed : 0;
        if (phaseBudget != 0) {
            const uint64_t phaseElapsed = now - phaseStart;
            remaining = (std::min)(remaining,
                phaseElapsed < phaseBudget ? phaseBudget - phaseElapsed : uint64_t{0});
        }
        if (remaining == 0) {
            StreamResult expired;
            expired.transportError = ERROR_WINHTTP_TIMEOUT;
            expired.streamError = "request_deadline";
            return expired;
        }
        const int seconds = static_cast<int>((std::min)(uint64_t{kHttpTimeoutSeconds},
            (remaining + 999) / 1000));
        WaitTicker ticker;
        ticker.start(onProgress, ep.official);
        auto result = httpPostStream(endpoint, payload.dump(), apiKey, seconds, [&](std::string_view text) {
            if (onProgress) onProgress("preview", std::string(text));
        });
        if (onProgress && !result.transportComplete) onProgress("preview", "");
        return result;
    };
    bool forcedAnswer = false; // 进入「必须直接文本回答」模式(不再提供工具)
    int reasoningContinuations = 0; // 连续「只输出思考」续写轮计数
    int intentNudges = 0;           // 「宣布意图但未调工具」自动推进轮计数
    int contentNudges = 0;          // 「内容问题凭记忆作答」自动检索提示计数
    // 402 的跨天恢复**整个对话只允许一次**(判据是纯函数 aiQuotaRecoveryFor):
    // 放在轮次里改成"每轮一次"会让一个长对话反复重取凭据 = 打我们自己账号服务的
    // 请求风暴,而 Key 轮换一天只发生一次。
    bool credentialsRefetched = false;
    // 402 恢复里那次重取**成没成**:它决定终态能不能说"今天的公共额度用完了"——
    // 重取失败(太频繁 / 服务暂时不可用 / 网络)时我们**没有证据**证明池子空了。
    bool credentialRefetchFailed = false;
    for (int iter = 0; iter < kMaxRounds; ++iter) {
        if (!repeatWarned) {
            for (const auto& kv : callCount) {
                if (kv.second >= kRepeatCallWarnThreshold) {
                    repeatWarned = true;
                    messages.push_back(
                        {{"role", "user"},
                         {"content", "系统提示:你已多次以相同参数调用工具,其结果不会变化,"
                                     "请不要重复该调用;若还需要其他信息,可以换不同参数或"
                                     "调用其他工具;信息足够时请直接给出最终回答。"}});
                    break;
                }
            }
        }
        if (onProgress) {
            onProgress("progress", "AI 思考中(服务器助手)…");
        }
        // 预算兜底:接近总轮数上限或超总时长时,强制模型直接文本回答
        // (不提供工具,防止无限循环)。
        const bool overBudget = iter >= kMaxRounds - 2
                                || (GetTickCount64() - startMs) > kMaxDurationMs;
        const bool noTools = forcedAnswer || overBudget;
        governContext(messages); // 上下文治理:截旧思考 + 裁最旧轮次
        nlohmann::json payload{
            {"model", model.empty() ? std::string("deepseek-chat") : model},
            {"messages", messages},
            {"max_tokens", ep.official ? kOfficialMaxTokens : kCustomMaxTokens},
            {"stream", true},
        };
        if (!noTools) {
            payload["tools"] = tools;
            payload["tool_choice"] = "auto";
        }
        StreamResult sr;
        sr = performRequest(payload);
        if (sr.streamError == "request_deadline") {
            onDone(false, std::string(), aiUserText("AI 响应等待超时，请稍后重试。"));
            return;
        }
        // 失败分类(纯函数,见 core/CCGSLLocalAgent.h 的 classifyAiHttpFailure):
        // 把"没拿到响应"、"服务端自身后端不可用"、"带机器码的 5xx"、"额度用完"
        // 分开 —— 旧实现把 `httpStatus >= 500` **一律**当瞬时抖动,于是网关刻意掩码的
        // 500(上游 401/402 ⇒ 128 字节 JSON + code:null)会一直重试到 30 分钟预算耗尽
        // (redteam H4)。那个 500 是**确定性**故障:服务端自己的后端不可用。
        bool backendUnavailableGaveUp = false;
        if (!sr.gotResponse || sr.httpStatus >= 500) {
            const AiHttpFailure kind =
                classifyAiHttpFailure(sr.gotResponse ? sr.httpStatus : 0, sr.rawBody);
            if (sr.gotResponse && sr.httpStatus >= 500
                && kind == AiHttpFailure::BackendUnavailable) {
                // ---- 有限重试:3 次尝试 / 90 秒硬上限(退避 5s+10s)----
                // Provider bodies can echo keys or conversation text. Log only
                // structured status; do not dump responses or message history.
                CCGSL_LOG_ERROR("local agent: backend unavailable status="
                                + std::to_string(sr.httpStatus) + " round="
                                + std::to_string(iter));
                bool recovered = false;
                const uint64_t failStartMs = GetTickCount64();
                int backoffSec = 5;
                for (int attempt = 1; attempt < kAiBackendUnavailableTries; ++attempt) {
                    if ((GetTickCount64() - failStartMs) + uint64_t(backoffSec) * 1000
                        >= kAiBackendUnavailableBudgetMs) {
                        break; // 预算独立于整个对话时长(见头文件的说明)
                    }
                    if (onProgress) {
                        onProgress("tool", ep.official
                            ? aiUserText(kAiBackendUnavailableRetryProgress)
                            : std::string("AI 服务无响应,自动重试中…"));
                    }
                    sleepBackoff(backoffSec);
                    sr = performRequest(payload, failStartMs, kAiBackendUnavailableBudgetMs);
                    if (classifyAiHttpFailure(sr.gotResponse ? sr.httpStatus : 0, sr.rawBody)
                        == AiHttpFailure::Ok) {
                        recovered = true;
                        break;
                    }
                    if (!(sr.gotResponse && sr.httpStatus >= 500
                          && classifyAiHttpFailure(sr.httpStatus, sr.rawBody)
                             == AiHttpFailure::BackendUnavailable)) {
                        break; // 状态变了(如变成 402):交给下面的统一处理
                    }
                }
                backendUnavailableGaveUp = !recovered;
            } else if (kind == AiHttpFailure::NetworkUnreachable
                       || kind == AiHttpFailure::RetryableFail) {
                // 连接层抖动(没拿到响应)或带机器码的 5xx:维持原有的长期预算重试
                // (退避 5s→10s→20s,封顶 30s);预算耗尽才交末尾收尾轮。
                bool recovered = false;
                int backoffSec = 5;
                while (!recovered && (GetTickCount64() - startMs) < kMaxDurationMs) {
                    if ((GetTickCount64() - startMs) + uint64_t(backoffSec) * 1000
                        >= kMaxDurationMs) break;
                    if (onProgress) {
                        onProgress("tool", ep.official
                            ? "官方 AI 服务繁忙,自动重试中…"
                            : "AI 服务无响应,自动重试中…");
                    }
                    sleepBackoff(backoffSec);
                    sr = performRequest(payload);
                    const auto nextKind = classifyAiHttpFailure(
                        sr.gotResponse ? sr.httpStatus : 0, sr.rawBody);
                    recovered = nextKind != AiHttpFailure::NetworkUnreachable
                        && nextKind != AiHttpFailure::RetryableFail;
                }
                if (!recovered) {
                    if (sr.streamError == "request_deadline") {
                        onDone(false, std::string(), aiUserText("AI 响应等待超时，请稍后重试。"));
                        return;
                    }
                    if (kind == AiHttpFailure::NetworkUnreachable) {
                        // 预算耗尽且**一次响应都没拿到** ⇒ 这是网络问题,给用户一句
                        // 明确的话(与"服务端后端不可用"分得开),不再发注定失败的收尾轮。
                        CCGSL_LOG_ERROR("local agent: network unreachable until budget end round="
                                        + std::to_string(iter));
                        onDone(false, std::string(), aiUserText(
                            aiUserMessageKeyForApiFailure("", 0, ep.official)));
                        return;
                    }
                    CCGSL_LOG_ERROR("local agent: no response until budget end round="
                                    + std::to_string(iter));
                    break; // 预算耗尽:交给末尾强制文本回答收尾轮
                }
            }
        }
        if (backendUnavailableGaveUp) {
            // 收场前重判一次:最后一次响应可能已经不是"后端不可用"(那样必须走下面的
            // 统一处理,例如它变成了 402 额度用完)。
            if (sr.gotResponse && sr.httpStatus >= 500
                && classifyAiHttpFailure(sr.httpStatus, sr.rawBody)
                   == AiHttpFailure::BackendUnavailable) {
                CCGSL_LOG_ERROR("local agent: backend unavailable until bounded budget end round="
                                + std::to_string(iter));
                // **绝不**把原始 JSON 交给用户(旧实现就是在这里把服务端包络当文案)。
                onDone(false, std::string(), aiUserText(
                    aiUserMessageKeyForApiFailure("", sr.httpStatus, ep.official)));
                return;
            }
        }
        if (sr.streamError == "request_deadline") {
            onDone(false, std::string(), aiUserText("AI 响应等待超时，请稍后重试。"));
            return;
        }
        // ---- 429 + concurrency_limit_exceeded:**排队中**(进度状态,不是失败)--------
        // 需求「…最多两个人同时使用,别的要排队…」:网关的并发闸门会先按 queue_wait_ms
        // 真等一轮,等不到才回 429 ⇒ 这里要说的是"在排队",不是「请求过于频繁(已被
        // 限流)」。预算 = kAiQueuedRetries 次、固定间隔 —— **忽略**包络里写死的
        // `Retry-After: 1`(它与真实队列窗口无关,照它重试就是每秒一次的请求风暴,
        // PLAN §4「Retry-After is a lie」)。
        if (sr.gotResponse
            && classifyAiHttpFailure(sr.httpStatus, sr.rawBody) == AiHttpFailure::Queued) {
            CCGSL_LOG_ERROR("local agent: queued (concurrency gate) status=429 round="
                            + std::to_string(iter));
            bool admitted = false;
            for (int attempt = 1; attempt <= kAiQueuedRetries && !admitted; ++attempt) {
                if (onProgress) {
                    onProgress("tool", aiUserText(kAiQueuedText)); // 角落角标 = "排队中…"
                }
                std::this_thread::sleep_for(std::chrono::seconds(kAiQueuedRetryBackoffSec));
                sr = performRequest(payload);
                admitted = classifyAiHttpFailure(sr.gotResponse ? sr.httpStatus : 0, sr.rawBody)
                           != AiHttpFailure::Queued;
            }
            if (!admitted) {
                // 排不进队列:如实说"在排队、稍后再来"。**不是**失败弹窗(没有坏,只是没轮到他),
                // UI 侧按同一句文案走"排队"那一支(不给「前往设置」)。
                onDone(false, std::string(), aiUserText(kAiQueuedText));
                return;
            }
        }
        // ---- 402:**跨天轮换恢复**(重取凭据一次 + 原样再发一次)------------------
        // 公共池的 Key 每天轮换(PLAN §2)⇒ 手里那份昨天的 Key 今天第一次请求会拿到
        // 402 insufficient_balance。旧实现把 402 当**终态**且从不重试,于是"跨天"在
        // 用户眼里就是"你的额度用完了"。判据是**纯函数** aiQuotaRecoveryFor()
        // (可在 macOS 上单编单跑,scripts/pure_logic_ai_anon_pool_test.cpp):
        //   官方通道 + 这次对话还没重取过 ⇒ RefetchAndRetry;其余一律 Terminal。
        // **恰好一次**由那一行判据钉死(置位后连"再试一次"的机会都没有),不是靠读代码。
        if (sr.gotResponse
            && classifyAiHttpFailure(sr.httpStatus, sr.rawBody) == AiHttpFailure::QuotaExhausted
            && aiQuotaRecoveryFor(ep.official, credentialsRefetched)
                   == AiQuotaRecovery::RefetchAndRetry) {
            credentialsRefetched = true; // ★ 先置位:下面这条路径**绝不可能**走第二遍
            const bool anonNow = ai::loadEffectiveAiAccount().anonymous;
            CCGSL_LOG_ERROR("local agent: 402 credential recovery status="
                            + std::to_string(sr.httpStatus) + " round="
                            + std::to_string(iter) + " anon=" + (anonNow ? "1" : "0"));
            if (onProgress) {
                // 账号那条沿用**已有的**词条(不另造一句);匿名那条说要"正在获取免登录凭据"
                // ——对没有账号的人,"重新获取凭据"这句话不成立。
                onProgress("tool", anonNow ? aiUserText(ai::kAiAnonPreparingText)
                                           : aiUserText("正在重新获取官方 AI 凭据…"));
            }
            const ai::AiCredentialResult fresh = ai::refetchOfficialAiCredentialNow();
            credentialRefetchFailed = !fresh.ok || fresh.account.virtualKey.empty();
            if (!credentialRefetchFailed) {
                apiKey = fresh.account.virtualKey; // 只换 Key(地址/模型本对话已定)
                sr = performRequest(payload);
            }
            // 拿不到新凭据也不循环:落到下面的终态分支,按凭据模式给文案。
            // 残留(**如实记下**):这次重试若反过来拿到 429(有人刚占了池子的席位),
            // 本轮不再补一次"排队重试"循环,而是走下面的统一映射 —— 文案仍然是
            // kAiQueuedText(排队),只是少了进度角标那一眼;下一轮会重新走排队分支。
        }
        // 非 200 响应:机器码进判定、**原始细节只进日志**。
        // errCode = `error.code`(契约);errDetail = 服务端原文(易变、可能含内部细节,
        // 因此**绝不允许**出现在用户可见文案里 —— 旧实现正是把它当文案打印出去了,
        // 而且 code 为 JSON null 时取值抛异常、catch 里直接把整段 JSON 当文案)。
        std::string errCode;
        if (sr.gotResponse && (sr.httpStatus != 200 || sr.streamError == "upstream_error")) {
            errCode = aiFailureCodeFromBody(sr.rawBody);
        }
        // ---- 额度用完(HTTP 402 / insufficient_balance)------------------------
        // 判据:**状态码 402 或机器码 insufficient_balance**(经 classifyAiHttpFailure
        // 单点判定)。为什么不按 Content-Type 分支:这一层根本不暴露 Content-Type,
        // 而且实测同一个 401 状态码下网关会给出**两种完全不同的体**
        // (129 字节 JSON 包络 / 31 字节 text/plain),按内容类型判类型必错。
        // 兜底再扫一次裸体:有些中间层会把 JSON 包络换成纯文本透传。
        if (classifyAiHttpFailure(sr.gotResponse ? sr.httpStatus : 0, sr.rawBody)
            == AiHttpFailure::QuotaExhausted) {
            // 文案按**凭据模式**选(唯一一份选择 = 纯函数 aiQuotaTerminalTextFor):
            //   · 账号凭据 ⇒ 产品定稿那一句,**逐字节不变**(连 trs() 都不套 —— 这条
            //     路径今天就是原样发中文,本轮不动它,免得顺手改了别的用户看到的话);
            //   · 匿名凭据 ⇒ 公共池那句(「今天的公共体验额度已用完(多人共享…)」)。
            //     **绝不**对没有账号的人说「请自行配置api以继续使用Agent」:那对他既不
            //     是事实(他没有试用额度),也不是他做不到的事里最该做的一件(R19)。
            const bool anonNow = ep.official && ai::loadEffectiveAiAccount().anonymous;
            CCGSL_LOG_ERROR("local agent: quota exhausted status="
                            + std::to_string(sr.httpStatus) + " round="
                            + std::to_string(iter) + " anon=" + (anonNow ? "1" : "0"));
            // **绝不重试**:额度用完不是瞬时态(不像"模型冷加载"),重试只会把界面
            // 卡在「自动重试中」并反复失败。文案已由产品定稿,逐字照写
            // (常量在 CCGSLLocalAgent.h,UI 侧引用同一个常量做判定与展示)。
            const char* key = ep.official ? aiQuotaTerminalTextFor(anonNow)
                : aiUserMessageKeyForApiFailure("insufficient_quota", sr.httpStatus, false);
            if (anonNow && credentialRefetchFailed) {
                // 重取没成功、而且服务端给了**暂时性**的机器码(太频繁 / 暂时不可用 /
                // 网络不通)⇒ 不许说"今天的公共额度用完了":池子可能还有钱,只是我们
                // 没换成今天那把 Key。这时给的是那个机器码对应的话(稍后重试)。
                const char* failKey = ai::aiAnonFailureKeyForState(ai::aiLastAnonFetchState());
                if (failKey[0] != '\0') {
                    key = failKey;
                }
            }
            onDone(false, std::string(), ep.official && !anonNow ? std::string(key) : aiUserText(key));
            return;
        }
        if (sr.httpStatus != 200 || sr.streamError == "upstream_error") {
            CCGSL_LOG_ERROR("local agent: api error round=" + std::to_string(iter)
                            + " status=" + std::to_string(sr.httpStatus));
            // 5xx retries have already been classified above. Provider prose
            // such as "loading" must not turn a terminal 401/403 into a retry.
            onDone(false, std::string(), aiUserText(
                aiUserMessageKeyForApiFailure(errCode, sr.httpStatus, ep.official)));
            return;
        }
        // A response header (200) is not proof of a complete answer. In
        // particular, never run tool calls reconstructed from a broken stream.
        if (!sr.transportComplete || !sr.parseOk) {
            CCGSL_LOG_ERROR("local agent: incomplete response round=" + std::to_string(iter)
                + " status=" + std::to_string(sr.httpStatus)
                + " winerr=" + std::to_string(sr.transportError));
            onDone(false, std::string(), aiUserText(
                sr.streamError == "invalid_endpoint"
                    ? "AI 服务地址无效，请检查设置中的 API 地址。"
                    : "AI 回复中断或格式异常，未执行本轮操作，请重试。"));
            return;
        }
        const std::string content = sr.content;
        const std::string reasoning = sr.reasoning;
        if (!reasoning.empty() && onProgress) {
            onProgress("thinking", reasoning);
        }
        nlohmann::json toolCalls = sr.toolCalls;
        const bool hasTools = toolCalls.is_array() && !toolCalls.empty();
        if (hasTools && !aiToolCallsMayExecute(sr.transportComplete, sr.parseOk, sr.finish)) {
            onDone(false, std::string(), aiUserText(
                "AI 回复中断或格式异常，未执行本轮操作，请重试。"));
            return;
        }
        const bool wantsTools = hasTools;
        if (!wantsTools) {
            if (content.empty()) {
                // 推理模型:本轮只输出了思考过程(finish_reason=length)。
                // 把思考回传并要求直接输出答案,下一轮拿到正文;连续续写
                // 超过上限则停止提供工具强制收尾,防止「思考 → 续写」空转。
                if (!reasoning.empty() && sr.finish == "length") {
                    if (forcedAnswer) {
                        // 已进入强制回答模式仍只输出思考:直接终止,避免空转。
                        onDone(false, std::string(),
                               "模型持续输出思考过程但未给出正文,请稍后重试或更换模型。");
                        return;
                    }
                    ++reasoningContinuations;
                    messages.push_back({{"role", "assistant"},
                                        {"content", ""},
                                        {"reasoning_content", reasoning}});
                    messages.push_back(
                        {{"role", "user"},
                         {"content", "请基于以上思考直接输出最终回答,"
                                     "不要再输出思考过程。"}});
                    if (reasoningContinuations > kMaxReasoningContinuations) {
                        forcedAnswer = true; // 连续思考续写过多:不再提供工具
                    }
                    continue;
                }
                onDone(false, std::string(), "模型未返回内容");
                return;
            }
            static const std::regex kIntentToAct(R"(我来|让我|首先|接下来|马上|即将|需要先)");
            static const std::regex kActionRequest(
                R"(创建|安装|下载|启动|停止|配置|修改|删除|开服|查询|检查|列出|读取|备份|更新|部署|设置|帮我|执行)");
            std::string lastUserText;
            for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
                if (it->value("role", std::string()) == "user") {
                    lastUserText = it->value("content", "");
                    break;
                }
            }
            const bool taskRequest = std::regex_search(lastUserText, kActionRequest);
            if (!noTools && taskRequest && intentNudges < kMaxIntentNudges
                && std::regex_search(content, kIntentToAct)) {
                ++intentNudges;
                messages.push_back({{"role", "assistant"}, {"content", content}});
                messages.push_back(
                    {{"role", "user"},
                     {"content", "请继续:直接调用工具执行上述步骤,不要只做计划;"
                                 "全部完成后直接给出最终回答。"}});
                continue;
            }
            // 内容检索兜底:用户问的是 Minecraft 内容(模组/百科/机制等),
            // 而本轮全程未调用过任何工具、直接凭训练记忆作答时,提示其先走
            // ccgsl.mc_search 实时检索或 ccgsl.read_skill 加载技能(次数受限)。
            static const std::regex kContentQuestion(
                R"(模组|插件|整合包|百科|光影|材质|数据包|命令|红石|合成|附魔|村民|群系|版本更新|快照|方块|生物|玩法)");
            int totalCalls = 0;
            for (const auto& kv : callCount) {
                totalCalls += kv.second;
            }
            if (!noTools && totalCalls == 0 && contentNudges < kMaxContentNudges
                && std::regex_search(lastUserText, kContentQuestion)) {
                ++contentNudges;
                messages.push_back({{"role", "assistant"}, {"content", content}});
                messages.push_back(
                    {{"role", "user"},
                     {"content", "以上回答使用了训练记忆:请先调用 ccgsl.mc_search "
                                 "实时查询相关内容(MC百科/Modrinth/wiki 聚合),或先用 "
                                 "ccgsl.read_skill 加载对应技能,再重新回答;"
                                 "实时查询结果优先于训练记忆。"}});
                continue;
            }
            onDone(true, content, std::string());
            return;
        }
        if (noTools) {
            // 强制回答模式下模型不应再有工具调用(无工具可调);
            // 有正文就直接返回,否则安全收尾。
            onDone(true, content.empty() ? std::string("(已停止工具调用,模型未给出正文)") : content,
                   std::string());
            return;
        }
        // 组装 assistant 消息并回填工具结果。
        nlohmann::json assistantMsg{
            {"role", "assistant"},
            {"content", content},
            {"tool_calls", toolCalls},
        };
        if (!reasoning.empty()) {
            assistantMsg["reasoning_content"] = reasoning;
        }
        messages.push_back(assistantMsg);
        bool anyExecuted = false;
        for (const auto& tc : toolCalls) {
            const nlohmann::json fn = tc.value("function", nlohmann::json::object());
            const std::string rawName = fn.value("name", "");
            if (rawName.empty()) {
                continue; // 流式组装的异常槽位(缺 name):跳过,不产生坏消息
            }
            const std::string name = dsRestore(rawName);
            const auto arguments = fn.find("arguments");
            const auto args = arguments != fn.end() && arguments->is_string()
                ? nlohmann::json::parse(arguments->get_ref<const std::string&>(), nullptr, false)
                : nlohmann::json(nlohmann::json::value_t::discarded);
            if (!args.is_object()) {
                onDone(false, std::string(), aiUserText(
                    "AI 回复中断或格式异常，未执行本轮操作，请重试。"));
                return;
            }
            const std::string sig = name + "||" + args.dump();
            callCount[sig] = callCount[sig] + 1;
            // 深度思考允许反复调用不同工具,也允许同一调用多次确认
            // (如轮询服务器启动状态);仅当「同一工具 + 同一参数」重复
            // 执行 6 次(结果必然相同)时判定卡死:下一轮进入强制文本回答。
            if (callCount[sig] >= kExactRepeatForceAnswer) {
                forcedAnswer = true;
            }

            std::string resultText;
            const bool isWrite = ccgsl::mcptools::isWriteTool(name);
            // Text such as "QA_OK" or "不同意" is not approval. Mutations from
            // the model always use the existing explicit operation-card path.
            if (isWrite) {
                resultText = "该操作(" + name + ")是写操作,不能直接执行。请先输出 "
                             "[CCGSL_OP]…[/CCGSL_OP] 操作卡(含 title/summary/tools "
                             "完整参数)让用户点击同意,由软件代为执行;如需补充信息可先"
                             "调用只读工具查询。";
            } else {
                if (onProgress) {
                    onProgress("tool", toolAction(name));
                }
                // 经本机 MCP 直接执行(同步;慢工具如下载/安装会阻塞本循环,但这是
                // 服务器助手模式,不存在隧道心跳问题)。
                const std::string reqId = "local-" + std::to_string(iter);
                const nlohmann::json req{
                    {"jsonrpc", "2.0"},
                    {"id", reqId},
                    {"method", "tools/call"},
                    {"params", {{"name", name}, {"arguments", args}}},
                };
                std::string resp;
                try {
                    resp = CCGSLMcpServer::instance().handleRequest(req.dump());
                } catch (const std::exception& e) {
                    resp = nlohmann::json{
                        {"jsonrpc", "2.0"},
                        {"id", reqId},
                        {"error", {{"code", -32603},
                                   {"message", std::string("本地执行失败: ") + e.what()}}},
                    }.dump();
                } catch (...) {
                    resp = nlohmann::json{
                        {"jsonrpc", "2.0"},
                        {"id", reqId},
                        {"error", {{"code", -32603}, {"message", "本地执行失败: 未知异常"}}},
                    }.dump();
                }
                try {
                    const nlohmann::json rd = nlohmann::json::parse(resp);
                    const auto rc = rd.value("result", nlohmann::json::object());
                    const auto contents = rc.value("content", nlohmann::json::array());
                    if (contents.is_array() && !contents.empty()
                        && contents[0].is_object()) {
                        resultText = contents[0].value("text", resp);
                    } else if (rd.contains("error")) {
                        resultText = rd["error"].value("message", resp);
                    } else {
                        resultText = resp;
                    }
                } catch (...) {
                    resultText = resp;
                }
                anyExecuted = true;
            }
            // 统一消毒:工具结果可能混入第三方网页的 GBK 等字节,非法序列
            // 替换为 U+FFFD,否则下一轮 dump 会抛 type_error.316 带崩循环。
            resultText = sanitizeUtf8(resultText);
            if (resultText.size() > kToolResultTruncateBytes) {
                resultText = ccgsl::utf8Truncate(resultText, kToolResultTruncateBytes) + "(截断)";
            }
            // 结果去重:同一调用两次返回完全相同时,不再把大段重复内容
            // 塞进上下文(防膨胀),而是直接告诉模型结果没变、换参数或收尾。
            const auto prevIt = lastResultBySig.find(sig);
            if (prevIt != lastResultBySig.end() && prevIt->second == resultText) {
                resultText = "(工具执行结果与上一轮完全相同:请不要重复该调用;"
                             "如需其他信息请更换参数或调用其他工具,信息已足够请直接给出最终回答。)";
            } else {
                lastResultBySig[sig] = resultText;
            }
            int totalCalls = 0;
            for (const auto& kv : callCount) {
                totalCalls += kv.second;
            }
            if (forcedAnswer) {
                resultText += "\n(该调用已重复多次;下一轮将不再提供工具,"
                              "请直接给出最终回答。)";
            } else if (anyExecuted && totalCalls >= kManyToolCalls) {
                resultText += "\n(已执行大量工具调用;请综合已有结果直接给出最终回答,"
                              "不要再调用工具。)";
            } else if (anyExecuted && callCount.size() >= 2) {
                resultText += "\n(工具已执行完毕;若信息已足够请直接给出最终回答,"
                              "不要再重复调用工具。)";
            }
            messages.push_back({{"role", "tool"},
                                {"tool_call_id", tc.value("id", rawName)},
                                {"content", resultText}});
        }
    }
    // 总轮数/时长预算用尽:最后尝试一轮强制文本回答(无工具,流式)。
    {
        governContext(messages); // 收尾轮同样做上下文治理
        nlohmann::json payload{
            {"model", model.empty() ? std::string("deepseek-chat") : model},
            {"messages", messages},
            {"max_tokens", ep.official ? kOfficialMaxTokens : kCustomMaxTokens},
            {"stream", true},
        };
        messages.push_back(
            {{"role", "user"},
             {"content", "对话轮次已达上限。请基于已有信息直接输出最终回答,"
                         "不得再调用任何工具。"}});
        payload["messages"] = messages;
        StreamResult sr;
        sr = performRequest(payload);
        if (sr.gotResponse && sr.httpStatus == 200 && sr.transportComplete && sr.parseOk
            && !sr.content.empty()) {
            onDone(true, sr.content, std::string());
            return;
        }
    }
    onDone(false, std::string(),
           "对话轮次已达上限(任务较复杂,已执行多轮工具调用),请简化问题或稍后重试。");
}

// 见头文件里 migrateLegacyAiSettings() 的语义说明。这里只做两件事:判形态、改配置。
// 一次性:改完之后形态就不再命中(幂等,重复启动不会重复写盘、也不会重复提示)。
// 绝不抛异常(启动路径上的函数;任何失败只记日志)。
AiLegacyMigrationResult migrateLegacyAiSettings()
{
    AiLegacyMigrationResult res;
    try {
        auto& cfg = CCGSLConfigManager::instance();
        const std::string baseUrl = trim(cfg.value("AiDirect", "baseUrl", ""));
        const std::string apiKey = cfg.value("AiDirect", "apiKey", "");
        const bool obsoleteAddr =
            !baseUrl.empty()
            && aiAddressIsObsoleteOwnDeployment(baseUrl, std::string(kOfficialAiBaseUrl));
        if (obsoleteAddr) {
            cfg.setString("AiDirect", "baseUrl", "");
            // 凭据与它的主机是一体的:旧官方通道的共享 Key 正是被粘在这里的。
            if (!apiKey.empty()) {
                cfg.setString("AiDirect", "apiKey", "");
                res.legacyCredentialCleared = true;
            }
            // 模型复位(只读自有通道的键):留着旧值会在用户下次填自己的地址时代入
            // 一个属于旧后端的模型名。
            const std::string model = trim(cfg.value("AiDirect", "model", ""));
            if (!model.empty() && model != "deepseek-chat") {
                cfg.setString("AiDirect", "model", "deepseek-chat");
            }
            res.changed = true;
            res.obsoleteAddressCleared = true;
            // ⚠ 日志只写"迁移发生了"与旧地址的 **host**(用户手填的自由文本可能带
            //    userinfo/查询串,原样写会把它抄进日志)。
            CCGSLLogger::instance().warning(
                "ai settings migration: 已下线的自家地址已清除(旧 host="
                + [&baseUrl]() {
                      std::string p = baseUrl;
                      const size_t scheme = p.find("://");
                      if (scheme != std::string::npos) {
                          p = p.substr(scheme + 3);
                      }
                      const size_t cut = p.find_first_of("/?#");
                      if (cut != std::string::npos) {
                          p = p.substr(0, cut);
                      }
                      const size_t at = p.rfind('@');
                      if (at != std::string::npos) {
                          p = p.substr(at + 1);
                      }
                      if (p.size() > 64) {
                          p = p.substr(0, 64);
                      }
                      return p.empty() ? std::string("(unknown)") : p;
                  }()
                + "); 已切回官方 AI 服务通道");
        } else if (baseUrl.empty() && aiLooksLikeLegacyInternalCredential(apiKey)) {
            // 地址为空 + 凭据是旧内部凭据的形态 ⇒ 它会被发往自有通道的兜底地址
            // (对那个服务商无效,而且把旧内部凭据交给了第三方)。清掉。
            // ⚠ 有明确第三方地址时**不动**任何东西(用户自己的网关可能就用 user:pass)。
            cfg.setString("AiDirect", "apiKey", "");
            res.changed = true;
            res.legacyCredentialCleared = true;
            CCGSLLogger::instance().warning(
                "ai settings migration: 旧内部形状的 AI 凭据已清除(未写入任何凭据内容)");
        }
    } catch (...) {
        CCGSLLogger::instance().warning("ai settings migration failed (ignored)");
    }
    if (res.changed) {
        legacyMigrationPending() = res;
    }
    return res;
}

AiLegacyMigrationResult takeAiLegacyMigrationResult()
{
    // 一次性交出(主窗口就绪后取走并弹一次提示)。
    AiLegacyMigrationResult out = legacyMigrationPending();
    legacyMigrationPending() = AiLegacyMigrationResult{};
    return out;
}

AiEndpoint resolveAiEndpoint()
{
    auto& cfg = CCGSLConfigManager::instance();
    AiEndpoint ep;
    ep.apiKey = trim(cfg.value("AiDirect", "apiKey", ""));
    if (ep.apiKey.empty()) {
        // 官方 AI 服务(用户未填写自己的 OpenAI 信息时自动回退)。
        // ★ 地址与模型来自**本机生效的凭据缓存**(DPAPI ai_account.bin 或
        //   ai_account_anon.bin),不来自配置、更不来自编译期共享 Key。用户全程不需要
        //   知道/填写服务器地址 —— 与云存档"地址入口从用户界面移除"同一口径。
        //   ⚠ 必须走 loadEffectiveAiAccount():未登录时生效的是**公共池**凭据 ——
        //   只读账号文件会让"免登录也能用 AI"在最后一步断掉(凭据拿到了却不被使用,
        //   表现为"一直在获取凭据"却永远不通)。
        //   没有凭据时:apiKey 留空 + provisioned=false,**绝不回退到任何共享凭据**
        //   (旧实现的 kOfficialAiApiKey 已整行删除,符号不存在 ⇒ 回退也无从写起)。
        ep.official = true;
        const ai::AiAccount acct = ai::loadEffectiveAiAccount();
        ep.provisioned = !acct.virtualKey.empty();
        ep.apiKey = acct.virtualKey;
        // 服务端没下发的那一项才用编译期兜底(换域/换模型不需要发版;兜底只为
        // "服务端字段缺失"这一种情况服务)。
        ep.baseUrl = acct.baseUrl.empty() ? std::string(kOfficialAiBaseUrl) : acct.baseUrl;
        ep.model = acct.model.empty() ? std::string(kOfficialAiModel) : acct.model;
    } else {
        ep.official = false;
        ep.provisioned = false;
        // 自备服务商:地址/模型/Key 全来自用户配置(设置页可填)。
        // baseUrl 的**默认值**已改成空串(见 core/CCGSLConfigDefaults.cpp 的 AiDirect 段),
        // 空则用同一个兜底地址 —— 与旧行为逐字一致,避免"填了 Key 忘填地址"退化。
        ep.baseUrl = trim(cfg.value("AiDirect", "baseUrl", ""));
        if (ep.baseUrl.empty()) {
            ep.baseUrl = kSelfHostedDefaultBaseUrl;
        }
        // 已下线的自家地址(存量旧官方域,或用户手输的):**标记**,由 Agent 循环拒绝。
        // 判据是形态(自家域名 + 不是当前官方地址),不是写死的旧域名 —— 理由见头文件。
        else if (aiAddressIsObsoleteOwnDeployment(ep.baseUrl, std::string(kOfficialAiBaseUrl))) {
            ep.obsoleteBaseUrl = true;
        }
        ep.model = cfg.value("AiDirect", "model", "deepseek-chat");
        if (ep.model.empty()) {
            ep.model = "deepseek-chat";
        }
    }
    return ep;
}

std::string selfHostedDefaultBaseUrl()
{
    return kSelfHostedDefaultBaseUrl;
}

std::string officialAiModel()
{
    // 官方通道的模型由服务端下发(见 resolveAiEndpoint);这个方法保留给
    // "还没拿到凭据时也要展示一个模型名"的界面(设置页状态行),所以先看缓存、
    // 再回退常量 —— 保证服务端换模型时界面跟着变,不需要发版。
    // ⚠ 同样走"生效凭据":未登录时生效的是公共池凭据(它一样带服务端下发的 model)。
    const ai::AiAccount acct = ai::loadEffectiveAiAccount();
    return acct.model.empty() ? std::string(kOfficialAiModel) : acct.model;
}

bool aiUsingOfficialServer()
{
    return trim(CCGSLConfigManager::instance().value("AiDirect", "apiKey", "")).empty();
}

bool aiServiceReady()
{
    // "未配置自有服务商" + "本机有生效凭据" = 官方通道真的可用。
    // 与 aiUsingOfficialServer() 的分工:那个只回答"走哪条通道",这个回答
    // "官方通道现在能不能用"。
    // ⚠ 本轮之后**未登录也可以为真**:未登录时生效凭据是公共池那份
    //   (ai_account_anon.bin),它同样让官方通道可用 —— 这一行就是需求
    //   「不登陆即可享受 ai」在"可用性判据"上的落点。
    return aiUsingOfficialServer() && ai::isAiAccountReady();
}

// 官方 AI 只响应用户消息或显式连接测试，不发周期性计费保活请求。

bool aiTermsAccepted()
{
    return CCGSLConfigManager::instance().boolValue("AiDirect", "officialTermsAccepted", false);
}

void acceptAiTerms()
{
    CCGSLConfigManager::instance().setBool("AiDirect", "officialTermsAccepted", true);
    CCGSL_LOG_INFO("official AI terms accepted");
}

} // namespace ccgsl
