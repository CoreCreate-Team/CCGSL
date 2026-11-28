#include "pch.h"
#include "CCGSLAiSession.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <regex>

#include "CCGSLAiAccount.h" // 额度用完(服务端下发的 exhausted)拦截新对话
#include "CCGSLCloudAccount.h" // cloud::isLoggedIn(区分「未登录」与「凭据没取到」)
#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLI18n.h" // trs:新增/改动的用户可见文案必须中英各一份词条
#include "CCGSLLocalAgent.h"
#include "CCGSLLogger.h"

namespace ccgsl {

namespace {

constexpr auto kChatHistoryFile = "CCGSL/AI/chat_history.json";

bool isBlankText(const std::string& s)
{
    return std::all_of(s.begin(), s.end(),
                       [](unsigned char c) { return std::isspace(c) != 0; });
}

std::string trimCopy(const std::string& s)
{
    const auto notSpace = [](unsigned char c) { return std::isspace(c) == 0; };
    std::string t = s;
    t.erase(t.begin(), std::find_if(t.begin(), t.end(), notSpace));
    t.erase(std::find_if(t.rbegin(), t.rend(), notSpace).base(), t.end());
    return t;
}

// 解析 [CCGSL_TAG] … [/CCGSL_TAG] 块(跨行,多个块取第一个合法块):
// 单一实现供 PLAN 与 OP 两类操作块共用。容错 = 剥 markdown 代码围栏 +
// 修尾逗号;validate 通过则输出块内 JSON 文本,display 返回剥掉该块的
// 正文。
void extractTaggedJsonBlock(const std::string& raw, const std::regex& tagRe,
                            const std::function<bool(const nlohmann::json&)>& validate,
                            std::string& display, std::string& jsonOut)
{
    display = raw;
    jsonOut.clear();
    try {
        std::sregex_iterator it(raw.begin(), raw.end(), tagRe);
        const std::sregex_iterator end;
        for (; it != end; ++it) {
            std::string t = trimCopy((*it)[1].str());
            if (t.size() >= 6 && t.rfind("```", 0) == 0) {
                const size_t nl = t.find('\n');
                if (nl != std::string::npos) {
                    t = t.substr(nl + 1);
                    const size_t fence = t.rfind("```");
                    if (fence != std::string::npos) {
                        t = t.substr(0, fence);
                    }
                    t = trimCopy(t);
                }
            }
            t = std::regex_replace(t, std::regex(R"(,\s*\})"), "}");
            t = std::regex_replace(t, std::regex(R"(,\s*\])"), "]");
            try {
                const auto doc = nlohmann::json::parse(t);
                if (validate(doc)) {
                    jsonOut = t;
                    break;
                }
            } catch (...) {
            }
        }
        display = std::regex_replace(raw, tagRe, "");
    } catch (...) {
    }
}

bool isProcessLine(const std::string& rawLine)
{
    const std::string t = trimCopy(rawLine);
    if (t.empty() || t.size() > 120) {
        return false;
    }
    if (t[0] == '#' || t[0] == '*' || t[0] == '-' || t[0] == '|'
        || t[0] == '>' || t[0] == '`') {
        return false;
    }
    if (t.find("[CCGSL_PLAN]") != std::string::npos) {
        return false;
    }
    static const std::vector<std::regex> kProc = {
        std::regex(R"(^让我(先)?(查|检查|分析|看看|搜索|获取|调用|确认|梳理|思考|读取|核实))"),
        std::regex(R"(^我先(查|检查|分析|调用|确认|思考|看看|搜索|读取|获取|规划|梳理|核实))"),
        std::regex(R"(^我先(来|要|准备)?(查|检查|调用|连接|搜索|读取|分析|获取|核实|规划|思考|看看))"),
        std::regex(R"(^我(需要|准备|正在|尝试|重试|来)(先)?(查|检查|调用|连接|搜索|读取|分析|获取|核实|规划))"),
        std::regex(R"(^(正在|稍等|请稍等|等我一?下|马上))"),
        std::regex(R"(工具.{0,10}(无法连接|不可用|超时|失败|无响应|暂时))"),
        std::regex(R"((检测|检查|查询|调用|连接|下载|安装|搜索|读取|分析|获取|请求).{0,6}(超时|失败|无法|不可用|无响应|中断)(了)?)"),
        std::regex(R"(^我重试|^重试一下|^再试一次)"),
        std::regex(R"((调用|查询|检查|读取|搜索|连接)(了|过)?(ccgsl\.)?[a-z_]+(工具|接口)?)"),
    };
    for (const auto& re : kProc) {
        if (std::regex_search(t, re)) {
            return true;
        }
    }
    return false;
}

} // namespace

CCGSLAiSession& CCGSLAiSession::instance()
{
    static CCGSLAiSession s;
    return s;
}

std::string CCGSLAiSession::sessionId() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessionId;
}

std::vector<AiChatMessage> CCGSLAiSession::history() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_history;
}

std::string CCGSLAiSession::planJson() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_planJson;
}

std::string CCGSLAiSession::opJson() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_opJson;
}

bool CCGSLAiSession::busy() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_busy;
}

std::string CCGSLAiSession::streamBody() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_bodyBuffer;
}

std::string CCGSLAiSession::streamFold() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_foldBuffer;
}

bool CCGSLAiSession::planRetryUsed() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_planRetry;
}

uint64_t CCGSLAiSession::addListener(ChangeCb cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t token = m_token++;
    m_listeners.push_back({token, std::move(cb)});
    return token;
}

void CCGSLAiSession::removeListener(uint64_t token)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_listeners.erase(
        std::remove_if(m_listeners.begin(), m_listeners.end(),
                       [token](const Listener& l) { return l.token == token; }),
        m_listeners.end());
}

void CCGSLAiSession::fire(int what)
{
    std::vector<ChangeCb> cbs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& l : m_listeners) {
            cbs.push_back(l.cb);
        }
    }
    for (const auto& cb : cbs) {
        try {
            cb(what);
        } catch (...) {
        }
    }
}

void CCGSLAiSession::persist(const std::string& role, const std::string& content)
{
    try {
        const std::string sid = sessionId();
        nlohmann::json msgs = nlohmann::json::array();
        for (const auto& m : history()) {
            msgs.push_back({{"role", m.role}, {"content", m.content}});
        }
        writeFile(dataPath(kChatHistoryFile),
                  nlohmann::json{{"session_id", sid}, {"messages", msgs}}.dump());
    } catch (...) {
    }
}

// 解析 [CCGSL_PLAN] … [/CCGSL_PLAN] 方案块(跨行)。
// 容错:剥 markdown 代码围栏、去尾逗号、多个块取第一个合法块。
void CCGSLAiSession::parsePlanBlock(const std::string& raw, std::string& display,
                                    std::string& planJson)
{
    static const std::regex kPlan(R"(\[CCGSL_PLAN\]([\s\S]*?)\[/CCGSL_PLAN\])");
    extractTaggedJsonBlock(raw, kPlan, [](const nlohmann::json& doc) {
        return doc.is_object() && doc.contains("server_name")
               && doc["server_name"].is_string();
    }, display, planJson);
}

// 过程叙述句启发式折叠(句级切分)。
void CCGSLAiSession::splitProcessText(const std::string& text, std::string& body,
                                      std::string& process)
{
    body.clear();
    process.clear();
    std::vector<std::string> bodyParts, procParts;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t nl = text.find('\n', start);
        const std::string line = (nl == std::string::npos)
                                     ? text.substr(start)
                                     : text.substr(start, nl - start);
        const std::string t = trimCopy(line);
        const bool structural = t.empty() || t[0] == '#' || t[0] == '*'
            || t[0] == '-' || t[0] == '|' || t[0] == '>' || t[0] == '`';
        if (structural || t.find("http") != std::string::npos) {
            bodyParts.push_back(line);
        } else {
            size_t s0 = 0;
            size_t i = 0;
            while (i + 2 < line.size()) {
                const unsigned char c = static_cast<unsigned char>(line[i]);
                const unsigned char c1 = static_cast<unsigned char>(line[i + 1]);
                const unsigned char c2 = static_cast<unsigned char>(line[i + 2]);
                const bool cut = (c == 0xE3 && c1 == 0x80 && c2 == 0x82)
                    || (c == 0xEF && c1 == 0xBC
                        && (c2 == 0x81 || c2 == 0x9B || c2 == 0x9F));
                if (cut) {
                    const std::string sent = trimCopy(line.substr(s0, i + 3 - s0));
                    if (!sent.empty()) {
                        (isProcessLine(sent) ? procParts : bodyParts).push_back(sent);
                    }
                    s0 = i + 3;
                    i += 3;
                    continue;
                }
                ++i;
            }
            if (s0 < line.size()) {
                const std::string sent = trimCopy(line.substr(s0));
                if (!sent.empty()) {
                    (isProcessLine(sent) ? procParts : bodyParts).push_back(sent);
                }
            }
        }
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
    const auto join = [](const std::vector<std::string>& v) {
        std::string s;
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) {
                s += '\n';
            }
            s += v[i];
        }
        return s;
    };
    body = join(bodyParts);
    process = join(procParts);
    if (isBlankText(body) && !process.empty()) {
        body = text;
        process.clear();
    }
}

void CCGSLAiSession::loadPersisted()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_busy) return; // A newly attached page must keep the live conversation.
    m_history.clear();
    m_sessionId = "ccgsl-" + std::to_string(GetTickCount64());
    m_planJson.clear();
    m_planRetry = false;
    m_rawBuffer.clear();
    m_thinkBuffer.clear();
    m_toolBuffer.clear();
    m_bodyBuffer.clear();
    m_foldBuffer.clear();
    try {
        const std::string raw = readFile(dataPath(kChatHistoryFile));
        if (!raw.empty()) {
            const auto doc = nlohmann::json::parse(raw);
            if (doc.is_object()) {
                m_sessionId = doc.value("session_id", m_sessionId);
                const auto msgs = doc.value("messages", nlohmann::json::array());
                if (msgs.is_array()) {
                    for (const auto& m : msgs) {
                        if (m.is_object()) {
                            m_history.push_back(
                                {m.value("role", "user"), m.value("content", "")});
                        }
                    }
                }
            }
        }
    } catch (...) {
    }
}

std::string CCGSLAiSession::toolStatus() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_toolStatus;
}

void CCGSLAiSession::recomputeStream()
{
    std::string body, proc;
    splitProcessText(m_rawBuffer, body, proc);
    m_bodyBuffer = body;
    std::string fold;
    if (!m_thinkBuffer.empty()) {
        fold += m_thinkBuffer;
    }
    if (!proc.empty()) {
        if (!fold.empty()) {
            fold += '\n';
        }
        fold += proc;
    }
    m_foldBuffer = fold;
}

void CCGSLAiSession::send(const std::string& text)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_busy) {
            return;
        }
        m_busy = true;
        m_planJson.clear();
        m_opJson.clear();
        m_planRetry = false;
        m_rawBuffer.clear();
        m_thinkBuffer.clear();
        m_toolBuffer.clear();
        m_bodyBuffer.clear();
        m_foldBuffer.clear();
        m_toolStatus.clear();
        m_history.push_back({"user", text});
        if (m_history.size() > 40) {
            m_history.erase(m_history.begin(), m_history.begin() + 2);
        }
    }
    persist("user", text);
    fire(1);
    fire(4);
    fire(5);
    startChat();
}

void CCGSLAiSession::appendMessage(const std::string& role, const std::string& content)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_history.push_back({role, content});
        if (m_history.size() > 40) {
            m_history.erase(m_history.begin(), m_history.begin() + 2);
        }
    }
    persist(role, content);
    fire(1);
}

void CCGSLAiSession::clear()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_busy) {
            return; // 对话中不允许清空(避免历史与进行中任务撕裂)。
        }
        m_history.clear();
        m_sessionId = "ccgsl-" + std::to_string(GetTickCount64());
        m_planJson.clear();
        m_opJson.clear();
        m_planRetry = false;
        m_rawBuffer.clear();
        m_thinkBuffer.clear();
        m_toolBuffer.clear();
        m_bodyBuffer.clear();
        m_foldBuffer.clear();
    }
    persist("user", "");
    fire(1);
    fire(4);
    fire(5);
}

void CCGSLAiSession::setPlanJson(const std::string& j)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_planJson = j;
    }
    fire(5);
}

void CCGSLAiSession::setOpJson(const std::string& j)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_opJson = j;
    }
    fire(5);
}

// 解析 [CCGSL_OP] … [/CCGSL_OP] 操作卡(写操作确认):title/summary/tools。
// 容错:大小写不敏感、剥 markdown 代码围栏、修尾逗号。
void CCGSLAiSession::parseOpBlock(const std::string& raw, std::string& display,
                                  std::string& opJson)
{
    static const std::regex kOp(
        R"(\[[Cc][Cc][Gg][Ss][Ll]_[Oo][Pp]\]([\s\S]*?)\[\/[Cc][Cc][Gg][Ss][Ll]_[Oo][Pp]\])");
    extractTaggedJsonBlock(raw, kOp, [](const nlohmann::json& doc) {
        return doc.is_object() && doc.contains("title") && doc["title"].is_string()
               && doc.contains("tools") && doc["tools"].is_array()
               && !doc["tools"].empty();
    }, display, opJson);
}

void CCGSLAiSession::startChat()
{
    std::vector<AiChatMessage> historyCopy;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        historyCopy = m_history;
    }
    // 官方通道的**准入闸门,顺序不许调换**:先"有没有凭据",再"接没接受条款"。
    // 反过来问的话,未登录用户会先看到"请接受条款",接受完了还是用不了 —— 用户
    // 会把"官方服务坏了"当成结论。凭据来自通行证登录后的下发(ai_account.bin),
    // **或者**未登录时由公共池下发(ai_account_anon.bin)。
    //
    // ⚠ 需求「用户可以不登陆ccgsl通行证即可享受ai」在这里的落点:**先尽力拿一份凭据**
    // (ensureOfficialAiCredentialNow:未登录 ⇒ 公共池凭据;已登录 ⇒ 账号凭据),
    // 拿不到才说状态。**登录不再是准入条件** —— 未登录且没有凭据时报的是
    // "免登录体验暂时不可用/未开放"(以及登录作为可选升级),不是"必须登录"。
    //
    // ⚠ "没有凭据"仍必须再分**两种**,不许揉成一句(需求第 6 条):
    //     ① 未登录 ⇒ 免登录通道的状态(见 aiAnonFailureKeyForState);在「AI 开服」页
    //        点「登录 / 注册」可以原地弹窗登录(一次登录云存档与 AI 共用同一个账号);
    //     ② 已登录但凭据没取到(账号层不可达 / 服务退化)⇒ 引导**重试获取**,
    //        再登录一次解决不了它。
    if (ccgsl::aiUsingOfficialServer() && !ccgsl::aiServiceReady()) {
        // 只在 worker 之外调用会阻塞(网络最长十几秒)⇒ 这里**不阻塞**:本函数由 UI
        // 线程(用户按发送)与若干 core 调用点触发。改为**后台拿**+如实报状态。
        ccgsl::ai::ensureOfficialAiCredentialAsync();
        const bool passportLoggedIn = ccgsl::cloud::isLoggedIn();
        if (passportLoggedIn) {
            onReplyInner(
                true,
                ccgsl::wideToUtf8(ccgsl::trs(
                    L"已登录 CCGSL 通行证,但官方 AI 凭据还没取到(账号服务可能暂时不可达)。"
                    L"请在「AI 开服」页点「重试获取」再试一次;"
                    L"也可以改为在设置 → AI 服务器助手填写自己的 OpenAI 兼容服务信息。")),
                std::string());
            return;
        }
        // 未登录:报**免登录通道**的状态(机器码驱动),并说明登录是可选升级。
        const ccgsl::ai::AiAnonState anonState = ccgsl::ai::aiLastAnonFetchState();
        const char* key = ccgsl::ai::aiAnonFailureKeyForState(anonState);
        const std::string headKey =
            (key[0] == '\0') ? std::string(ccgsl::ai::kAiAnonPreparingText) : std::string(key);
        // 词条表按当前语言翻译(中文原文 → en_US 译文);服务端机器码**永远不进界面**。
        const std::string head =
            ccgsl::wideToUtf8(ccgsl::trs(ccgsl::utf8ToWide(headKey).c_str()));
        onReplyInner(
            true,
            head + " "
                + ccgsl::wideToUtf8(ccgsl::trs(
                      L"未登录也可以直接使用官方 AI 服务(公共体验额度,多人共享);"
                      L"登录 CCGSL 通行证还能获得你账号自己的额度,且不受并发限制。")),
            std::string());
        return;
    }
    // 额度用完(服务端下发的状态)= **新对话不许发**:额度用尽是确定状态,再发一次
    // 只是白花一次往返并把界面卡在「自动重试中」。判据走服务端下发的
    // exhausted/remainingYuan(ai::aiQuotaExhausted),**不用**取整后的百分比 ——
    // 取整 0% 与"真的用尽"不是一回事。
    // ⚠ 现在判的是**生效凭据**(账号优先;未登录时是公共池凭据):匿名用户也有"当天
    //   公共额度用完"这一状态,而它给的**不是**产品定稿那一句 —— 对没有账号的人
    //   「您的试用额度用完，请自行配置api以继续使用Agent」既不是事实(他没有试用额度),
    //   也把他引到一件他做不到的事上(R19)。两种模式的文案由
    //   aiQuotaTerminalTextFor() 唯一决定:账号那条**逐字节不变**。
    if (ccgsl::aiUsingOfficialServer()) {
        const ccgsl::ai::AiAccount eff = ccgsl::ai::loadEffectiveAiAccount();
        if (ccgsl::ai::aiCredentialBlocksNewChat(eff)) {
            CCGSLLogger::instance().warning("ai session: new chat blocked (quota exhausted) anon="
                                            + std::string(eff.anonymous ? "1" : "0"));
            if (eff.anonymous) {
                const char* key = ccgsl::aiQuotaTerminalTextFor(true);
                onReplyInner(false, std::string(),
                             ccgsl::wideToUtf8(
                                 ccgsl::trs(ccgsl::utf8ToWide(std::string(key)).c_str())));
            } else {
                // 账号那条:**原样**发产品定稿的中文常量(与改动前逐字节一致,不套 trs)。
                onReplyInner(false, std::string(), std::string(ccgsl::kAiQuotaExhaustedText));
            }
            return;
        }
    }
    if (ccgsl::aiUsingOfficialServer() && !ccgsl::aiTermsAccepted()) {
        onReplyInner(true,
                     "使用官方 AI 服务需先接受《CCGSL AI服务条款》。"
                     "请在 AI 开服页重新发送并点击「接受并继续」,"
                     "或在设置 → AI 服务器助手中填写自己的 OpenAI 兼容服务信息。",
                     std::string());
        return;
    }
    std::thread local([historyCopy]() {
        try {
            runLocalAgentLoop(
                historyCopy,
                [](const std::string& kind, const std::string& text) {
                    auto& self = instance();
                    {
                        std::lock_guard<std::mutex> lock(self.m_mutex);
                        if (!self.m_busy) return;
                        if (kind == "thinking") {
                            self.m_thinkBuffer += text;
                            self.m_toolStatus.clear();
                            self.recomputeStream();
                        } else if (kind == "tool") {
                            // 工具调用状态只进输入栏角标,不进聊天流。
                            self.m_toolStatus = text;
                        } else if (kind == "progress") {
                            self.m_toolStatus.clear();
                        } else if (kind == "preview") {
                            if (self.m_rawBuffer == text) return;
                            self.m_rawBuffer = text;
                            if (!text.empty()) self.m_toolStatus.clear();
                            self.recomputeStream();
                        }
                    }
                    self.fire(2);
                },
                [](bool ok, const std::string& textOut, const std::string& err) {
                    instance().onReplyInner(ok, textOut, err);
                });
        } catch (...) {
            try {
                instance().onReplyInner(false, std::string(),
                                        "本地 AI 循环发生异常(请查看日志)");
            } catch (...) {
            }
        }
    });
    local.detach();
}

void CCGSLAiSession::onReplyInner(bool ok, const std::string& raw, const std::string& err)
{
    std::string planJson;
    std::string opJson;
    bool needRetry = false;
    std::string retryHint;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_rawBuffer.clear();
        m_thinkBuffer.clear();
        m_toolStatus.clear();
        m_toolBuffer.clear();
        m_bodyBuffer.clear();
        m_foldBuffer.clear();
        if (!ok) {
            m_history.push_back({"assistant", "请求失败:" + err});
        } else {
            m_history.push_back({"assistant", raw});
        }
        if (m_history.size() > 40) {
            m_history.erase(m_history.begin(), m_history.begin() + 2);
        }
        if (ok) {
            std::string display;
            parsePlanBlock(raw, display, planJson);
            if (!planJson.empty()) {
                m_planJson = planJson;
                m_opJson.clear();
            } else {
                std::string displayOp;
                parseOpBlock(raw, displayOp, opJson);
                if (!opJson.empty()) {
                    m_opJson = opJson;
                    m_planJson.clear();
                } else if (!m_planRetry) {
                    static const std::regex kPlanTag(
                        R"(\[[Cc][Cc][Gg][Ss][Ll]_[Pp][Ll][Aa][Nn]\])");
                    static const std::regex kOpTag(
                        R"(\[[Cc][Cc][Gg][Ss][Ll]_[Oo][Pp]\])");
                    const bool hasPlan = std::regex_search(raw, kPlanTag);
                    const bool hasOp = std::regex_search(raw, kOpTag);
                    if (hasPlan || hasOp) {
                        // 方案块/操作卡格式错误:自动纠错一轮(仅一次)。
                        needRetry = true;
                        m_planRetry = true;
                        retryHint = hasOp ? "操作卡" : "方案块";
                    }
                }
            }
        }
        m_busy = needRetry;
    }
    persist("assistant", ok ? raw : ("请求失败:" + err));
    fire(4);
    fire(1);
    if (!planJson.empty() || !opJson.empty()) {
        fire(5);
    }
    // 请求失败通知(UI 层据此弹官方服务器提示;锁外调用)。
    if (!ok) {
        ReplyFailedCb failedCb;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            failedCb = m_replyFailedCb;
        }
        if (failedCb) {
            try {
                failedCb(err);
            } catch (...) {
            }
        }
    }
    if (needRetry) {
        const std::string fixText =
            "你刚才输出的" + retryHint + "格式错误,客户端无法解析。请重新输出完整的 "
            "[CCGSL_PLAN]…[/CCGSL_PLAN] 方案块(含 server_name/mc_version/loader)"
            "或 [CCGSL_OP]…[/CCGSL_OP] 操作卡(含 title/summary/tools),JSON 必须合法。";
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_history.push_back({"user", fixText});
        }
        persist("user", fixText);
        fire(1);
        fire(4);
        startChat();
    }
}

} // namespace ccgsl
