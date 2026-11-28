/*
 * CCGSL - CoreCreateGameServerLauncher
 * 浏览器登录的**唯一编排**(云存档页与 AI 开服页共用一份实现)。
 *
 * 需求背景(为什么这个文件存在):
 *   需求原话「登陆页面在ai开服页面也可以弹窗提示登陆,不用去云存档(且一次登陆,
 *   云存档/ai公用)」。在它之前,浏览器登录那六步序列
 *       begin(起回环监听 + 开系统浏览器) → wait(等 127.0.0.1 回调) →
 *       saveAccount(DPAPI 落盘) → refreshAiCredentialNow(用同一张 bearer 换 AI 凭据)
 *   只以**内联代码**的形式存在于 CloudSavePage::OnBrowserLogin()。AI 开服页要用同一套
 *   流程只有两条路:
 *     ① 让用户自己切到「云存档」页 —— 需求明确否掉的那条;
 *     ② 在 AI 开服页再抄一份 begin/wait/落盘 —— 两份实现必然漂移,而且**其中一份
 *        忘了换 AI 凭据**(第 ④ 步)就会出现"登录了但 AI 仍显示未开通"这种最难查的症状。
 *   这里把那段序列提成**一个函数**:谁要登录都调它 ⇒ 仓里只有一份登录实现。
 *
 * 分层:UI 层(callback 驱动,**不管界面长什么样**)——
 *   · 本文件不创建任何控件、不读 XamlRoot:弹窗 / 状态行由调用方在自己的
 *     onStarted / onSignedIn 回调里决定(云存档页贴状态行,AI 开服页弹登录窗);
 *   · 第 ④ 步(拉 AI 凭据)在流程内部完成 ⇒ AI 开服页不需要在别处补一次。
 *
 * 线程:runBrowserLoginFlow() **阻塞**(begin 会 ShellExecute 打开浏览器,wait 最长
 *   180 秒)⇒ 只能在 worker 线程(ui/AppBus::runWorker / ccgsl::runDetached)里调。
 *   两个回调也在 **worker 线程**上执行,回 UI 线程由调用方负责(本仓口径:
 *   AppBus::dispatch + get_weak(),见 ui/CardUtils.h)。
 *
 * 秘密边界(SPEC 第 7 节):
 *   · 返回结构里**没有** token —— 令牌在流程内部直接 DPAPI 落盘(cloud_account.bin),
 *     不回传、不进日志;
 *   · BrowserLoginStart::loginUrl 含一次性 state:只许贴给用户手工复制,
 *     **绝不写日志**(与 CloudSavePage 既有做法一致)。
 */
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

#include "core/CCGSLAiAccount.h"    // refreshAiCredentialNow(登录后自动开通官方 AI)
#include "core/CCGSLAuthClient.h"   // AuthResult
#include "core/CCGSLBrowserLogin.h" // browserLoginBegin / browserLoginWait(流程内核)
#include "core/CCGSLCloudAccount.h" // saveAccount(DPAPI 落盘层零改动)
#include "core/CCGSLEncoding.h"     // wideToUtf8(异常兜底文案走 trs 的词条表)
#include "core/CCGSLI18n.h"         // trs(新文案必须中英各一份词条)
#include "core/CCGSLLogger.h"
#include "core/CCGSLLoopbackAuth.h" // kBrowserLoginTimeoutMs(监听生命上限)

namespace ccgsl::ui {

// 一次浏览器登录的最终结果。**不含 token**(见文件头「秘密边界」)。
struct BrowserLoginFlowResult {
    bool ok = false;
    bool began = false;      // begin 是否成功:false ⇒ 连登录会话都没起来(启动失败)
    bool cancelled = false;  // 用户点了「取消登录」
    bool timedOut = false;   // 180 秒到点
    std::string error;       // ok=false 时的可读原因(永远是内核给的那一句)
    bool isNewUser = false;  // 首登 / 老用户(只给日志用)
    // begin 成功后浏览器**打不开**时为 false(不是致命:监听继续等,用户可以手工粘 URL)。
    bool browserOpened = true;
    // 登录成功后官方 AI 凭据是否同时拿到(第 ④ 步的结果)。
    // **登录成功与 AI 凭据成功是两件事**:凭据拿不到**不许**影响 ok。
    bool aiCredentialOk = false;
};

// 流程钩子。两个都可以为空。
struct BrowserLoginFlowHooks {
    // begin 成功后、wait 之前回调**一次**(worker 线程)。
    // 调用方据此做「已打开浏览器 / 打不开请手工访问 <loginUrl>」的界面 —— 文案与
    // 展示方式由调用方自己决定(云存档页贴状态行 + 可复制的只读 TextBox)。
    std::function<void(const ccgsl::cloud::BrowserLoginStart& started)> onStarted;
    // 兑换成功 + DPAPI 落盘之后**立刻**回调一次(worker 线程;此时第 ④ 步还没跑)。
    // 为什么单独一个钩子而不是等最终结果:云存档页的「登录成功,正在读取云端备份
    // 列表…」必须在**拉 AI 凭据之前**就显示出来(与改动前的时序逐帧一致);
    // AI 开服页不用它 —— 它等最终结果里的 aiCredentialOk。
    std::function<void(bool isNewUser)> onSignedIn;
};

// 浏览器登录的**唯一实现**。**绝不抛异常**。
//   未配置基址 / 监听起不来 ⇒ began=false,error 是内核给的原因;
//   wait 的四种收尾(成功 / 超时 / 取消 / 校验失败)都原样映射到结果上。
inline BrowserLoginFlowResult runBrowserLoginFlow(const BrowserLoginFlowHooks& hooks = {},
                                                  const std::atomic<bool>* cancel = nullptr)
{
    BrowserLoginFlowResult out;
    const auto canceled = [&] {
        if (!cancel || !cancel->load()) return false;
        out.cancelled = true;
        out.error = ccgsl::cloud::loopbackOutcomeText(ccgsl::cloud::LoopbackOutcome::Cancelled);
        return true;
    };
    try {
        if (canceled()) return out;
        // Both pages use the same native callback listener and account file.
        static std::mutex loginMutex;
        std::unique_lock loginLock(loginMutex, std::try_to_lock);
        if (!loginLock.owns_lock()) {
            out.error = "已有浏览器登录正在进行中,请先等它结束或取消。";
            return out;
        }
        const ccgsl::cloud::BrowserLoginStart started = ccgsl::cloud::browserLoginBegin();
        if (!started.ok) {
            if (canceled()) return out;
            out.error = started.error;
            return out; // began 保持 false ⇒ 调用方按"启动失败"口径报错
        }
        out.began = true;
        out.browserOpened = started.browserOpened;
        if (hooks.onStarted) {
            try {
                hooks.onStarted(started);
            } catch (...) {
            }
        }
        const ccgsl::cloud::BrowserLoginResult r =
            ccgsl::cloud::browserLoginWait(ccgsl::cloud::kBrowserLoginTimeoutMs, cancel);
        out.cancelled = r.cancelled;
        out.timedOut = r.timedOut;
        if (canceled()) return out;
        if (!r.ok) {
            out.error = r.error;
            return out;
        }
        // 落盘层**零改动**(仍是 DPAPI + 原子写):只是把来源从"客户端自己登录"换成
        // "浏览器登录的兑换结果"。phoneMasked 首帧留空(新流程拿不到手机号;UI 已有
        // "已登录"兜底文案),随后 fetchMe() 回来的服务端掩码会覆盖它。
        ccgsl::cloud::AccountState st;
        st.token = r.auth.token;
        st.userId = r.auth.userId;
        st.expiresAtMs = r.auth.expiresAtMs;
        st.phoneMasked = std::string();
        if (!ccgsl::cloud::saveAccount(st)) {
            out.error = ccgsl::wideToUtf8(ccgsl::trs(L"无法保存登录状态，请检查写入权限后重试。"));
            return out;
        }
        loginLock.unlock();
        out.isNewUser = r.auth.isNew;
        // 到这里为止"登录成功"已经成立(token 已落盘)。
        out.ok = true;
        if (hooks.onSignedIn) {
            try {
                hooks.onSignedIn(out.isNewUser);
            } catch (...) {
            }
        }
        // ★「登录后自动开通官方 AI 服务」的落地点:用刚拿到的通行证令牌换本用户的
        //   AI 凭据(每用户一把虚拟 Key,首次调用即开通 + 赠送试用额度),DPAPI 落盘
        //   CCGSL/ai_account.bin。**同步**做(本函数已经在 worker 线程上):AI 开服页
        //   要靠返回值立刻知道"现在能不能用",否则又变成"登录了但 AI 说没开通"。
        //   失败只记日志 —— AI 凭据拿不到**不许**影响登录成功这条路径。
        out.aiCredentialOk = ccgsl::ai::refreshAiCredentialNow();
        return out;
    } catch (...) {
        // 内核层承诺不抛;真抛了也不许把异常带过流程边界(调用方多半在 worker 上)。
        if (out.error.empty()) {
            out.error = ccgsl::wideToUtf8(ccgsl::trs(L"浏览器登录流程发生未知异常。"));
            ccgsl::CCGSLLogger::instance().warning(
                "cloudlogin: browser login flow raised an unknown exception");
        }
        return out;
    }
}

} // namespace ccgsl::ui
