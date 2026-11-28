#include "pch.h"
#include "AiServerPage.xaml.h"
#if __has_include("AiServerPage.g.cpp")
#include "AiServerPage.g.cpp"
#endif

#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.System.h>

#include <algorithm>
#include <filesystem>
#include <regex>

#include "core/CCGSLAiAccount.h"  // 官方 AI 凭据 + 额度百分比(顶部额度条的数据来源)
#include "core/CCGSLAiSession.h"
#include "core/CCGSLAuthClient.h" // cloud::loadAccount(通行证是否已登录)
#include "core/CCGSLBrowserLogin.h" // BrowserLoginStart(浏览器打不开时的手工 URL)
#include "core/CCGSLCloudAccount.h" // cloud::isLoggedIn(区分「未登录」与「凭据没取到」)
#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLLocalAgent.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLThreading.h"  // runDetached(后台刷新凭据,绝不阻塞 UI 线程)
#include "ui/AiTaskRunner.h"
#include "ui/ActionGuard.h"       // runUiAction(页面动作异常隔离;本页的登录条也走它)
#include "ui/AppBus.h"
#include "ui/BrowserLoginFlow.h" // ★ 浏览器登录的**唯一实现**(与云存档页共用同一份)
#include "ui/I18nApply.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/MdRenderer.h"
#include "ui/ThemeBrush.h" // themeBrush(额度用尽时的告警配色)

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Shapes;

namespace winrt::CCGSL::implementation
{

    namespace
    {
        // 免登录(公共池)文案的统一取用点:这些句子的**唯一定义**在
        // core/CCGSLAiAccount.h(中文原文 = i18n 词条 key),这里只做"按当前语言取用"
        // —— 于是不会在页面里出现第二份字符串(改文案时不会静默错开)。
        std::wstring anonAiText(const char* zh)
        {
            return ccgsl::trs(ccgsl::utf8ToWide(std::string(zh)).c_str());
        }
    } // namespace

    void AiServerPage::executeOp()
    {
        auto& sess = ccgsl::CCGSLAiSession::instance();
        const std::string opJson = sess.opJson();
        if (opJson.empty()) {
            return;
        }
        nlohmann::json op;
        try {
            op = nlohmann::json::parse(opJson);
        } catch (...) {
            sess.setOpJson("");
            sess.appendMessage("assistant", "操作卡解析失败,请让 AI 重新生成。");
            return;
        }
        sess.setOpJson("");
        // 执行体已搬到 ui/AiTaskRunner.cpp(任务中心要能取消/重跑同一条路径)。
        ccgsl::ui::startAiOp(op);
    }

    AiServerPage::AiServerPage()
    {
        try {
            InitializeComponent();
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("ai page: InitializeComponent failed: hr=0x"
                            + ccgsl::hresultHex(static_cast<unsigned>(e.code())));
            throw;
        }
        // 页面缓存:AI 思考中切到别的页面时本页不销毁,对话不中断;
        // 即使销毁,会话状态在 CCGSLAiSession,返回时全量恢复。
        try {
            NavigationCacheMode(
                winrt::Microsoft::UI::Xaml::Navigation::NavigationCacheMode::Required);
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("ai page: NavigationCacheMode failed: hr=0x"
                            + ccgsl::hresultHex(static_cast<unsigned>(e.code())));
            throw;
        }
        // 恢复持久化会话(历史/方案/会话 id)。
        ccgsl::CCGSLAiSession::instance().loadPersisted();
        // 输入框占位符:走 tr,英文模式显示英文(遍历替换不覆盖 PlaceholderText)。
        try {
            InputBox().PlaceholderText(ccgsl::tr(L"描述你的开服需求…(Enter 发送)"));
        } catch (const winrt::hresult_error&) {
        }
        // 空状态图标:与「AI 思考中」状态一致的火花图标(见 CardUtils)。
        AiEmptyIcon().Data(ccgsl::ui::aiThinkingIconGeometry(40.0));
        // 订阅会话变化(后台线程触发,dispatch 到 UI 线程渲染)。
        {
            const auto weak = get_weak();
            m_sessionToken = ccgsl::CCGSLAiSession::instance().addListener(
                [weak](int what) {
                    ccgsl::AppBus::instance().dispatch([weak, what]() {
                        if (const auto strong = weak.get()) {
                            strong->onSessionChanged(what);
                        }
                    });
                });
        }
        // 恢复后台执行中的任务进度/已完成结果(页面销毁重建后仍可见)。
        applyAiTaskState();
        {
            const auto weak = get_weak();
            m_aiTaskToken = ccgsl::AppBus::instance().addAiTaskChangedListener([weak]() {
                ccgsl::AppBus::instance().dispatch([weak]() {
                    if (const auto strong = weak.get()) {
                        strong->applyAiTaskState();
                    }
                });
            });
        }
        // 首页底部对话框跳转过来的输入:预填并自动发送。
        const std::string pending = ccgsl::AppBus::instance().takePendingAiInput();
        if (!pending.empty()) {
            InputBox().Text(hstring(ccgsl::utf8ToWide(pending)));
            const auto weak = get_weak();
            ccgsl::AppBus::instance().dispatch([weak]() {
                if (const auto strong = weak.get()) {
                    strong->sendCurrent();
                }
            });
        } else {
            renderAll();
        }
        ccgsl::CCGSLAiSession::instance().setReplyFailedCallback(
            [weak = get_weak()](const std::string& err) {
                ccgsl::AppBus::instance().dispatch([weak, err]() {
                    if (const auto strong = weak.get()) {
                        strong->showAiFailureDialog(err);
                    }
                });
            });
        // 顶部额度条:先用本地 DPAPI 缓存画一次(零延迟、零网络),再后台刷新
        // (刷新只在通行证已登录时才真的发请求;未登录时 refreshAiCredentialNow()
        // 内部直接返回,一个字节都不发)。
        ApplyAiQuota();
        RefreshAiQuotaAsync();
        // 本页是**缓存**页(NavigationCacheMode::Required)⇒ 别的页面登录/登出之后本页
        // 既不重建也不会自己知道。每次重新进入(Loaded)都按当前账号状态重派生一次:
        // 用户在云存档页登录后再回到这里,顶部必须已经变成"已开通"(反之登出后要立刻
        // 变回"请登录")—— 需求第 7 条「一次登录,云存档/ai 公用」的界面侧。
        // 只读本地 DPAPI 缓存(ApplyAiQuota),**不**额外发网络请求:登录流程本身
        // 已经在同一个流程里把 AI 凭据落盘了(见 ui/BrowserLoginFlow.h)。
        try {
            const auto weak = get_weak();
            Loaded([weak](IInspectable const&, RoutedEventArgs const&) {
                if (const auto strong = weak.get()) {
                    ccgsl::ui::runUiAction("AiServerPage", "RefreshOnLoaded", [strong] {
                        strong->ApplyAiQuota();
                    });
                }
            });
        } catch (...) {
        }
    }

    // 官方 AI 服务剩余额度的**唯一渲染点**(照 CloudSavePage::ApplyQuota 的做法):
    // 首屏与刷新后都走这里,避免"两处各画一次"导致口径漂移。
    // 铁律:**只画条、不显示任何数字**(用户拍板)。
    // 边界:未开通 ⇒ 整条隐藏(绝不画一个会被读成"已用完"的 0%);
    //      已开通且额度用尽 ⇒ Value=0 + 告警色 + 文案换成产品定稿的那句。
    // ★ 本轮新增:**公共池(未登录)** 也有自己的条 —— 显示的是"池子的剩余"(不显示
    //   数字),颜色与账号那条**一眼可分**(账号=主题蓝 Accent,池子=中性灰),并且文案
    //   明说"多人共享":这条额度**可能在用户什么都没做的时候自己变少**(别人在花),
    //   不说这一句,用户就会以为"我没用怎么额度掉了"是 bug。
    void AiServerPage::ApplyAiQuota()
    {
        try {
            auto bar = AiQuotaBar();
            auto note = AiQuotaNote();
            if (!bar || !note) {
                return;
            }
            // 自有服务商:这条额度条只描述官方通道(自备的 Key 有没有钱我们不知道,
            // 画一根条只会误导),所以整块隐藏 —— 登录引导同理由此收掉(登录只对官方通道有意义)。
            if (!ccgsl::aiUsingOfficialServer()) {
                bar.Visibility(Visibility::Collapsed);
                note.Visibility(Visibility::Collapsed);
                ApplyAiLoginAffordance();
                return;
            }
            // ★ 看的是**生效凭据**(账号优先;未登录时是公共池凭据)—— 这是"未登录也能用"
            //   在额度条上的落点(旧实现只读账号文件 ⇒ 未登录时永远只画"请登录")。
            const ccgsl::ai::AiAccount acct = ccgsl::ai::loadEffectiveAiAccount();
            if (acct.virtualKey.empty()) {
                // 还没有任何凭据:不画条(0% 会被读成"额度已用完"),只留一句**如实**的去处。
                bar.Visibility(Visibility::Collapsed);
                note.Visibility(Visibility::Visible);
                note.Foreground(ccgsl::ui::themeBrush(L"TextFillColorSecondaryBrush", 0x666666));
                if (loginNeed() == LoginNeed::CredentialMissing) {
                    // 已登录、账号凭据没取到:这一句与登录条的状态句一致(同一状态).
                    note.Text(ccgsl::tr(L"已登录 CCGSL 通行证,但官方 AI 凭据还没取到。"));
                } else {
                    // 未登录:报**免登录通道**的状态(机器码 → 文案;都没有 ⇒ "正在获取")。
                    // 「免登录体验未开放」(ai_unavailable)这类状态只有在这里才说得出口,
                    // 否则用户会一直等一个永远不会来的凭据。
                    const char* key =
                        ccgsl::ai::aiAnonFailureKeyForState(ccgsl::ai::aiLastAnonFetchState());
                    note.Text(hstring(anonAiText(key[0] == '\0' ? ccgsl::ai::kAiAnonPreparingText : key)));
                }
                // 再派生一次**原地登录入口**(未登录 ⇒ 登录 / 注册(可选升级);
                // 已登录但凭据没取到 ⇒ 重试获取)。「只留一句去处」不再等于"叫用户切到云存档页"。
                ApplyAiLoginAffordance();
                return;
            }
            if (acct.anonymous) {
                // ===== 公共池(未登录)=====
                const ccgsl::ai::AiAnonState st = ccgsl::ai::aiAnonStateOf(acct);
                bar.Visibility(Visibility::Visible);
                bar.Value(acct.percentRemaining); // 只画条、不显示数字(池子的剩余)
                note.Visibility(Visibility::Visible);
                if (st == ccgsl::ai::AiAnonState::PoolExhausted
                    || st == ccgsl::ai::AiAnonState::PoolDegraded) {
                    // 用尽 / 上游干涸:0% + 告警色(与"正常"一眼可分);文案由**机器码**决定,
                    // 且**绝不说**「请自行配置api」(那是给有账号的人的话,R19)。
                    bar.Foreground(
                        ccgsl::ui::themeBrush(L"SystemFillColorCriticalBrush", 0xC42B1C));
                    note.Foreground(
                        ccgsl::ui::themeBrush(L"SystemFillColorCriticalBrush", 0xC42B1C));
                    note.Text(hstring(anonAiText(st == ccgsl::ai::AiAnonState::PoolExhausted
                                                     ? ccgsl::ai::kAiAnonPoolExhaustedText
                                                     : ccgsl::ai::kAiAnonPoolDegradedText)));
                } else {
                    // 正常:中性灰 —— 与账号那条的蓝**不同**色,一眼能看出"这不是你自己的额度"。
                    bar.Foreground(
                        ccgsl::ui::themeBrush(L"TextFillColorTertiaryBrush", 0x8A8A8A));
                    note.Foreground(
                        ccgsl::ui::themeBrush(L"TextFillColorSecondaryBrush", 0x666666));
                    note.Text(hstring(anonAiText(ccgsl::ai::kAiAnonPoolBarLabel)));
                }
                ApplyAiLoginAffordance();
                return;
            }
            // ===== 账号自己的额度(**下面这一整段与改动前逐字节一致**)=====
            // 已开通:条画的是**剩余**(满格 = 额度充足)。
            // ⚠ 与云存档那条相反(那条画"已用"),勿翻 —— cloudPercent() 的注释同理。
            bar.Visibility(Visibility::Visible);
            bar.Value(acct.percentRemaining);
            note.Visibility(Visibility::Visible);
            if (acct.exhausted || acct.percentRemaining <= 0) {
                // 额度用尽:0% + 告警色(与"正常/较满"一眼可分)。
                bar.Foreground(
                    ccgsl::ui::themeBrush(L"SystemFillColorCriticalBrush", 0xC42B1C));
                note.Foreground(
                    ccgsl::ui::themeBrush(L"SystemFillColorCriticalBrush", 0xC42B1C));
                // 文案 = 产品定稿那一句(**引用 core 的同一个常量**,不另抄一份)
                // + 一个明确的去处(设置页的自有 API 配置就是这条路的出口)。
                const std::wstring key = ccgsl::utf8ToWide(ccgsl::kAiQuotaExhaustedText);
                note.Text(hstring(ccgsl::trs(key.c_str())
                                  + ccgsl::trs(L" 可在「设置 → AI 服务器助手」填写自己的 API 地址与 Key 继续使用。")));
                // 额度用尽是**独立状态**:这里**不**给登录入口(凭据已就绪,再登录一次
                // 也换不来额度),登录条由 loginNeed() 收成 None。
                ApplyAiLoginAffordance();
                return;
            }
            bar.Foreground(ccgsl::ui::themeBrush(L"AccentFillColorDefaultBrush", 0x005FB8));
            note.Foreground(ccgsl::ui::themeBrush(L"TextFillColorSecondaryBrush", 0x666666));
            note.Text(ccgsl::tr(L"官方 AI 服务剩余试用额度(满格表示额度充足)。"));
            ApplyAiLoginAffordance();
        } catch (...) {
            // 额度条是**装饰性**信息:任何异常都不许影响页面其余部分(更不许崩)。
        }
    }

    void AiServerPage::RefreshAiQuotaAsync()
    {
        try {
            if (!ccgsl::aiUsingOfficialServer()) {
                return; // 自有服务商:不碰官方凭据
            }
            const auto weak = get_weak();
            ccgsl::runDetached([weak]() {
                // 阻塞在 worker 线程上(内部已串行化 + 全 catch)。
                // ★ 走 ensure(而不是只看账号那条):**未登录 ⇒ 拿公共池凭据**、
                //   已登录 ⇒ 拿账号凭据;已经就绪时一个字节都不发。这是"进入 AI 页
                //   就自动可用免登录体验"的落地点(需求:不登陆也能用 AI)。
                // ★ 参数 true = 页面进入时给**公共池**凭据保鲜:池子 Key 每天轮换,
                //   昨天那份今天只会 402,而额度条会拿昨天的余额说出"今天已用完"
                //   这种没有证据的话(用户一个请求都还没发)。
                ccgsl::ai::ensureOfficialAiCredentialNow(true);
                ccgsl::AppBus::instance().dispatch([weak]() {
                    if (const auto strong = weak.get()) {
                        strong->ApplyAiQuota();
                    }
                });
            });
        } catch (...) {
        }
    }

    // ============================================================================
    // 需求「登陆页面在ai开服页面也可以弹窗提示登陆,不用去云存档(且一次登陆,云存档/ai公用)」
    // + 新一轮「用户可以不登陆ccgsl通行证即可享受ai…登陆后即可不受限制」
    //
    // 三层含义,分别由下面的代码承担:
    //   ① **原地登录**:在**本页**弹登录窗(ShowAiLoginDialog),主按钮起的是
    //      云存档页那份浏览器登录流程的**同一个函数**
    //      (ccgsl::ui::runBrowserLoginFlow,ui/BrowserLoginFlow.h)⇒ 仓里只有一份登录实现;
    //   ② **一次登录两处共用**:登录落盘的是同一份 cloud::AccountState(cloud_account.bin),
    //      AI 凭据由**同一张 bearer** 换回来(流程第 ④ 步),所以云存档与 AI 看到的是同一个
    //      会话;登出时 core/CCGSLAuthClient.cpp::logout() 同时清 cloud_account.bin 与
    //      ai_account.bin(两个落盘层各自清一次);
    //   ③ **状态不许混**,而且登录**不再是准入条件**:未登录(公共池在跑) / 已登录但
    //      凭据没取到 / 额度用尽(账号的、公共池的,两种文案) 各不相同;
    //      只有"未登录且连公共池凭据都没有"才把登录当作**入口**给出,其余情况下登录
    //      都是**可选升级**(更多额度、不受并发限制)—— 见 loginNeed() 的四个状态。
    // ============================================================================

    AiServerPage::LoginNeed AiServerPage::loginNeed() const
    {
        // 四态判定本身是**纯函数**(core/CCGSLAiAccount.h 的 aiLoginNeedOf,可单编单跑:
        // scripts/pure_logic_ai_login_state_test.cpp 覆盖全部 16 种组合),这里只负责把
        // "本机当前事实"喂进去:
        //   走哪条通道 / 账号凭据在不在 / 公共池凭据在不在 / 通行证登录了没有。
        // 判据的口径(为什么"未登录但公共池在跑"是**工作状态**而不是被挡的状态)
        // 写在那个函数的头注释里。
        const ccgsl::ai::AiCredentialPresence p = ccgsl::ai::aiCredentialPresence();
        return ccgsl::ai::aiLoginNeedOf(ccgsl::aiUsingOfficialServer(), p.account, p.anonymous,
                                       ccgsl::cloud::isLoggedIn());
    }

    void AiServerPage::ApplyAiLoginAffordance()
    {
        try {
            auto bar = AiLoginBar();
            auto btn = AiLoginButton();
            auto hint = AiLoginNote();
            if (!bar || !btn || !hint) {
                return;
            }
            const LoginNeed need = loginNeed();
            if (need == LoginNeed::None) {
                bar.Visibility(Visibility::Collapsed);
                hint.Text(L"");
                return;
            }
            // ★ 登录条在**公共池(Anonymous)** 状态下**必须可见**:它是一条**升级**
            //   入口(更多额度 + 不受并发限制),不是"你必须登录才能用"的门。
            //   旧实现把 need == None 当成"什么都别显示",而当时"未登录"正是 None
            //   之外的另一个状态;现在 Anonymous 是**工作状态**,于是它必须走到这里 ——
            //   这一行就是"登录变成升级而不是门槛"在界面上的落点。
            bar.Visibility(Visibility::Visible);
            btn.IsEnabled(true);
            // 登录流程在跑时,同一个按钮变成「取消登录」(F9 口径与云存档页一致:
            // 内核收到取消后 250ms 内收尾,不会留一个线程傻等满 180 秒)。
            // 文案复用云存档页已有的那一条词条,不另造一句。
            if (m_aiLoginBusy) {
                btn.Content(box_value(ccgsl::tr(L"取消登录")));
                hint.Text(ccgsl::tr((need == LoginNeed::CredentialMissing)
                                        ? L"正在重新获取官方 AI 凭据…"
                                        : L"正在等待浏览器完成登录…(最多 180 秒)"));
                return;
            }
            if (need == LoginNeed::Anonymous) {
                // 已经有能用的通道(公共池):**劝升级**,不劝登录。
                // 显式 hstring():box_value 对 std::wstring 走的是 std::wstring_view 那条
                // 隐式转换,本仓既有风格一律显式(见同文件 box_value(ccgsl::tr(...)) 的 hstring)。
                btn.Content(box_value(hstring(anonAiText(ccgsl::ai::kAiAnonUpgradeButton))));
                hint.Text(hstring(anonAiText(ccgsl::ai::kAiAnonPoolBarLabel)));
                return;
            }
            if (need == LoginNeed::Upgrade) {
                btn.Content(box_value(ccgsl::tr(L"登录 / 注册")));
                hint.Text(hstring(anonAiText(ccgsl::ai::kAiAnonPreparingText)));
                return;
            }
            if (need == LoginNeed::CredentialMissing) {
                // 已登录、只是凭据没取到 ⇒ 给「重试获取」,**不是**再登录一次。
                btn.Content(box_value(ccgsl::tr(L"重试获取")));
                hint.Text(ccgsl::tr(L"已登录 CCGSL 通行证,但官方 AI 凭据还没取到。"));
            }
        } catch (...) {
            // 登录条是**引导性**信息:任何异常都不许影响对话区。
        }
    }

    void AiServerPage::AiLoginButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("AiServerPage", "LoginBarClick", [this] {
            // 登录流程在跑 ⇒ 这个按钮是**取消登录**(文案由 ApplyAiLoginAffordance 换)。
            if (m_aiLoginBusy) {
                ccgsl::cloud::browserLoginCancel();
                return;
            }
            // 否则按**当前状态**决定动作:已登录但凭据没取到 ⇒ 只重拉凭据;
            // 其余(未登录:公共池在跑 / 连公共池凭据都没有)⇒ 登录窗(它是**升级**入口)。
            // 状态**只求一次**(loginNeed() 会读两份 DPAPI 凭据文件 + 登录态,求三次是浪费)。
            const LoginNeed need = loginNeed();
            if (need == LoginNeed::CredentialMissing) {
                ShowAiCredentialMissingDialog();
                return;
            }
            if (need == LoginNeed::Anonymous || need == LoginNeed::Upgrade) {
                ShowAiLoginDialog();
            }
        });
    }

    // 登录弹窗:主按钮 = 登录 / 注册(起**同一个**浏览器登录流程)。
    // ★ 两种入口共用这一个弹窗,但**文案不同**,因为它们的语义不同:
    //   · Anonymous —— 用户**已经在用**(公共池),这里是**升级**建议:更多额度 +
    //     不受并发限制。绝不能说成"需要先登录"(他已经在用了);
    //   · Upgrade —— 连公共池凭据都还没有:这时登录是当前唯一能立刻走通的路,
    //     文案保持上一轮的原文(逐字节不变)。
    void AiServerPage::ShowAiLoginDialog()
    {
        if (m_aiLoginDialogOpen) {
            return; // 去重:同一时刻只弹一个
        }
        try {
            const bool upgrade = (loginNeed() == LoginNeed::Anonymous);
            m_aiLoginDialogOpen = true;
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(upgrade ? ccgsl::tr(L"登录后可获得你自己的额度")
                                        : ccgsl::tr(L"需要登录 CCGSL 通行证")));
            StackPanel panel;
            panel.Spacing(10);
            panel.MinWidth(420);
            TextBlock msg;
            msg.Text(upgrade
                         ? ccgsl::tr(
                               L"你现在使用的是公共体验额度(多人共享,最多 2 人同时使用,"
                               L"其他人排队)。登录 CCGSL 通行证后,可获得你账号自己的每天 ¥10 "
                               L"额度,且不受并发限制。登录在系统浏览器里完成"
                               L"(这里会自动等待,最多 180 秒)。")
                         : ccgsl::tr(
                               L"官方 AI 服务由 CCGSL 通行证账号开通:登录后会自动为你的账号开通官方 AI 服务,"
                               L"每位用户赠送试用额度。登录在系统浏览器里完成(这里会自动等待,最多 180 秒)。"));
            msg.TextWrapping(TextWrapping::Wrap);
            TextBlock hint;
            hint.Text(ccgsl::tr(
                L"一次登录,云存档与 AI 开服共用同一个账号,不需要再去「云存档」页登录一次。"));
            hint.Opacity(0.75);
            hint.FontSize(12);
            hint.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(msg);
            panel.Children().Append(hint);
            dlg.Content(panel);
            dlg.PrimaryButtonText(ccgsl::tr(L"登录 / 注册"));
            dlg.CloseButtonText(upgrade ? ccgsl::tr(L"继续免登录使用") : ccgsl::tr(L"稍后"));
            dlg.DefaultButton(ContentDialogButton::Primary);
            dlg.XamlRoot(XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            const auto weak = get_weak();
            dlg.PrimaryButtonClick([weak](ContentDialog const&,
                                          ContentDialogButtonClickEventArgs const&) {
                if (const auto strong = weak.get()) {
                    strong->m_aiLoginDialogOpen = false; // 起流程之后允许再次弹(失败时可重试)
                    strong->StartAiBrowserLogin();
                }
            });
            dlg.Closed([weak](ContentDialog const&, ContentDialogClosedEventArgs const&) {
                if (const auto strong = weak.get()) {
                    strong->m_aiLoginDialogOpen = false;
                }
            });
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
            m_aiLoginDialogOpen = false;
        }
    }

    // 「已登录但凭据没取到」弹窗:主按钮 = 重试获取(**不**引导登录;这是另一个状态)。
    void AiServerPage::ShowAiCredentialMissingDialog()
    {
        if (m_aiLoginDialogOpen) {
            return;
        }
        try {
            m_aiLoginDialogOpen = true;
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(ccgsl::tr(L"官方 AI 凭据还没就绪")));
            StackPanel panel;
            panel.Spacing(10);
            panel.MinWidth(420);
            TextBlock msg;
            msg.Text(ccgsl::tr(
                L"你已经登录 CCGSL 通行证,但官方 AI 凭据还没有取到(账号服务可能暂时不可达)。"
                L"点「重试获取」再试一次;若仍不行,可在「设置 → AI 服务器助手」"
                L"填写自己的 OpenAI 兼容服务继续使用 AI 开服助手。"));
            msg.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(msg);
            dlg.Content(panel);
            dlg.PrimaryButtonText(ccgsl::tr(L"重试获取"));
            dlg.CloseButtonText(ccgsl::tr(L"稍后"));
            dlg.DefaultButton(ContentDialogButton::Primary);
            dlg.XamlRoot(XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            const auto weak = get_weak();
            dlg.PrimaryButtonClick([weak](ContentDialog const&,
                                          ContentDialogButtonClickEventArgs const&) {
                if (const auto strong = weak.get()) {
                    strong->m_aiLoginDialogOpen = false;
                    strong->RetryAiCredentialFetch();
                }
            });
            dlg.Closed([weak](ContentDialog const&, ContentDialogClosedEventArgs const&) {
                if (const auto strong = weak.get()) {
                    strong->m_aiLoginDialogOpen = false;
                }
            });
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
            m_aiLoginDialogOpen = false;
        }
    }

    // 浏览器打不开时的手工入口(F1 口径与云存档页一致:URL 含一次性 state,**不写日志**)。
    void AiServerPage::ShowAiManualLoginUrlDialog(const std::string& manualUrl)
    {
        if (manualUrl.empty()) {
            return;
        }
        try {
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(ccgsl::tr(L"无法打开系统浏览器")));
            StackPanel panel;
            panel.Spacing(10);
            panel.MinWidth(420);
            TextBlock msg;
            msg.Text(ccgsl::tr(L"请手动访问下面这个地址完成登录(这里会继续等待,最多 180 秒):"));
            msg.TextWrapping(TextWrapping::Wrap);
            TextBox box;
            box.Text(ccgsl::utf8ToWide(manualUrl));
            box.IsReadOnly(true);
            box.TextWrapping(TextWrapping::Wrap);
            box.MinWidth(360);
            panel.Children().Append(msg);
            panel.Children().Append(box);
            dlg.Content(panel);
            dlg.CloseButtonText(ccgsl::tr(L"知道了"));
            dlg.XamlRoot(XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
        }
    }

    // ★ 原地登录:调的是云存档页**同一个**函数 ⇒ 不存在第二份登录实现。
    void AiServerPage::StartAiBrowserLogin()
    {
        ccgsl::ui::runUiAction("AiServerPage", "BrowserLogin", [this] {
            if (m_aiLoginBusy) {
                return; // 已经在跑
            }
            m_aiLoginBusy = true;
            ApplyAiLoginAffordance();
            const auto weak = get_weak();
            ccgsl::AppBus::instance().runWorker([weak]() {
                // 阻塞式(最长 180 秒 + 一次凭据往返)⇒ 只在 worker 线程上跑。
                ccgsl::ui::BrowserLoginFlowHooks hooks;
                hooks.onStarted = [weak](const ccgsl::cloud::BrowserLoginStart& started) {
                    if (started.browserOpened || started.loginUrl.empty()) {
                        return;
                    }
                    const std::string url = started.loginUrl;
                    ccgsl::AppBus::instance().dispatch([weak, url]() {
                        if (const auto strong = weak.get()) {
                            strong->ShowAiManualLoginUrlDialog(url);
                        }
                    });
                };
                const ccgsl::ui::BrowserLoginFlowResult r =
                    ccgsl::ui::runBrowserLoginFlow(hooks);
                ccgsl::AppBus::instance().dispatch([weak, r]() {
                    const auto strong = weak.get();
                    if (!strong) {
                        return;
                    }
                    try {
                        strong->m_aiLoginBusy = false;
                        if (r.ok) {
                            // 登录成功 ⇒ 凭据**已经在同一个流程里**落盘(ai_account.bin)
                            // ⇒ 本页不需要重启:重派生额度条/登录条 + 后台再确认一次。
                            strong->ApplyAiQuota();
                            strong->RefreshAiQuotaAsync();
                            ccgsl::CCGSLAiSession::instance().appendMessage(
                                "assistant",
                                ccgsl::wideToUtf8(ccgsl::trs(
                                    L"已登录 CCGSL 通行证,官方 AI 服务已为你的账号开通:"
                                    L"现在直接描述你的开服需求即可。这次登录云存档与 AI 共用同一个账号。")));
                            if (!r.aiCredentialOk) {
                                // 登录成立但第 ④ 步没成功 ⇒ 明确说出"凭据还没取到",
                                // **不**说"未登录"(那会把用户引回登录,而登录不是原因)。
                                ccgsl::CCGSLAiSession::instance().appendMessage(
                                    "assistant",
                                    ccgsl::wideToUtf8(ccgsl::trs(
                                        L"不过官方 AI 凭据这一次没有取到(账号服务可能暂时不可达):"
                                        L"请点顶部「重试获取」再试一次,"
                                        L"或在「设置 → AI 服务器助手」填写自己的 OpenAI 兼容服务。")));
                            }
                            return;
                        }
                        strong->ApplyAiLoginAffordance();
                        // 失败口径按内核给的原因分三类(逐字沿用既有文案)。
                        std::string why;
                        if (!r.began) {
                            why = ccgsl::wideToUtf8(
                                ccgsl::trs(L"浏览器登录失败: ") + ccgsl::utf8ToWide(r.error));
                        } else if (r.cancelled) {
                            why = ccgsl::wideToUtf8(ccgsl::trs(L"已取消浏览器登录。"));
                        } else {
                            why = ccgsl::wideToUtf8(ccgsl::trs(L"浏览器登录未完成: ")
                                                    + ccgsl::utf8ToWide(r.error));
                        }
                        ccgsl::CCGSLAiSession::instance().appendMessage("assistant", why);
                    } catch (...) {
                    }
                });
            });
        });
    }

    // 已登录、只是凭据没取到:只重拉凭据(**不**再登录一次)。
    void AiServerPage::RetryAiCredentialFetch()
    {
        ccgsl::ui::runUiAction("AiServerPage", "RetryAiCredential", [this] {
            if (m_aiLoginBusy) {
                return;
            }
            m_aiLoginBusy = true;
            ApplyAiLoginAffordance();
            const auto weak = get_weak();
            ccgsl::AppBus::instance().runWorker([weak]() {
                const bool ok = ccgsl::ai::refreshAiCredentialNow();
                ccgsl::AppBus::instance().dispatch([weak, ok]() {
                    const auto strong = weak.get();
                    if (!strong) {
                        return;
                    }
                    try {
                        strong->m_aiLoginBusy = false;
                        strong->ApplyAiQuota();
                        strong->RefreshAiQuotaAsync();
                        ccgsl::CCGSLAiSession::instance().appendMessage(
                            "assistant",
                            ccgsl::wideToUtf8(ccgsl::trs(
                                ok ? L"官方 AI 凭据已重新获取,现在可以使用官方 AI 服务了。"
                                   : L"仍然没能获取官方 AI 凭据:账号服务可能暂时不可达,请稍后重试;"
                                     L"也可以在「设置 → AI 服务器助手」填写自己的"
                                     L" OpenAI 兼容服务继续使用 AI 开服助手。")));
                    } catch (...) {
                    }
                });
            });
        });
    }

    AiServerPage::~AiServerPage()
    {
        ccgsl::CCGSLAiSession::instance().removeListener(m_sessionToken);
        ccgsl::AppBus::instance().removeAiTaskChangedListener(m_aiTaskToken);
    }

    // 会话事件(UI 线程)。
    void AiServerPage::onSessionChanged(int what)
    {
        if (what == 2) {
            // Delayed preview notifications must not recreate a final bubble.
            if (!ccgsl::CCGSLAiSession::instance().busy()) return;
            ensureStreamBubble();
            updateToolStatus();
            return;
        }
        if (what == 4) {
            const bool busy = ccgsl::CCGSLAiSession::instance().busy();
            setBusy(busy, busy ? L"AI 思考中…" : L"");
            return;
        }
        // 历史/回复/方案卡变化:全量重渲染(轻量,气泡数受限)。
        renderAll();
    }

    void AiServerPage::renderAll()
    {
        try {
            renderAllInner();
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("ai: renderAll failed: " + std::string(e.what()));
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("ai: renderAll failed: hresult 0x"
                            + ccgsl::hresultHex(static_cast<unsigned>(e.code())));
        } catch (...) {
            CCGSL_LOG_ERROR("ai: renderAll failed: unknown exception");
        }
    }

    void AiServerPage::renderAllInner()
    {
        auto& sess = ccgsl::CCGSLAiSession::instance();
        const auto hist = sess.history();
        CCGSL_LOG_INFO("ai: renderAll inner, messages=" + std::to_string(hist.size())
                       + " busy=" + (sess.busy() ? "1" : "0"));
        // 清空聊天列表(保留方案卡元素在 XAML 中,只清动态气泡)。
        try {
            ChatList().Children().Clear();
        } catch (...) {
        }
        m_streamBubble = nullptr;
        m_streamText = nullptr;
        m_streamThinkText = nullptr;
        m_streamThinkButton = nullptr;
        m_streamThinkVisible = false;
        for (const auto& m : hist) {
            if (m.role == "user") {
                appendBubble(m.content, ccgsl::ui::BubbleKind::User);
                continue;
            }
            std::string display;
            std::string plan;
            std::string op;
            ccgsl::CCGSLAiSession::parsePlanBlock(m.content, display, plan);
            ccgsl::CCGSLAiSession::parseOpBlock(display, display, op); // 再剥操作卡块。
            if (display.empty()) {
                continue; // 纯方案块/操作卡消息由卡片呈现。
            }
            std::string body, proc;
            ccgsl::CCGSLAiSession::splitProcessText(display, body, proc);
            const bool isError = m.content.rfind("请求失败", 0) == 0
                || m.content.rfind("执行方案时出错", 0) == 0;
            appendBubble(body.empty() ? display : body, ccgsl::ui::bubbleKindOf(false, isError), proc);
        }
        if (!hist.empty()) {
            EmptyHint().Visibility(Visibility::Collapsed);
        } else {
            EmptyHint().Visibility(Visibility::Visible);
            ccgsl::ui::reapplyLanguageLater(EmptyHint(), DispatcherQueue());
        }
        if (sess.busy()) {
            setBusy(true, L"AI 思考中…");
            ensureStreamBubble();
        } else {
            setBusy(false, L"");
        }
        // 操作卡(写操作确认)优先于方案卡。
        const std::string op = sess.opJson();
        const std::string plan = sess.planJson();
        if (!op.empty()) {
            showOpCard(op);
        } else if (plan.empty()) {
            PlanCard().Visibility(Visibility::Collapsed);
        } else {
            showPlanCard(plan);
        }
        applyAiTaskState();
        scrollToBottom();
    }

    // busy 时创建/更新流式气泡(视图态)。
    void AiServerPage::ensureStreamBubble()
    {
        auto& sess = ccgsl::CCGSLAiSession::instance();
        try {
            if (!m_streamText) {
                Border bubble;
                bubble.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
                bubble.Padding(ThicknessHelper::FromLengths(12, 8, 12, 8));
                bubble.MaxWidth(600);
                bubble.HorizontalAlignment(HorizontalAlignment::Left);
                const auto cardBrush = ccgsl::ui::themeBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBg)
                                           .try_as<Media::Brush>();
                const auto strokeBrush = ccgsl::ui::themeBrush(L"CardStrokeColorDefaultBrush", ccgsl::ui::kFallbackCardStroke)
                                             .try_as<Media::Brush>();
                const auto primaryBrush = ccgsl::ui::themeBrush(L"TextFillColorPrimaryBrush", ccgsl::ui::kFallbackTextPrimary)
                                              .try_as<Media::Brush>();
                const auto secondaryBrush = ccgsl::ui::themeBrush(L"TextFillColorSecondaryBrush", ccgsl::ui::kFallbackTextSecondary)
                                                .try_as<Media::Brush>();
                bubble.Background(cardBrush);
                bubble.BorderThickness(ThicknessHelper::FromLengths(1, 1, 1, 1));
                bubble.BorderBrush(strokeBrush);
                StackPanel panel;
                Button thinkBtn;
                thinkBtn.HorizontalAlignment(HorizontalAlignment::Left);
                thinkBtn.Background(Media::Brush{ nullptr });
                thinkBtn.BorderThickness(ThicknessHelper::FromLengths(0, 0, 0, 0));
                thinkBtn.Padding(ThicknessHelper::FromLengths(0, 2, 0, 2));
                thinkBtn.Foreground(secondaryBrush);
                thinkBtn.Visibility(Visibility::Collapsed);
                TextBlock thinkText;
                thinkText.TextWrapping(TextWrapping::Wrap);
                thinkText.IsTextSelectionEnabled(true);
                thinkText.Foreground(secondaryBrush);
                thinkText.FontSize(12);
                thinkText.Visibility(Visibility::Collapsed);
                TextBlock tb;
                tb.TextWrapping(TextWrapping::Wrap);
                tb.IsTextSelectionEnabled(true);
                tb.Foreground(primaryBrush);
                panel.Children().Append(thinkBtn);
                panel.Children().Append(thinkText);
                panel.Children().Append(tb);
                bubble.Child(panel);
                m_streamText = tb;
                m_streamThinkText = thinkText;
                m_streamThinkButton = thinkBtn;
                m_streamThinkVisible = false;
                m_streamBubble = bubble;
                const auto weak = get_weak();
                thinkBtn.Click([weak, thinkText, thinkBtn](IInspectable const&,
                                                           RoutedEventArgs const&) {
                    if (const auto strong = weak.get()) {
                        strong->toggleStreamThink(thinkText, thinkBtn);
                    }
                });
                ChatList().Children().Append(bubble);
            }
            const std::string body = sess.streamBody();
            const std::string fold = sess.streamFold();
            m_streamText.Text(hstring(ccgsl::utf8ToWide(body)));
            if (m_streamThinkText) {
                m_streamThinkText.Text(hstring(ccgsl::utf8ToWide(fold)));
            }
            if (m_streamThinkButton) {
                if (fold.empty()) {
                    m_streamThinkButton.Visibility(Visibility::Collapsed);
                    m_streamThinkText.Visibility(Visibility::Collapsed);
                    m_streamThinkVisible = false;
                } else {
                    m_streamThinkButton.Visibility(Visibility::Visible);
                    const auto len = ccgsl::utf8ToWide(fold).size();
                    m_streamThinkButton.Content(box_value(makeThinkFoldContent(m_streamThinkVisible, len)));
                }
            }
        } catch (...) {
        }
        scrollToBottom();
    }

    void AiServerPage::toggleStreamThink(const TextBlock& thinkText, const Button& thinkBtn)
    {
        m_streamThinkVisible = !m_streamThinkVisible;
        thinkText.Visibility(m_streamThinkVisible ? Visibility::Visible : Visibility::Collapsed);
        const auto len = thinkText.Text().size();
        thinkBtn.Content(box_value(makeThinkFoldContent(m_streamThinkVisible, len)));
    }

    // 深度思考折叠按钮内容:火花 LOGO + 字数提示(代码构建,图标几何见 CardUtils)。
    Microsoft::UI::Xaml::UIElement AiServerPage::makeThinkFoldContent(bool expanded, size_t len)
    {
        StackPanel sp;
        sp.Orientation(Orientation::Horizontal);
        sp.Spacing(6);
        Shapes::Path icon;
        icon.Width(14);
        icon.Height(14);
        icon.Stretch(Stretch::Uniform);
        try {
            icon.Data(ccgsl::ui::aiThinkingIconGeometry(14.0));
        } catch (...) {
        }
        const auto res = Application::Current().Resources();
        const auto secondaryBrush = res.Lookup(box_value(L"TextFillColorSecondaryBrush"))
                                        .try_as<Media::Brush>();
        icon.Fill(secondaryBrush);
        TextBlock t;
        t.Text(hstring(ccgsl::trs(L"深度思考过程(") + std::to_wstring(len)
                       + ccgsl::trs(L" 字 · 点击")
                       + (expanded ? ccgsl::trs(L"收起") : ccgsl::trs(L"展开")) + L")"));
        t.FontSize(12);
        t.VerticalAlignment(VerticalAlignment::Center);
        sp.Children().Append(icon);
        sp.Children().Append(t);
        return sp;
    }

    void AiServerPage::Send_Click(IInspectable const&, RoutedEventArgs const&)
    {
        sendCurrent();
    }

    void AiServerPage::InputBox_KeyDown(IInspectable const&,
                                        Input::KeyRoutedEventArgs const& e)
    {
        if (e.Key() == Windows::System::VirtualKey::Enter) {
            sendCurrent();
            e.Handled(true);
        }
    }

    void AiServerPage::Clear_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::CCGSLAiSession::instance().clear();
    }

    void AiServerPage::sendCurrent()
    {
        auto& sess = ccgsl::CCGSLAiSession::instance();
        if (sess.busy()) {
            return;
        }
        const std::string text = to_string(InputBox().Text());
        if (text.empty()) {
            return;
        }
        InputBox().Text(L"");
        // **准入闸门(顺序与 core/CCGSLAiSession::startChat 一致,不许调换)**:
        //   1) 凭据没就绪 —— 官方通道但本机没有能用的 AI 凭据。这里**必须再分**:
        //        · **未登录** ⇒ **不再弹"需要登录"**:需求要的是"不登陆也能用 AI"。
        //          改为**后台去拿公共池凭据**(不阻塞 UI),并如实说明"正在获取";
        //          登录入口依旧在顶部(它是**升级**,不是门);
        //        · **已登录但凭据没取到**(账号层不可达 / 服务退化)⇒ 弹「重试获取」,
        //          **不**引导再登录一次 —— 再登录一次解决不了它。
        //      **不是**引导去填服务器地址(地址是服务端下发的,用户不需要知道);
        //   2) 未接受条款 —— 官方通道且已有凭据:先弹条款。
        // 额度用尽是**独立状态**,在下面单独一条(判据 aiCredentialBlocksNewChat,
        // 服务端下发;账号与公共池的文案不同)。
        if (ccgsl::aiUsingOfficialServer() && !ccgsl::aiServiceReady()) {
            if (ccgsl::cloud::isLoggedIn()) {
                ccgsl::CCGSLAiSession::instance().appendMessage(
                    "assistant",
                    ccgsl::wideToUtf8(ccgsl::trs(
                        L"已登录 CCGSL 通行证,但官方 AI 凭据还没取到(账号服务可能暂时不可达)。"
                        L"已为你打开重试窗口;也可以在「设置 → AI 服务器助手」"
                        L"填写自己的 OpenAI 兼容服务信息。")));
                ShowAiCredentialMissingDialog();
            } else {
                // 免登录通道:后台取一份公共池凭据;这一次先把状态说清楚,让用户再发一次。
                ccgsl::ai::ensureOfficialAiCredentialAsync();
                const char* key =
                    ccgsl::ai::aiAnonFailureKeyForState(ccgsl::ai::aiLastAnonFetchState());
                ccgsl::CCGSLAiSession::instance().appendMessage(
                    "assistant",
                    ccgsl::wideToUtf8(
                        anonAiText(key[0] == '\0' ? ccgsl::ai::kAiAnonPreparingText : key)
                        + L" " + anonAiText(ccgsl::ai::kAiAnonUpgradeButton)));
            }
            return;
        }
        // 额度用尽(服务端下发的状态):**新对话直接不许发** —— 判据与 core 侧
        // (CCGSLAiSession::startChat)完全一致,而且是**两种凭据各一套文案**:
        //   · 账号 ⇒ 产品定稿那一句(**逐字节不变**)+ 设置页出路 + 额度用完弹窗;
        //   · 匿名(公共池)⇒ 公共额度那句(多人共享、可能被别人用完)+ **登录**
        //     这个真正的出路(对没有账号的人,"去配自己的 API"不是唯一的路,R19)。
        if (ccgsl::aiUsingOfficialServer()) {
            const ccgsl::ai::AiAccount eff = ccgsl::ai::loadEffectiveAiAccount();
            if (ccgsl::ai::aiCredentialBlocksNewChat(eff)) {
                if (eff.anonymous) {
                    const std::wstring anon = anonAiText(ccgsl::aiQuotaTerminalTextFor(true));
                    ccgsl::CCGSLAiSession::instance().appendMessage(
                        "assistant",
                        ccgsl::wideToUtf8(anon + L" "
                                          + anonAiText(ccgsl::ai::kAiAnonUpgradeButton)));
                    showAiFailureDialog(ccgsl::wideToUtf8(anon));
                } else {
                    const std::string blocked(ccgsl::kAiQuotaExhaustedText);
                    ccgsl::CCGSLAiSession::instance().appendMessage(
                        "assistant",
                        blocked
                            + ccgsl::wideToUtf8(ccgsl::trs(
                                  L" 可在「设置 → AI 服务器助手」填写自己的 API 地址与 Key 继续使用。")));
                    showAiFailureDialog(blocked); // 复用额度用完弹窗(独立标题 + 「前往设置」)
                }
                return;
            }
        }
        // 官方 AI 服务条款门:未配置自有服务商且未接受条款时先弹条款。
        ccgsl::ui::ensureAiTermsThen(
            XamlRoot(),
            [text]() { ccgsl::CCGSLAiSession::instance().send(text); },
            []() {
                ccgsl::CCGSLAiSession::instance().appendMessage(
                    "assistant",
                    "您未接受《CCGSL AI服务条款》,无法使用官方 AI 服务。"
                    "可重新发送并点击「接受并继续」,或在「设置 → AI 服务器助手」"
                    "填写自己的 OpenAI 兼容服务信息。");
            });
    }

    void AiServerPage::showAiFailureDialog(const std::string& err)
    {
        try {
            if (!ccgsl::aiUsingOfficialServer()) {
                return; // 自有服务商失败不弹官方提示
            }
            if (m_aiFailDialogOpen) {
                return; // 去重:同一时刻只弹一个
            }
            m_aiFailDialogOpen = true;
            // 判定"这次失败是额度用完":判据是 core 的**同一个常量**
            // (core/CCGSLLocalAgent.h 的 kAiQuotaExhaustedText,由
            // CCGSLLocalAgent.cpp 在 402 / error.code==insufficient_balance
            // 时作为失败文案发出)。两处各写一份字符串 = 改文案时静默错开。
            // ⚠ 文案可能已被 core 的 aiUserText() 翻成当前语言(匿名那几句走词条表),
            //   所以**中文原文与译文两边都要认**;否则 en_US 下会掉进下面那个
            //   "因官方服务器算力问题…建议前往设置" 的通用分支 —— 对没有账号的人
            //   既不是事实也没法照做(R19 那一类缺陷的另一种形态)。
            const auto matchesKey = [&err](const char* zh) {
                if (err.find(zh) != std::string::npos) {
                    return true;
                }
                const std::wstring w = ccgsl::trs(ccgsl::utf8ToWide(std::string(zh)).c_str());
                return err.find(ccgsl::wideToUtf8(w)) != std::string::npos;
            };
            const bool quotaExhausted = matchesKey(ccgsl::kAiQuotaExhaustedText);
            // 匿名(公共池)的**五种**失败态:用尽 / 上游干涸 / 未开放 / 服务暂时不可用 /
            // 拿凭据太频繁 —— 它们**不是**「前往设置」那类问题(用户没有账号,不需要也
            // 不该被劝去配 API)。(「正在获取…」是额度条那一处的话,不是弹窗的一个状态。)
            const bool anonExhausted = matchesKey(ccgsl::ai::kAiAnonPoolExhaustedText);
            const bool anonDegraded = matchesKey(ccgsl::ai::kAiAnonPoolDegradedText);
            const bool anonDisabled = matchesKey(ccgsl::ai::kAiAnonDisabledText);
            // ★ 契约核对补齐:**匿名失败态是五句,不是三句**(core 的
            //   aiTextIsAnonymousNotice() 认定的就是这五句)。漏掉下面两句,会让
            //   「官方 AI 服务暂时不可用」(ai_unavailable / ai_secret_drift)与
            //   「拿免登录凭据太频繁」(rate_limited)掉进最后那个通用分支 ——
            //   而那一分支的开头是"因官方服务器算力问题…建议前往设置",对没有账号的
            //   人既不是事实、也不是最该做的那件事(R19 的同一类缺陷,换了一个状态)。
            const bool anonUnavailable = matchesKey(ccgsl::ai::kAiAnonUnavailableText);
            const bool anonThrottled = matchesKey(ccgsl::ai::kAiAnonThrottledText);
            const bool anonNotice =
                anonExhausted || anonDegraded || anonDisabled || anonUnavailable || anonThrottled;
            // 排队(429 + concurrency_limit_exceeded)是**进度状态**,不是失败:
            // 它既不该弹「前往设置」,也不该说"服务器算力问题" —— 用户只是没排上队。
            const bool queued = matchesKey(ccgsl::kAiQueuedText);
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(queued ? ccgsl::tr(L"公共额度正在排队")
                                       : (quotaExhausted ? ccgsl::tr(L"AI 试用额度已用完")
                                                         : (anonExhausted
                                                                ? ccgsl::tr(L"公共体验额度已用完")
                                                                : ccgsl::tr(L"官方 AI 服务器提示")))));
            StackPanel panel;
            panel.Spacing(10);
            panel.MinWidth(420);
            TextBlock msg;
            if (queued) {
                // 排队:只说"在排队 + 稍后再试 + 登录不受并发限制"。**没有**「前往设置」。
                // 文案取 core 的**同一个常量**(kAiQueuedText,与 agent 循环那句同一份)。
                msg.Text(hstring(anonAiText(ccgsl::kAiQueuedText) + L"\n\n"
                                 + anonAiText(ccgsl::ai::kAiAnonUpgradeButton)));
            } else if (anonNotice) {
                // 匿名通道的失败态:文案**就是 core 那一份**(逐字,含"多人共享/可能被别人
                // 用完/上游干涸"这些必须说出来的事实);登录是**升级出路**,不是"你错了"。
                // 五句都在这里选,选择表与 core 的 aiTextIsAnonymousNotice() 一一对应
                // (少一句就会掉进下面那个"建议前往设置"的通用分支)。
                const char* const anonKey =
                    anonExhausted ? ccgsl::ai::kAiAnonPoolExhaustedText
                                  : (anonDegraded ? ccgsl::ai::kAiAnonPoolDegradedText
                                                  : (anonDisabled ? ccgsl::ai::kAiAnonDisabledText
                                                                  : (anonUnavailable
                                                                         ? ccgsl::ai::kAiAnonUnavailableText
                                                                         : ccgsl::ai::kAiAnonThrottledText)));
                const std::wstring anon = anonAiText(anonKey);
                msg.Text(hstring(anon + L"\n\n"
                                 + anonAiText(ccgsl::ai::kAiAnonUpgradeButton)));
            } else if (quotaExhausted) {
                // **产品定稿文案,逐字显示**:「您的试用额度用完，请自行配置api以继续
                // 使用Agent」。取值 = core 的常量 kAiQuotaExhaustedText(**全局唯一一份**,
                // 与拦截新对话、额度条是同一个常量),经 i18n 词条翻译(zh_CN 就是这一句
                // 原文,en_US 另一份译文)。⚠ 需求原话里"余额不足时显示"那半句是**触发
                // 条件**,不是要显示的文字 —— 逐字溯源见 core/CCGSLLocalAgent.h 的
                // 「需求溯源」注释块;把它当文案拼进来就是上一轮的用户可见缺陷。
                const std::wstring key = ccgsl::utf8ToWide(ccgsl::kAiQuotaExhaustedText);
                msg.Text(hstring(ccgsl::trs(key.c_str())
                                 + ccgsl::trs(L"\n\n官方赠送的试用额度每位用户只发一次,用完不补;"
                                              L"在「设置 → AI 服务器助手」填好自己的 API 地址与 Key "
                                              L"即可继续使用 AI 开服助手。")));
            } else {
                // Show the classified cause. A network/auth/protocol failure
                // does not establish a problem with official server capacity.
                msg.Text(hstring(ccgsl::utf8ToWide(err)));
            }
            msg.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(msg);
            dlg.Content(panel);
            // 排队 / 匿名失败态都**不给**「前往设置」(那不是它们的出路);
            // 只有额度用完(账号)才给 —— 那一句产品定稿本身就是"去配置你自己的 API"。
            const bool goSettings = quotaExhausted && !anonExhausted;
            if (queued) {
                dlg.CloseButtonText(ccgsl::tr(L"知道了"));
            } else if (anonExhausted) {
                // 公共额度用完:**登录**才是出路(而且这一按就走同一个登录流程)。
                dlg.PrimaryButtonText(ccgsl::tr(L"登录 / 注册"));
                dlg.CloseButtonText(ccgsl::tr(L"知道了"));
                dlg.DefaultButton(ContentDialogButton::Primary);
            } else if (goSettings) {
                dlg.PrimaryButtonText(ccgsl::tr(L"前往设置"));
                dlg.CloseButtonText(ccgsl::tr(L"知道了"));
                dlg.DefaultButton(ContentDialogButton::Primary);
            } else {
                dlg.CloseButtonText(ccgsl::tr(L"知道了"));
            }
            dlg.XamlRoot(XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            const auto weak = get_weak();
            if (anonExhausted) {
                dlg.PrimaryButtonClick([weak](ContentDialog const&,
                                              ContentDialogButtonClickEventArgs const&) {
                    if (const auto strong = weak.get()) {
                        strong->StartAiBrowserLogin(); // 与别处**同一个**登录流程
                    }
                });
            } else if (goSettings) {
                dlg.PrimaryButtonClick([weak](ContentDialog const&,
                                              ContentDialogButtonClickEventArgs const&) {
                    if (const auto strong = weak.get()) {
                        ccgsl::AppBus::instance().requestNav("settings");
                    }
                });
            }
            dlg.Closed([weak](ContentDialog const&, ContentDialogClosedEventArgs const&) {
                if (const auto strong = weak.get()) {
                    strong->m_aiFailDialogOpen = false;
                }
            });
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
            m_aiFailDialogOpen = false;
        }
    }

    void AiServerPage::showPlanCard(const std::string& planJson)
    {
        try {
            const auto plan = nlohmann::json::parse(planJson);
            std::string s;
            s += ccgsl::wideToUtf8(ccgsl::trs(L"服务器名:"))
                 + plan.value("server_name", ccgsl::wideToUtf8(ccgsl::trs(L"(未命名)"))) + "\n";
            std::string core = plan.value("loader", std::string("paper"));
            const std::string mc = plan.value("mc_version", "");
            if (!mc.empty()) {
                core += " " + mc;
            }
            const int players = plan.value("player_count", 0);
            const int mem = plan.value("memory_mb", 0);
            core += ",";
            if (players > 0) {
                core += ccgsl::wideToUtf8(ccgsl::trs(L"预计 ")) + std::to_string(players) + ccgsl::wideToUtf8(ccgsl::trs(L" 人"));
            }
            if (mem > 0) {
                core += ccgsl::wideToUtf8(ccgsl::trs(L"、内存 ")) + std::to_string(mem) + " MB";
            }
            s += ccgsl::wideToUtf8(ccgsl::trs(L"核心:")) + core + "\n";
            const auto addons = plan.value("addons", nlohmann::json::array());
            if (addons.is_array() && !addons.empty()) {
                s += ccgsl::wideToUtf8(ccgsl::trs(L"插件/模组(")) + std::to_string(addons.size()) + ccgsl::wideToUtf8(ccgsl::trs(L" 个):"));
                for (size_t i = 0; i < addons.size(); ++i) {
                    if (i) {
                        s += ccgsl::wideToUtf8(ccgsl::trs(L"、"));
                    }
                    s += addons[i].value("name", std::string("?"));
                }
            } else {
                s += ccgsl::wideToUtf8(ccgsl::trs(L"插件/模组:无"));
            }
            PlanSummary().Text(hstring(ccgsl::utf8ToWide(s)));
            PlanTitle().Text(ccgsl::tr(L"AI 开服方案"));
            PlanAcceptButton().Content(box_value(ccgsl::tr(L"同意并安装")));
            PlanRejectButton().Content(box_value(ccgsl::tr(L"放弃")));
            PlanCard().Visibility(Visibility::Visible);
        } catch (...) {
            CCGSL_LOG_ERROR("ai: plan parse failed");
        }
    }

    void AiServerPage::showOpCard(const std::string& opJson)
    {
        try {
            const auto op = nlohmann::json::parse(opJson);
            const std::string title = op.value("title", ccgsl::wideToUtf8(ccgsl::trs(L"AI 操作")));
            const std::string summary = op.value("summary", std::string());
            const auto tools = op.value("tools", nlohmann::json::array());
            std::string s = summary;
            if (tools.is_array() && !tools.empty()) {
                if (!s.empty()) {
                    s += "\n";
                }
                s += ccgsl::wideToUtf8(ccgsl::trs(L"将执行 ")) + std::to_string(tools.size())
                     + ccgsl::wideToUtf8(ccgsl::trs(L" 个步骤。"));
            }
            PlanTitle().Text(hstring(ccgsl::utf8ToWide(title)));
            PlanSummary().Text(hstring(ccgsl::utf8ToWide(s)));
            PlanAcceptButton().Content(box_value(ccgsl::tr(L"同意并执行")));
            PlanRejectButton().Content(box_value(ccgsl::tr(L"取消")));
            PlanCard().Visibility(Visibility::Visible);
        } catch (...) {
            CCGSL_LOG_ERROR("ai: op card parse failed");
        }
    }

    void AiServerPage::PlanAccept_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& sess = ccgsl::CCGSLAiSession::instance();
        if (sess.busy()) {
            return;
        }
        if (!sess.opJson().empty()) {
            PlanCard().Visibility(Visibility::Collapsed);
            setBusy(true, L"正在执行操作…");
            executeOp();
            return;
        }
        if (sess.planJson().empty()) {
            return;
        }
        PlanCard().Visibility(Visibility::Collapsed);
        setBusy(true, L"开始执行开服方案…");
        executePlan();
    }

    void AiServerPage::PlanReject_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& sess = ccgsl::CCGSLAiSession::instance();
        if (sess.busy()) {
            return;
        }
        if (!sess.opJson().empty()) {
            nlohmann::json op;
            std::string title = "AI 操作";
            try {
                op = nlohmann::json::parse(sess.opJson());
                title = op.value("title", title);
            } catch (...) {
            }
            sess.setOpJson("");
            sess.appendMessage("assistant", "已取消操作「" + title + "」。你可以提出新的要求。");
            return;
        }
        sess.setPlanJson("");
        sess.appendMessage("assistant", "好的,已放弃该方案。你可以继续提出新的需求。");
    }

    void AiServerPage::executePlan()
    {
        auto& sess = ccgsl::CCGSLAiSession::instance();
        nlohmann::json plan;
        try {
            plan = nlohmann::json::parse(sess.planJson());
        } catch (...) {
            setBusy(false, L"");
            sess.setPlanJson("");
            sess.appendMessage("assistant", "方案数据解析失败,请重新生成方案。");
            return;
        }
        sess.setPlanJson("");
        // 执行体已搬到 ui/AiTaskRunner.cpp(与任务中心「重跑」同一入口)。
        ccgsl::ui::startAiPlan(plan, sess.sessionId());
    }

    void AiServerPage::appendBubble(const std::string& text, ccgsl::ui::BubbleKind kind,
                                    const std::string& processText)
    {
        // F-395:原来的 (user, error) 两个 bool 换成一个气泡状态枚举,体内不再保留
        // 那对布尔 —— 所有分支直接判 kind(旧语义 error 优先已由 bubbleKindOf 保证)。
        try {
            Border bubble;
            bubble.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
            bubble.Padding(ThicknessHelper::FromLengths(12, 8, 12, 8));
            bubble.MaxWidth(600);
            bubble.HorizontalAlignment(kind == ccgsl::ui::BubbleKind::User
                                            ? HorizontalAlignment::Right
                                            : HorizontalAlignment::Left);
            const auto res = Application::Current().Resources();
            if (kind == ccgsl::ui::BubbleKind::User) {
                bubble.Background(res.Lookup(box_value(L"AccentFillColorDefaultBrush"))
                                      .try_as<Media::Brush>());
            } else {
                bubble.Background(res.Lookup(box_value(L"CardBackgroundFillColorDefaultBrush"))
                                      .try_as<Media::Brush>());
                bubble.BorderThickness(ThicknessHelper::FromLengths(1, 1, 1, 1));
                bubble.BorderBrush(res.Lookup(box_value(L"CardStrokeColorDefaultBrush"))
                                       .try_as<Media::Brush>());
            }
            // Markdown 渲染(标题/加粗/斜体/代码/列表/引用/链接);
            // 渲染失败时回退纯文本。
            Microsoft::UI::Xaml::UIElement content{ nullptr };
            try {
                content = ccgsl::ui::renderMarkdown(text, kind);
            } catch (...) {
            }
            if (!content) {
                TextBlock tb;
                tb.Text(hstring(ccgsl::utf8ToWide(text)));
                tb.TextWrapping(TextWrapping::Wrap);
                tb.IsTextSelectionEnabled(true);
                if (kind == ccgsl::ui::BubbleKind::User) {
                    tb.Foreground(res.Lookup(box_value(L"TextOnAccentFillColorPrimaryBrush"))
                                      .try_as<Media::Brush>());
                } else if (kind == ccgsl::ui::BubbleKind::Error) {
                    tb.Foreground(res.Lookup(box_value(L"SystemFillColorCriticalBrush"))
                                      .try_as<Media::Brush>());
                }
                content = tb;
            }
            // AI 气泡:过程叙述/思考默认折叠,点击展开;无过程内容时直接渲染正文。
            Microsoft::UI::Xaml::UIElement child = content;
            if (kind == ccgsl::ui::BubbleKind::Assistant && !processText.empty()) {
                StackPanel panel;
                Button foldBtn;
                foldBtn.HorizontalAlignment(HorizontalAlignment::Left);
                foldBtn.Background(Media::Brush{ nullptr });
                foldBtn.BorderThickness(ThicknessHelper::FromLengths(0, 0, 0, 0));
                foldBtn.Padding(ThicknessHelper::FromLengths(0, 2, 0, 2));
                foldBtn.Foreground(res.Lookup(box_value(L"TextFillColorSecondaryBrush"))
                                       .try_as<Media::Brush>());
                const auto plen = ccgsl::utf8ToWide(processText).size();
                foldBtn.Content(box_value(makeThinkFoldContent(false, plen)));
                TextBlock foldText;
                foldText.Text(hstring(ccgsl::utf8ToWide(processText)));
                foldText.TextWrapping(TextWrapping::Wrap);
                foldText.IsTextSelectionEnabled(true);
                foldText.Foreground(res.Lookup(box_value(L"TextFillColorSecondaryBrush"))
                                        .try_as<Media::Brush>());
                foldText.FontSize(12);
                foldText.Visibility(Visibility::Collapsed);
                panel.Children().Append(foldBtn);
                panel.Children().Append(foldText);
                panel.Children().Append(content);
                const auto weak = get_weak();
                foldBtn.Click([weak, foldBtn, foldText](IInspectable const&,
                                                        RoutedEventArgs const&) {
                    const auto strong = weak.get();
                    if (!strong) {
                        return;
                    }
                    const bool nowVisible = foldText.Visibility() == Visibility::Visible;
                    foldText.Visibility(nowVisible ? Visibility::Collapsed : Visibility::Visible);
                    const auto wlen = foldText.Text().size();
                    foldBtn.Content(box_value(strong->makeThinkFoldContent(nowVisible, wlen)));
                });
                child = panel;
            }
            // 注意:子元素必须先摘除再挂到新父级(WinUI 不允许二次挂载,
            // 直接 Append 已挂载元素会抛 E_INVALIDARG 导致气泡整体消失)。
            {
                StackPanel outer;
                outer.Children().Append(child);
                Button copyBtn;
                copyBtn.Content(box_value(ccgsl::tr(L"复制全文")));
                copyBtn.FontSize(11);
                copyBtn.Opacity(0.6);
                copyBtn.HorizontalAlignment(HorizontalAlignment::Right);
                copyBtn.Background(Media::Brush{ nullptr });
                copyBtn.BorderThickness(ThicknessHelper::FromLengths(0, 0, 0, 0));
                copyBtn.Margin(ThicknessHelper::FromLengths(0, 4, 0, 0));
                copyBtn.Click([text](IInspectable const&, RoutedEventArgs const&) {
                    try {
                        Windows::ApplicationModel::DataTransfer::DataPackage pkg;
                        pkg.SetText(hstring(ccgsl::utf8ToWide(text)));
                        Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(pkg);
                    } catch (...) {
                    }
                });
                outer.Children().Append(copyBtn);
                bubble.Child(outer);
            }
            ChatList().Children().Append(bubble);
        } catch (const winrt::hresult_error& e) {
            const std::string preview = text.size() > 60 ? text.substr(0, 60) : text;
            CCGSL_LOG_ERROR("ai: appendBubble failed: hresult 0x"
                            + ccgsl::hresultHex(static_cast<unsigned>(e.code()))
                            + " " + winrt::to_string(e.message()) + " | user="
                            + std::string(kind == ccgsl::ui::BubbleKind::User ? "1" : "0") + " len="
                            + std::to_string(text.size()) + " :: " + preview);
        } catch (const std::exception& e) {
            const std::string preview = text.size() > 60 ? text.substr(0, 60) : text;
            CCGSL_LOG_ERROR("ai: appendBubble failed: " + std::string(e.what()) + " | user="
                            + std::string(kind == ccgsl::ui::BubbleKind::User ? "1" : "0") + " len="
                            + std::to_string(text.size()) + " :: " + preview);
        } catch (...) {
            const std::string preview = text.size() > 60 ? text.substr(0, 60) : text;
            CCGSL_LOG_ERROR("ai: appendBubble failed: unknown | user="
                            + std::string(kind == ccgsl::ui::BubbleKind::User ? "1" : "0") + " len="
                            + std::to_string(text.size()) + " :: " + preview);
        }
    }

    // 全局任务状态:恢复/显示后台执行进度与结果。
    void AiServerPage::applyAiTaskState()
    {
        auto& bus = ccgsl::AppBus::instance();
        if (bus.aiTaskRunning()) {
            setBusy(true, bus.aiTaskStep());
        } else if (!ccgsl::CCGSLAiSession::instance().busy()) {
            setBusy(false, L"");
        }
        std::wstring summary;
        bool error = false;
        if (bus.takeAiTaskResult(summary, error)) {
            const std::string s = ccgsl::wideToUtf8(summary);
            appendBubble(s, ccgsl::ui::bubbleKindOf(false, error));
            scrollToBottom();
            if (!error) {
                // 完成对话框:可一键前往管理页。
                try {
                    ContentDialog dlg;
                    ccgsl::ui::applyDialogTheme(dlg);
                    dlg.Title(box_value(ccgsl::tr(L"开服完成")));
                    dlg.Content(box_value(ccgsl::tr(L"AI 开服任务已执行完成,可以在管理页启动服务器。")));
                    dlg.PrimaryButtonText(ccgsl::tr(L"前往管理"));
                    dlg.CloseButtonText(ccgsl::tr(L"稍后"));
                    dlg.DefaultButton(ContentDialogButton::Primary);
                    dlg.XamlRoot(this->XamlRoot());
                    ccgsl::ui::applyDialogTheme(dlg);
                    dlg.PrimaryButtonClick(
                        [](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
                            ccgsl::AppBus::instance().requestNav("manager");
                        });
                    ccgsl::ui::showDialogTotal(dlg);
                } catch (...) {
                }
            }
        }
    }

    void AiServerPage::setBusy(bool busy, const std::wstring& text)
    {
        BusyRing().IsActive(busy);
        BusyText().Text(hstring(text));
        SendButton().IsEnabled(!busy);
        if (!busy) {
            ToolStatusText().Visibility(Visibility::Collapsed);
            ToolStatusText().Text(L"");
        }
    }

    void AiServerPage::updateToolStatus()
    {
        auto& sess = ccgsl::CCGSLAiSession::instance();
        const std::string ts = sess.toolStatus();
        if (!ts.empty() && sess.busy()) {
            ToolStatusText().Text(hstring(ccgsl::trs(L"调用 ") + ccgsl::utf8ToWide(ts) + ccgsl::trs(L" 工具中…")));
            ToolStatusText().Visibility(Visibility::Visible);
        } else {
            ToolStatusText().Visibility(Visibility::Collapsed);
        }
    }

    void AiServerPage::scrollToBottom()
    {
        try {
            ChatScroll().UpdateLayout();
            ChatScroll().ChangeView(nullptr, ChatScroll().ScrollableHeight(), nullptr, true);
        } catch (...) {
        }
    }
}
