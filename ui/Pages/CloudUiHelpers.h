#pragma once
// NOTE: 本头**故意不含任何 #include**,与本仓其它 XxxPageDetail.h 同约定:
// 必须在 `#include "pch.h"` 与全局 using-directive 之后、于
// `namespace winrt::CCGSL::implementation` 内部(匿名命名空间里)包含。
//
// 云存档相关的**纯逻辑**小工具:内核 phase(ASCII 关键字)→ 中文、detail
// "bytes=<done>/<total>" 解析、字节/时间/状态格式化、手机号校验、以及两个
// 增量接口(lastDeleteNote/trashedBytes)的存在性探测。
// 为什么单独一份:这些映射同时被**云存档页**与**服务器概览页的「上传到云」**
// 用到 —— 抄两份的下场是两处文案/口径漂移(SPEC §15 第 8 条记的就是这个坑)。

namespace {

// 字节数人性化:1.50 GB / 12.3 MB / 512 KB / 900 B(与监控页同一套口径)。
std::wstring cloudFmtBytes(long long bytes)
{
    if (bytes <= 0) {
        return L"0 B";
    }
    const double v = static_cast<double>(bytes);
    wchar_t buf[64]{};
    if (v >= 1024.0 * 1024.0 * 1024.0) {
        swprintf_s(buf, L"%.2f GB", v / (1024.0 * 1024.0 * 1024.0));
    } else if (v >= 1024.0 * 1024.0) {
        swprintf_s(buf, L"%.1f MB", v / (1024.0 * 1024.0));
    } else if (v >= 1024.0) {
        swprintf_s(buf, L"%.0f KB", v / 1024.0);
    } else {
        swprintf_s(buf, L"%lld B", bytes);
    }
    return std::wstring(buf);
}

// 用量百分比(0..100;quota 为 0 时返回 0,不除零)。
int cloudPercent(long long used, long long quota)
{
    if (quota <= 0 || used <= 0) {
        return 0;
    }
    if (used >= quota) {
        return 100;
    }
    return static_cast<int>(used * 100 / quota);
}

// UTF-8 字符数(按非续接字节计数):改名 1..80 的校验按**字符**算,
// 否则一个中文名字按字节会被误判成超长。
size_t cloudUtf8CharCount(const std::string& s)
{
    size_t n = 0;
    for (const char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) {
            ++n;
        }
    }
    return n;
}

std::string cloudTrim(const std::string& s)
{
    const auto space = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    size_t b = 0;
    size_t e = s.size();
    while (b < e && space(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    while (e > b && space(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

// 只留数字(用户可能粘进空格/横线)。
std::string cloudNormalizePhone(const std::string& raw)
{
    std::string out;
    for (const char c : raw) {
        if (c >= '0' && c <= '9') {
            out.push_back(c);
        }
    }
    return out;
}

bool cloudValidPhone(const std::string& digits)
{
    if (digits.size() != 11 || digits[0] != '1') {
        return false;
    }
    for (const char c : digits) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

// 138****0000(与 GET /me 的 phoneMasked **同形状同类型**:UTF-8 std::string,
// 直接可存进 AccountState::phoneMasked;要显示给用户时由调用点走 H()/utf8ToWide())。
// 全量手机号绝不进日志。
std::string cloudMaskPhone(const std::string& phone)
{
    const std::string digits = cloudNormalizePhone(phone);
    if (digits.size() < 7) {
        return digits;
    }
    return digits.substr(0, 3) + "****" + digits.substr(digits.size() - 4);
}

// RFC3339("2026-09-20T04:12:33Z")→ "2026-09-20 04:12";形状不认识时原样显示。
std::wstring cloudFormatTime(const std::string& rfc)
{
    std::string t = rfc;
    const size_t dot = t.find('.');
    if (dot != std::string::npos) {
        t = t.substr(0, dot);
    }
    if (!t.empty() && (t.back() == 'Z' || t.back() == 'z')) {
        t.pop_back();
    }
    if (t.size() >= 16 && t[10] == 'T') {
        t[10] = ' ';
        return ccgsl::utf8ToWide(t.substr(0, 16));
    }
    return ccgsl::utf8ToWide(t);
}

// 服务端 state → 中文;没见过的状态原样显示(便于发现服务端新增状态)。
std::wstring cloudStateText(const std::string& state)
{
    if (state == "ready") {
        return ccgsl::trs(L"可用");
    }
    if (state == "uploading") {
        return ccgsl::trs(L"上传中");
    }
    if (state == "verifying") {
        return ccgsl::trs(L"校验中");
    }
    if (state == "pending") {
        return ccgsl::trs(L"等待中");
    }
    if (state == "failed" || state == "error") {
        return ccgsl::trs(L"失败");
    }
    if (state.empty()) {
        return L"—";
    }
    return ccgsl::utf8ToWide(state);
}

// 内核 phase(ASCII 关键字)→ 中文。
std::wstring cloudPhaseText(const std::string& phase)
{
    if (phase == "collect") {
        return ccgsl::trs(L"正在收集要备份的文件…");
    }
    if (phase == "pack") {
        return ccgsl::trs(L"正在压缩打包…");
    }
    if (phase == "hash") {
        return ccgsl::trs(L"正在计算校验值…");
    }
    if (phase == "upload") {
        return ccgsl::trs(L"正在上传到云端…");
    }
    if (phase == "complete") {
        return ccgsl::trs(L"正在等待服务端校验…");
    }
    if (phase == "download") {
        return ccgsl::trs(L"正在从云端下载…");
    }
    if (phase == "extract") {
        return ccgsl::trs(L"正在解压备份包…");
    }
    if (phase == "environment") {
        return ccgsl::trs(L"正在准备运行环境…");
    }
    if (phase == "done") {
        return ccgsl::trs(L"已完成");
    }
    return ccgsl::trs(L"正在处理…");
}

// detail 里的 "bytes=<done>/<total>"(内核契约,见 CCGSLCloudUpload.h:31-35)。
bool cloudParseByteDetail(const std::string& detail, long long& done, long long& total)
{
    const std::string key = "bytes=";
    const size_t at = detail.find(key);
    if (at == std::string::npos) {
        return false;
    }
    size_t i = at + key.size();
    long long a = 0;
    bool anyA = false;
    while (i < detail.size() && detail[i] >= '0' && detail[i] <= '9') {
        a = a * 10 + (detail[i] - '0');
        ++i;
        anyA = true;
    }
    if (!anyA || i >= detail.size() || detail[i] != '/') {
        return false;
    }
    ++i;
    long long b = 0;
    bool anyB = false;
    while (i < detail.size() && detail[i] >= '0' && detail[i] <= '9') {
        b = b * 10 + (detail[i] - '0');
        ++i;
        anyB = true;
    }
    if (!anyB) {
        return false;
    }
    done = a;
    total = b;
    return true;
}

// ---- P1:多分卷进度(detail 里的 "part=<i>/<N>")-------------------------------
// N = 本份备份的总卷数,i 从 1 开始(内核契约,SPEC §16)。
// **向后兼容**:老 detail 只有 "bytes=a/b" ⇒ hasParts=false,进度行逐字不变;
// 只有 "part=3" 而**没有** "/N" 也按缺失处理 —— 内核在日志里存在这种写法,
// 不能把它显示成 "第 3/0 卷"。
struct CloudPartProgress {
    bool hasParts = false;
    int index = 0;
    int total = 0;
};

CloudPartProgress cloudParsePartProgress(const std::string& detail)
{
    CloudPartProgress out;
    const std::string key = "part=";
    const size_t at = detail.find(key);
    if (at == std::string::npos) {
        return out;
    }
    size_t i = at + key.size();
    long long a = 0;
    bool anyA = false;
    while (i < detail.size() && detail[i] >= '0' && detail[i] <= '9') {
        a = a * 10 + (detail[i] - '0');
        ++i;
        anyA = true;
    }
    if (!anyA || i >= detail.size() || detail[i] != '/') {
        return out;
    }
    ++i;
    long long b = 0;
    bool anyB = false;
    while (i < detail.size() && detail[i] >= '0' && detail[i] <= '9') {
        b = b * 10 + (detail[i] - '0');
        ++i;
        anyB = true;
    }
    if (!anyB || b <= 0) {
        return out;
    }
    out.hasParts = true;
    out.index = static_cast<int>(a);
    out.total = static_cast<int>(b);
    return out;
}

// " · 第 i/N 卷"。词条:前缀 " · 第 " → en " · ";量词 " 卷" 复用 B1 的 " parts"
// (en 读作 " · 2/5 parts",与仓内 " 个/ 次/ 条" 的度量词惯例一致)。
std::wstring cloudProgressPartsText(int index, int total)
{
    if (total <= 0) {
        return std::wstring();
    }
    return ccgsl::trs(L" · 第 ") + std::to_wstring(index) + L"/" + std::to_wstring(total)
           + ccgsl::trs(L" 卷");
}

// 内核 detail 里的 "retryAfterSec=<n>"(第 6 次构建):上传/下载在 429 退避时会发一条
// phase=="retry" 的进度,detail 里带上"这一等要等多少秒"。缺失 ⇒ 0(不追加任何文字)。
// 为什么放在 detail 里而不是新开一个回调:nil 回调签名是冻结接口(SPEC 第 11 节),
// 而 detail 本来就是"自由文本 + 若干 key=value"的既有约定(bytes=/part= 已经在里面)。
int cloudParseRetryAfterSec(const std::string& detail)
{
    const std::string key = "retryAfterSec=";
    const size_t at = detail.find(key);
    if (at == std::string::npos) {
        return 0;
    }
    size_t i = at + key.size();
    long long v = 0;
    bool any = false;
    while (i < detail.size() && detail[i] >= '0' && detail[i] <= '9') {
        v = v * 10 + (detail[i] - '0');
        ++i;
        any = true;
        if (v > 86400) {
            return 86400;
        }
    }
    return any ? static_cast<int>(v) : 0;
}

// 一行进度文案:阶段(中文)+ 百分比 + 已传/总量。
std::wstring cloudProgressLine(const std::string& phase, int percent, const std::string& detail)
{
    std::wstring line = cloudPhaseText(phase);
    long long done = 0;
    long long total = 0;
    if (cloudParseByteDetail(detail, done, total) && total > 0) {
        const int pct = (percent >= 0 && percent <= 100)
                            ? percent
                            : static_cast<int>(done * 100 / total);
        line += L" " + std::to_wstring(pct) + L"%";
        line += ccgsl::trs(L"已传 ") + cloudFmtBytes(done) + L" / " + cloudFmtBytes(total);
    } else if (phase != "done" && percent >= 0 && percent <= 100) {
        line += L" " + std::to_wstring(percent) + L"%";
    }
    // P1:内核在 detail 里带了 part=<i>/<N> 时才追加" · 第 i/N 卷"。
    // **向后兼容**:老 detail(只有 bytes=a/b)一个字都不加 ⇒ 单卷旧路径界面零变化。
    const CloudPartProgress part = cloudParsePartProgress(detail);
    if (part.hasParts) {
        line += cloudProgressPartsText(part.index, part.total);
    }
    // 第 6 次构建:限流退避时把"等服务端"这件事**说出来**(否则界面只会在原地不动,
    // 用户以为卡死了)。detail 里有 retryAfterSec= 才追加 ⇒ 老路径零变化。
    const int retryAfterSec = cloudParseRetryAfterSec(detail);
    if (retryAfterSec > 0) {
        line += ccgsl::trs(L" · 服务端请求过于频繁,已等待 ") + std::to_wstring(retryAfterSec)
                + ccgsl::trs(L" 秒后重试");
    }
    return line;
}

// 备份展示名(SPEC 4.2 的样例形状:日期 + 说明)。服务端只当字符串存。
std::string cloudAutoDisplayName(const std::string& server,
                                 ccgsl::cloud::CloudUploadMode mode = ccgsl::cloud::CloudUploadMode::Custom)
{
    std::time_t t = std::time(nullptr);
    std::tm lt{};
    localtime_s(&lt, &t);
    char buf[64]{};
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &lt);
    std::string name(buf);
    name += mode == ccgsl::cloud::CloudUploadMode::Smart ? " 智能"
          : mode == ccgsl::cloud::CloudUploadMode::Full ? " 全量" : " 自定义";
    if (!server.empty()) {
        name += " · ";
        name += server;
    }
    return name;
}

std::string cloudSelectionSummary(const ccgsl::cloud::BackupSelection& selection)
{
    if (selection.cloudUploadMode == ccgsl::cloud::CloudUploadMode::Smart) {
        return "智能：世界、模组、插件和配置";
    }
    if (selection.cloudUploadMode == ccgsl::cloud::CloudUploadMode::Full) {
        return "全量：包含核心和依赖文件";
    }
    if (selection.extraIncludes.empty() && selection.extraExcludes.empty()) {
        return "按已保存的目录设置";
    }
    return "自定义：包含 " + std::to_string(selection.extraIncludes.size())
        + " 项，排除 " + std::to_string(selection.extraExcludes.size()) + " 项";
}

// ---- 增量接口的存在性探测(SPEC §11「增量修订」,2026-09-20)----------------
//   · `CloudBackupStore::lastDeleteNote() const` —— 成功删除后服务端 DELETE 响应里的
//     `note` 原文(内核线新增,**冻结签名不变**);
//   · `QuotaInfo::trashedBytes`(账号线新增,`/me` 的回收站占用)。
// 两处都是**只增不改**。用 traits 探测而不是直接调用:内核线先落地/我先落地
// 都不会互相卡构建;有就用服务端原话,没有就回退到 SPEC §14.4 的文档级提示。
// 探测必须写在**模板**里 —— 非模板上下文里 `if constexpr` 的丢弃分支照样会被
// 实例化,那正是这里必须包一层函数模板的原因。
template <typename T, typename = void>
struct CloudHasLastDeleteNote : std::false_type {
};
template <typename T>
struct CloudHasLastDeleteNote<
    T, std::void_t<decltype(std::declval<const T&>().lastDeleteNote())>> : std::true_type {
};

template <typename T>
std::wstring cloudLastDeleteNote()
{
    if constexpr (CloudHasLastDeleteNote<T>::value) {
        return ccgsl::utf8ToWide(T::instance().lastDeleteNote());
    } else {
        return std::wstring();
    }
}

template <typename T, typename = void>
struct CloudHasTrashedBytes : std::false_type {
};
template <typename T>
struct CloudHasTrashedBytes<T, std::void_t<decltype(std::declval<const T&>().trashedBytes)>>
    : std::true_type {
};

template <typename T>
long long cloudTrashedBytes(const T& info)
{
    if constexpr (CloudHasTrashedBytes<T>::value) {
        return info.trashedBytes;
    } else {
        return 0;
    }
}


// ---- 多分卷(SPEC §16)----------------------------------------------------
// B1:列表行的卷数摘要。**单卷旧路径(partCount<=1)返回空串** —— 老用户的界面
// 不会突然多出"· 1 卷"。这两个字段是内核给的**只读投影**,UI 不据此做任何决策。
std::wstring cloudPartsText(int partCount, int partsReady)
{
    if (partCount <= 1) {
        return std::wstring();
    }
    std::wstring out = ccgsl::trs(L"· ") + std::to_wstring(partCount) + ccgsl::trs(L" 卷");
    out += ccgsl::trs(L" · 已完成 ") + std::to_wstring(partsReady) + ccgsl::trs(L" 卷");
    return out;
}

// `uploading`(未完成)的条目**不能恢复**:服务端还没 ready,点了必然失败。
// 单卷/已完成/空 state(老记录)一律按"可恢复"处理,避免把老用户挡在门外。
bool cloudRestorable(const std::string& state)
{
    return state != "uploading";
}

// B3 的回收站文案(SPEC §14.4):**只在 trashedBytes > 0 时**才允许显示 ——
// localdisk 后端删除是真释放,无条件显示这句就是假话;而 /health.storage.backend
// 不在公开 health 白名单里,**不许读**(裁决 M2)。
std::wstring cloudRecycleSentence()
{
    return ccgsl::trs(L"云盘回收站需要单独清空。");
}

// Completion text follows the machine receipt, never the quota accounting result.
std::wstring cloudDeleteResultBody(const std::wstring& serverNote, long long trashedBytes,
                                   bool abandoned, const std::string& remoteState = "unknown")
{
    (void)trashedBytes;
    if (remoteState == "pending") {
        return ccgsl::trs(L"正在删除文件，请稍后查看。");
    }
    if (remoteState == "done") {
        if (serverNote.find(L"回收站") != std::wstring::npos) {
            return ccgsl::trs(L"备份已移到云盘回收站。");
        }
        return abandoned ? ccgsl::trs(L"未完成的备份已删除。") : ccgsl::trs(L"文件已删除。");
    }
    return ccgsl::trs(L"备份已移除。");
}

// 删除确认弹窗的第三行(同样条件化:不许"未删先承诺回收站")。
std::wstring cloudDeleteConfirmTail(bool abandoned, long long trashedBytes)
{
    (void)trashedBytes;
    return abandoned ? ccgsl::trs(L"删除已上传的文件，无法恢复。")
                     : ccgsl::trs(L"立即删除云端文件，无法恢复。");
}


// ---- P2:「继续上传」的准入与不可续传判定(纯函数,便于单测)--------------------
// 只有 uploading 才谈得上"继续上传"(与 cloudRestorable 互补:一个问能不能恢复,
// 一个问能不能续传)。
bool cloudResumable(const std::string& state)
{
    return state == "uploading";
}

// 裁决 §7-M3:本地没有 v3 清单 / 清单不符 ⇒ 续传**不可能成功**,UI 只提供
// 「放弃并删除」,绝不假装续传,也不让用户反复点。
bool cloudResumeImpossible(const std::string& error)
{
    return error.rfind("no_local_plan:", 0) == 0 || error.rfind("bad_local_plan:", 0) == 0;
}

std::wstring cloudResumeUnavailableText()
{
    return ccgsl::trs(L"本机缺少有效的续传记录。请选择「放弃并删除」移除未完成的备份，再重新备份。");
}

} // namespace
