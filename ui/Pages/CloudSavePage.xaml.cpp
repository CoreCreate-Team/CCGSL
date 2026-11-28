// CloudSavePage.xaml.cpp - 云存档页(主窗口一级页,导航 Tag "cloud")。
//
// 职责边界(W-C4 集成):
//   · 只调用 SPEC 第 11 节的**冻结接口**(core/CCGSLCloudConfig / CCGSLAuthClient /
//     CCGSLCloudAccount / CCGSLBackupFilter / CCGSLCloudBackup / CCGSLCloudBackupStore /
//     CCGSLCloudScheduler),一行内核实现都不改;
//   · 所有网络调用都在 ui/AppBus::runWorker 的后台线程上跑;回调一律经
//     AppBus::dispatch + get_weak()/uiAlive() 存活闸门回 UI 线程
//     (口径见 ui/CardUtils.h:52-140 与 ui/Pages/DownloadPage.xaml.h:29);
//   · 所有 ShowAsync 只经 ui::showDialogTotal(见 ui/DialogUtils.h:14-23);
//   · 服务端地址**不在页面上出现**:官方域名是编译期兜底
//     (core/CCGSLCloudConfig.h 的 kOfficialCloudBaseUrl / kOfficialCloudTransferBaseUrl),
//     configured() 恒为真,用户只需要一个「登录 / 注册」按钮;
//   · 手机号 / 验证码 / token 一律不进日志(logger 无脱敏,SPEC 第 7 节第 3 条)。

#include "pch.h"
#include "CloudSavePage.xaml.h"
#if __has_include("CloudSavePage.g.cpp")
#include "CloudSavePage.g.cpp"
#endif

#include "core/CCGSLAiAccount.h" // 官方 AI 凭据(登录流程里的第 ④ 步,见 ui/BrowserLoginFlow.h)
#include "core/CCGSLAuthClient.h"
#include "core/CCGSLBackupContentStore.h" // P2 适配层:每服务器 backup_content 的唯一落点
#include "core/CCGSLBackupFilter.h"
#include "core/CCGSLBackupMsg.h"          // 状态行的粘性闸门(安全拒绝不被刷新覆盖)
#include "core/CCGSLBackupTree.h"
#include "core/CCGSLBackupTreeScan.h"     // worldDirsForServer(后台线程用)
#include "core/CCGSLBrowserLogin.h" // 浏览器登录(起回环监听 + 等回调 + 兑换的唯一入口)
#include "core/CCGSLCloudAccount.h"
#include "core/CCGSLCloudBackup.h"
#include "core/CCGSLCloudBackupStore.h"
#include "core/CCGSLCloudConfig.h"
#include "core/CCGSLCloudScheduler.h"
#include "core/CCGSLCloudUpload.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLEncoding.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLLoopbackAuth.h" // 回环登录的监听生命上限(现由 ui/BrowserLoginFlow.h 使用)
#include "core/CCGSLServerManager.h"
#include "ui/ActionGuard.h"
#include "ui/AppBus.h"
#include "ui/AppTasks.h"
#include "ui/BrowserLoginFlow.h" // ★ 浏览器登录的**唯一实现**(AI 开服页原地登录用的是同一个)
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/Pages/CloudUploadModeDialog.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <atomic>
#include <type_traits>
#include <utility>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "CloudSavePageDetail.h"

    CloudSavePage::CloudSavePage()
    {
        InitializeComponent();
        m_disposed.store(false);
        // 一次性诊断行:页面构造完成。这个 ASCII token 同时是"本文件的改动真的
        // 被编进 exe"的天然见证串(SPEC 第 15 节第 4 条:"改动是否进了产物"只能靠
        // exe 里的 ASCII 串判定)。token 刻意**不带空格**,这样能直接用
        // sync_and_build.sh 的 --assert-string(只接受 [A-Za-z0-9_.:-])核验 ——
        // 别把它"顺手"改成 ": " 风格,否则工具侧断言会失效。
        ccgsl::CCGSLLogger::instance().info("cloudsave:page ready");
        // 自动备份调度线程:云存档页与设置页任一入口先到都行;start() 幂等、
        // 每次从落盘配置恢复(未启用就是什么都不做)。
        try {
            ccgsl::cloud::CloudScheduler::instance().start();
        } catch (...) {
        }
        // 验证码冷却倒计时已随短信登录一起删除(SPEC §17.1:应用内没有任何发码入口 ⇒
        // 不需要 1 秒 tick,也不需要 m_smsTimer/m_cooldownSec 两个成员)。
        // 浏览器登录的等待不在这里做任何 UI 计时:超时(180 秒)由内核的
        // browserLoginWait() 自己收口,界面**不**给倒计时承诺(SPEC §1.8 明令)。
        // 页面构建整链隔离异常:页面构造函数里抛出去会被导航层接住并记日志
        // (MainWindowNavigation.cpp:108-140 的口径),但这里能就地兜住更好。
        ccgsl::ui::runUiAction("CloudSavePage", "BuildSections", [this] {
            BuildLoginSection();
            BuildBackupNowSection();
            BuildBackupListSection();
        });
        const auto weak = get_weak();
        Loaded([weak](IInspectable const&, RoutedEventArgs const&) {
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                if (strong->m_refreshLoginOnLoad) {
                    strong->m_refreshLoginOnLoad = false;
                    ccgsl::ui::runUiAction("CloudSavePage", "ReloadBrowserLogin", [&] {
                        strong->BuildLoginSection();
                        strong->BuildBackupListSection();
                        strong->RunBackupButton().IsEnabled(
                            !strong->m_cards.empty() && !strong->m_cardScanInFlight && !strong->m_busy.load());
                    });
                }
                // A constructor's asynchronous scan can finish before IsLoaded becomes true.
                if (strong->m_cards.empty() || !ccgsl::ui::pendingCloudUploadTarget().empty()) {
                    strong->RefreshServerCards();
                } else {
                    strong->ApplyPendingUploadTarget();
                }
            }
        });
        Unloaded([weak](IInspectable const&, RoutedEventArgs const&) {
            if (const auto strong = weak.get()) strong->DetachBrowserLogin();
        });
    }

    CloudSavePage::~CloudSavePage()
    {
        // "已销毁"必须先置位:异步回调回来时不得再碰本页(见 uiAlive 的口径)。
        m_disposed.store(true);
        // 页面被销毁 = 用户离开:正在等的浏览器登录立刻取消(内核 250ms 内收尾,
        // 关掉回环监听并清零 verifier/state),不留一个后台线程傻等 180 秒。
        if (m_loginAttempt) m_loginAttempt->store(true);
        // 注意:**不**在这里取消正在跑的云备份 —— 用户切走页面不等于要放弃上传;
        // 任务中心(AppTasks)仍在显示进度,完成回调被存活闸门丢掉即可。
    }

    // ---------------------------------------------------------------- 构建 ----

    void CloudSavePage::BuildLoginSection()
    {
        m_loginButton = nullptr;
        m_cancelLoginButton = nullptr;
        m_manualUrlBox = nullptr;
        m_quotaText = nullptr;
        m_quotaBar = nullptr;
        LoginPanel().Children().Clear();
        const auto weak = get_weak();

        // 1) 已登录:掩码手机号 + 配额用量(进度条)+ 刷新 / 登出。
        //
        // 注:曾经的第一分支是"未配置服务端地址 ⇒ 让用户填 account/transfer 地址并保存"。
        // 那个分支连同两个 TextBox 与「保存地址」按钮已经**整段删除** —— 官方域名是
        // 编译期兜底(core/CCGSLCloudConfig.h 的 kOfficialCloudBaseUrl /
        // kOfficialCloudTransferBaseUrl),configured() 恒为真,页面不再需要地址入口;
        // 运行期配置**也改不动**地址(用户拍板:只能连官方域;老配置的存量值由
        // cloud::migrateLegacyCloudAddresses() 启动时改写)。
        if (ccgsl::cloud::isLoggedIn()) {
            const ccgsl::cloud::AccountState acct = ccgsl::cloud::loadAccount();

            StackPanel line;
            line.Orientation(Orientation::Horizontal);
            line.Spacing(12);
            TextBlock phone;
            phone.Text(acct.phoneMasked.empty() ? ccgsl::tr(L"已登录") : H(acct.phoneMasked));
            phone.FontSize(16);
            phone.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
            phone.VerticalAlignment(VerticalAlignment::Center);
            line.Children().Append(phone);
            LoginPanel().Children().Append(line);

            ProgressBar bar;
            bar.Minimum(0);
            bar.Maximum(100);
            bar.Value(0);
            bar.Height(6);
            bar.HorizontalAlignment(HorizontalAlignment::Stretch);
            m_quotaBar = bar;
            LoginPanel().Children().Append(bar);

            TextBlock quota;
            quota.Text(ccgsl::tr(L"正在读取云端用量…"));
            quota.Opacity(0.75);
            quota.TextWrapping(TextWrapping::Wrap);
            m_quotaText = quota;
            LoginPanel().Children().Append(quota);

            StackPanel btns;
            btns.Orientation(Orientation::Horizontal);
            btns.Spacing(8);
            Button refresh;
            refresh.Content(box_value(ccgsl::tr(L"刷新用量")));
            refresh.Click([weak](IInspectable const&, RoutedEventArgs const&) {
                if (const auto strong = weak.get()) {
                    try {
                        strong->OnRefreshQuota();
                    } catch (...) {
                    }
                }
            });
            btns.Children().Append(refresh);

            Button logout;
            logout.Content(box_value(ccgsl::tr(L"登出")));
            logout.Click([weak](IInspectable const&, RoutedEventArgs const&) {
                if (const auto strong = weak.get()) {
                    try {
                        strong->OnLogout();
                    } catch (...) {
                    }
                }
            });
            btns.Children().Append(logout);
            LoginPanel().Children().Append(btns);

            OnRefreshQuota();
            return;
        }

        // 2) 未登录:一个主按钮「登录 / 注册」(走**浏览器登录**流程,SPEC §17.1)。
        //    应用内**没有**手机号输入框、**没有**发码按钮 —— 手机号与短信验证码都只在
        //    系统浏览器里的站点页面输入,本机只等 127.0.0.1 回环回调(见 CCGSLBrowserLogin.h)。
        TextBlock hint;
        hint.Text(ccgsl::tr(L"登录会在系统浏览器里完成,请在那里输入手机号与短信验证码。"));
        hint.Opacity(0.8);
        hint.TextWrapping(TextWrapping::Wrap);
        LoginPanel().Children().Append(hint);

        StackPanel r1;
        r1.Orientation(Orientation::Horizontal);
        r1.Spacing(8);
        Button login;
        login.Content(box_value(ccgsl::tr(L"登录 / 注册")));
        cloudApplyAccent(login);
        login.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (const auto strong = weak.get()) {
                try {
                    strong->OnBrowserLogin();
                } catch (...) {
                }
            }
        });
        m_loginButton = login;
        r1.Children().Append(login);

        // F9:用户主动取消。默认禁用 —— 只有"正在等待浏览器"时才可点。
        Button cancel;
        cancel.Content(box_value(ccgsl::tr(L"取消登录")));
        cancel.IsEnabled(false);
        cancel.Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (const auto strong = weak.get()) {
                try {
                    strong->OnCancelLogin();
                } catch (...) {
                }
            }
        });
        m_cancelLoginButton = cancel;
        r1.Children().Append(cancel);
        LoginPanel().Children().Append(r1);

        TextBlock hint2;
        hint2.Text(ccgsl::tr(L"这里会自动等待(最多 180 秒)。"));
        hint2.Opacity(0.6);
        hint2.FontSize(12);
        hint2.TextWrapping(TextWrapping::Wrap);
        LoginPanel().Children().Append(hint2);
    }

    // F-4:提示句的**单一实现**。B3 的语义不变(基线句只说我们自己的账本;回收站文案
    // 只在"已知 trashedBytes>0"时追加,不读 /health.storage.backend),但它现在可以被
    // 重复调用 —— ApplyQuota() 拿到 /me 之后会再调一次,于是首屏渲染时缺失的那半句
    // 会在配额回来时补上。
    void CloudSavePage::RefreshBackupsHint()
    {
        if (!BackupsHint()) {
            return;
        }
        if (!ccgsl::cloud::isLoggedIn()) {
            BackupsHint().Text(ccgsl::tr(L"登录后查看云端备份。"));
            return;
        }
        std::wstring hint = ccgsl::trs(L"可恢复、改名或立即删除文件。");
        if (m_trashedBytes > 0) {
            hint += L" ";
            hint += cloudRecycleSentence();
        }
        BackupsHint().Text(hstring(hint));
    }

    void CloudSavePage::BuildBackupListSection()
    {
        BackupsPanel().Children().Clear();
        RefreshBackupsButton().IsEnabled(ccgsl::cloud::configured()
                                         && ccgsl::cloud::isLoggedIn());
        RefreshBackupsHint();
        if (!ccgsl::cloud::configured() || !ccgsl::cloud::isLoggedIn()) {
            return; // 未配置 / 未登录:只显示提示句,不渲染任何缓存行
        }
        RefreshBackups();
    }

    void CloudSavePage::BuildBackupNowSection()
    {
        // P5:服务器改成**卡片**(每台一张),不再是"一串 CheckBox"。
        // 卡片内容含每台服务器自己的备份内容选择 ⇒ 必须先读文件系统与每服务器配置,
        // 那些事全在 RefreshServerCards() 的后台线程里做;这里只摆骨架。
        BuildServerCardList();
        RefreshServerCards();

        OptionsPanel().Children().Clear();

        OptionsLabel().Text(ccgsl::tr(
            L"保存为所选服务器的默认目录，自动备份也使用此设置。"));
        const auto weak = get_weak();
        // 注意捕获 this:lambda 体里要调成员访问器 OptionsPanel()(漏掉它是
        // 实测的 C3493「无法隐式捕获 this」+ C2352「调用非静态成员函数需要一个对象」)。
        const auto addOpt = [this, weak](const wchar_t* label, bool def) {
            CheckBox cb;
            cb.Content(box_value(ccgsl::tr(label)));
            cb.IsChecked(def);
            // 用泛型 lambda(不是 IInspectable/RoutedEventArgs 具名签名):
            // CheckBox.Checked 的 sender 是 CheckBox,泛型形参不给类型推导添麻烦。
            const auto refreshSummary = [weak](auto&&, auto&&) {
                if (const auto strong = weak.get()) {
                    try {
                        strong->RefreshFilterSummary();
                    } catch (...) {
                    }
                }
            };
            cb.Checked(refreshSummary);
            cb.Unchecked(refreshSummary);
            OptionsPanel().Children().Append(cb);
            return cb;
        };
        // 缺省值 = SPEC 第 11 节 BackupSelection 的契约值(不许改):
        // worlds/mods/plugins/config 开;libraries/versions/核心 jar/运行中数据 关。
        m_optWorlds = addOpt(L"存档(世界数据)", true);
        m_optMods = addOpt(L"模组(mods/)", true);
        m_optPlugins = addOpt(L"插件(plugins/)", true);
        m_optConfig = addOpt(L"服务器配置(config/)", true);
        m_optLibraries = addOpt(L"依赖库", false);
        m_optVersions = addOpt(L"版本文件", false);
        m_optCoreJar = addOpt(L"核心文件", false);
        m_optRunningData = addOpt(L"运行中的锁文件（可能不一致）", false);
        RefreshFilterSummary();
    }

    void CloudSavePage::RefreshServersButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("CloudSavePage", "RefreshServers", [this] {
            RefreshServerCards();
            SetStatusEx(ccgsl::trs(L"正在重新读取服务器列表…"),
                        ccgsl::cloud::StatusOrigin::BackgroundRefresh);
        });
    }

    void CloudSavePage::ApplyPresetButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("CloudSavePage", "ApplyPreset", [this] { ApplyPresetToSelected(); });
    }

    // ------------------------------------------------------------ 账号动作 ----

    bool CloudSavePage::FinishBrowserLogin(const std::shared_ptr<std::atomic<bool>>& attempt)
    {
        if (!attempt || m_loginAttempt != attempt) return false;
        m_loginAttempt.reset();
        m_busy.store(false);
        return true;
    }

    void CloudSavePage::DetachBrowserLogin()
    {
        const auto attempt = m_loginAttempt;
        if (!attempt) return;
        attempt->store(true);
        if (FinishBrowserLogin(attempt)) m_refreshLoginOnLoad = true;
    }

    // 浏览器登录(SPEC §17.1 的六步)。**全程在 worker 线程**上跑:
    //   browserLoginBegin() 会起回环监听 + ShellExecute(首次冷启动浏览器可能阻塞数秒),
    //   browserLoginWait() 会阻塞最长 180 秒 —— 两者都绝不能在 UI 线程上做。
    // 界面只做三件事:禁用/恢复按钮、把内核给的文案贴到状态行、F1 时给出可复制的手工 URL。
    //
    // ⚠ 登录流程本身(begin → wait → DPAPI 落盘 → 换官方 AI 凭据)已提成
    //   **一个函数**:ui/BrowserLoginFlow.h 的 runBrowserLoginFlow()。
    //   为什么:需求「登陆页面在ai开服页面也可以弹窗提示登陆,不用去云存档」要求 AI 开服页
    //   在原地用**同一套**登录;把序列留在本页内联,AI 开服页就只能再抄一份(两份必然
    //   漂移,且漏掉第 ④ 步就表现为"登录了但 AI 显示未开通")。这里换成调那个函数,
    //   本页的行为逐帧不变(时序、文案、按钮状态、日志都照旧):
    //     · onStarted        → 贴「已打开浏览器 / 打不开请手工访问 <URL>」;
    //     · onSignedIn       → 贴「登录成功,正在读取云端备份列表…」(在拉 AI 凭据**之前**,
    //                          与改动前的时序一致)+ 那一行既有的 logsave 日志;
    //     · 最终结果         → 只有失败/启动失败要收尾(成功路径已由 onSignedIn 收口)。
    void CloudSavePage::OnBrowserLogin()
    {
        ccgsl::ui::runUiAction("CloudSavePage", "BrowserLogin", [this] {
            auto attempt = std::make_shared<std::atomic<bool>>(false);
            const auto weak = get_weak();
            if (m_busy.exchange(true)) {
                SetStatus(ccgsl::trs(L"已有云存档任务在执行,请等它结束。"));
                return;
            }
            m_loginAttempt = attempt;
            const auto worker = [weak, attempt]() {
                ccgsl::ui::BrowserLoginFlowHooks hooks;
                hooks.onStarted = [weak, attempt](
                                      const ccgsl::cloud::BrowserLoginStart& started) {
                    // F1:浏览器打不开**不是**致命 —— 监听继续等(用户可以把 URL 手工粘到
                    // 别的浏览器/设备),180 秒上限不变。这里把"可复制的 URL"交给界面。
                    const bool opened = started.browserOpened;
                    const std::string manual = started.loginUrl;
                    ccgsl::AppBus::instance().dispatch([weak, attempt, opened, manual]() {
                        const auto strong = weak.get();
                        if (!strong || !strong->uiAlive() || strong->m_loginAttempt != attempt || attempt->load()) {
                            return;
                        }
                        try {
                            if (opened) {
                                strong->SetStatus(ccgsl::trs(
                                    L"已在浏览器中打开,请在那里完成登录。这里会自动等待(最多 180 秒)。"));
                                return;
                            }
                            strong->SetStatus(
                                ccgsl::trs(L"无法打开系统浏览器。请手动访问下面这个地址完成登录:"));
                            // 可选中复制:只读 TextBox(URL 含一次性 state,**不写日志**)。
                            winrt::Microsoft::UI::Xaml::Controls::TextBox box;
                            box.Text(ccgsl::utf8ToWide(manual));
                            box.IsReadOnly(true);
                            box.TextWrapping(TextWrapping::Wrap);
                            box.MinWidth(360);
                            strong->m_manualUrlBox = box;
                            strong->LoginPanel().Children().Append(box);
                        } catch (...) {
                        }
                    });
                };
                hooks.onSignedIn = [weak, attempt](bool isNewUser) {
                    ccgsl::AppBus::instance().dispatch([weak, attempt, isNewUser]() {
                        const auto strong = weak.get();
                        if (!strong || !strong->uiAlive() || !strong->FinishBrowserLogin(attempt)) {
                            return;
                        }
                        try {
                            ccgsl::CCGSLLogger::instance().info(
                                std::string("cloudsave: browser login ok new=")
                                + (isNewUser ? "1" : "0"));
                            strong->BuildLoginSection();
                            strong->BuildBackupListSection();
                            strong->RunBackupButton().IsEnabled(!strong->m_cards.empty() && !strong->m_cardScanInFlight);
                            strong->SetStatus(ccgsl::trs(L"登录成功,正在读取云端备份列表…"));
                        } catch (...) {
                        }
                    });
                };
                const ccgsl::ui::BrowserLoginFlowResult r =
                    ccgsl::ui::runBrowserLoginFlow(hooks, attempt.get());
                if (r.ok) {
                    // 成功路径的界面更新已经在 onSignedIn 里做过(那里跑在拉 AI 凭据之前,
                    // 与本页改动前的时序一致)⇒ 这里不再重复。AI 凭据是否拿到只影响
                    // AI 开服页,云存档登录成功这条路径**不**受它影响。
                    return;
                }
                const bool began = r.began;
                const std::string err = r.error;
                ccgsl::AppBus::instance().dispatch([weak, attempt, began, canceled = r.cancelled, err]() {
                    const auto strong = weak.get();
                    if (!strong || !strong->uiAlive() || !strong->FinishBrowserLogin(attempt)) {
                        return;
                    }
                    try {
                        strong->BuildLoginSection();
                        strong->RunBackupButton().IsEnabled(!strong->m_cards.empty() && !strong->m_cardScanInFlight);
                        if (canceled) {
                            strong->SetStatus(ccgsl::trs(L"已取消浏览器登录。"));
                            return;
                        }
                        // 启动失败(begin 就失败)与"等了一半没完成"是两种口径,
                        // 状态行文案保持改动前的那两句(逐字)。
                        strong->SetStatus(began
                                              ? ccgsl::trs(L"浏览器登录未完成: ")
                                                    + ccgsl::utf8ToWide(err)
                                              : ccgsl::trs(L"浏览器登录失败: ")
                                                    + ccgsl::utf8ToWide(err));
                    } catch (...) {
                    }
                });
            };
            try {
                if (m_loginButton) m_loginButton.IsEnabled(false);
                if (m_cancelLoginButton) m_cancelLoginButton.IsEnabled(true);
                SetStatus(ccgsl::trs(L"正在等待浏览器完成登录…"));
                ccgsl::AppBus::instance().runWorker(worker);
            } catch (...) {
                FinishBrowserLogin(attempt);
                try { BuildLoginSection(); } catch (...) {}
                throw;
            }
        });
    }

    // F9:用户主动取消。只置一个 atomic,内核在 250ms 内收尾(关监听 + 清零 verifier/state)。
    void CloudSavePage::OnCancelLogin()
    {
        ccgsl::ui::runUiAction("CloudSavePage", "CancelBrowserLogin", [this] {
            if (!m_loginAttempt) return;
            m_loginAttempt->store(true);
            SetStatus(ccgsl::trs(L"已取消浏览器登录。"));
            if (m_cancelLoginButton) {
                m_cancelLoginButton.IsEnabled(false);
            }
        });
    }

    // 说明:短信登录的两个界面入口在本窗口**整段删除**(SPEC §17.1「移除应用内
    // 短信能力」)。不是注释掉、也不保留空壳 —— 出厂二进制里不得存在任何"能触发
    // 短信发送"的路径。它们原来的位置由上面的 OnBrowserLogin / OnCancelLogin 取代。
    //
    // 同时删除的(都必须一起删:漏一处就编译不过 —— **构建失败本身就是判据**):
    //   · 五个成员(手机号框 / 验证码框 / 发码按钮 / 短信计时器 / 冷却秒数)
    //     在 ui/Pages/CloudSavePage.xaml.h;
    //   · 两个辅助方法(冷却 tick / 发码按钮文案)在本文件下方原位置;
    //   · 内核账号层里那两条 HTTP 接口函数与它们的 URL 路径字符串
    //     在 core/CCGSLAuthClient.{h,cpp}(见该文件的头注释)。
    // ⚠ 本注释刻意**不写**那两个函数名与路径原文:源码 grep 判据要求
    //   core/ 与 ui/ 里对它们**零命中**(连注释里也不留,免得下次有人按注释把符号找回来)。

    void CloudSavePage::OnLogout()
    {
        ccgsl::ui::runUiAction("CloudSavePage", "Logout", [this] {
            const std::string token = ccgsl::cloud::loadAccount().token;
            if (token.empty()) {
                BuildLoginSection();
                BuildBackupListSection();
                return;
            }
            if (m_busy.exchange(true)) {
                SetStatus(ccgsl::trs(L"已有云存档任务在执行,请等它结束。"));
                return;
            }
            SetStatus(ccgsl::trs(L"正在登出…"));
            const auto weak = get_weak();
            ccgsl::AppBus::instance().runWorker([weak, token]() {
                // logout() 内部**无条件**清本地密文凭据(见 CCGSLAuthClient.h:53-59)。
                const bool serverOk = ccgsl::cloud::logout(token);
                ccgsl::AppBus::instance().dispatch([weak, serverOk]() {
                    const auto strong = weak.get();
                    if (!strong || !strong->uiAlive()) {
                        return;
                    }
                    try {
                        strong->m_busy.store(false);
                        strong->BuildLoginSection();
                        strong->BuildBackupListSection();
                        strong->SetStatus(serverOk
                                              ? ccgsl::trs(L"已登出云存档账号。")
                                              : ccgsl::trs(L"已在本地登出(服务端未确认,本地凭据已删除)。"));
                    } catch (...) {
                    }
                });
            });
        });
    }

    void CloudSavePage::OnRefreshQuota()
    {
        const std::string token = ccgsl::cloud::loadAccount().token;
        if (token.empty()) {
            return;
        }
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, token]() {
            const ccgsl::cloud::QuotaInfo q = ccgsl::cloud::fetchMe(token);
            ccgsl::AppBus::instance().dispatch([weak, q, token]() {
                const auto strong = weak.get();
                if (!strong || !strong->uiAlive()) {
                    return;
                }
                try {
                    // 登录 / 登出之后回来的旧结果作废(只更新仍是同一账号的那一次)。
                    if (ccgsl::cloud::loadAccount().token != token) {
                        return;
                    }
                    if (!q.ok) {
                        if (strong->m_quotaText) {
                            strong->m_quotaText.Text(ccgsl::tr(L"读取云端用量失败: ") + hstring(ccgsl::utf8ToWide(q.error)));
                        }
                        return;
                    }
                    strong->ApplyQuota(q);
                    // 服务端给的掩码更权威:同步回本地(只改掩码,不动 token)。
                    ccgsl::cloud::AccountState st = ccgsl::cloud::loadAccount();
                    if (!q.phoneMasked.empty() && st.phoneMasked != q.phoneMasked) {
                        st.phoneMasked = q.phoneMasked;
                        ccgsl::cloud::saveAccount(st);
                    }
                } catch (...) {
                }
            });
        });
    }

    // 配额渲染的**单一实现**:账号区的进度条/文本 + 记录 trashedBytes(B3 的条件化
    // 文案要用它)。OnRefreshQuota 与删除后的刷新都走这里,避免两处口径漂移。
    void CloudSavePage::ApplyQuota(const ccgsl::cloud::QuotaInfo& q)
    {
        if (m_quotaBar) {
            m_quotaBar.Value(cloudPercent(q.usedBytes, q.quotaBytes));
        }
        // 回收站占用(SPEC §11 增量):拿不到或为 0 都不显示 —— 不写"空间已释放"
        // 之类的承诺。记录最新值供删除确认/结果文案判断(B3)。
        const long long trashed = cloudTrashedBytes(q);
        m_trashedBytes = trashed > 0 ? trashed : 0;
        if (m_quotaText) {
            std::wstring text = ccgsl::trs(L"已用 ") + cloudFmtBytes(q.usedBytes)
                                + L" / " + cloudFmtBytes(q.quotaBytes);
            text += ccgsl::trs(L",共 ") + std::to_wstring(q.backupCount)
                    + ccgsl::trs(L" 份备份");
            if (m_trashedBytes > 0) {
                text += ccgsl::trs(L";其中回收站占用 ") + cloudFmtBytes(m_trashedBytes);
            }
            m_quotaText.Text(hstring(text));
        }
        // F-4:配额(含 trashedBytes)刚更新 ⇒ 列表提示句跟着重渲染一次,首屏那半句不再缺失。
        RefreshBackupsHint();
    }

    // P2:「继续上传」——**阻塞式**内核入口必须跑在后台 worker 上(runCloudTask 已经是
    // 那套:worker + 进度转发 + 取消 + 存活闸门),不要在这里新造线程模型,也绝不在 UI
    // 线程上直接调 resumeBackupUpload。
    void CloudSavePage::ResumeBackupUpload(const std::string& id)
    {
        if (!ccgsl::cloud::configured() || !ccgsl::cloud::isLoggedIn()) {
            SetStatus(ccgsl::trs(L"请先登录云存档账号,再继续上传。"));
            return;
        }
        runCloudTask(
            ccgsl::trs(L"正在继续上传…"), true,
            [id](std::string& err, const ccgsl::cloud::CloudProgress& progress,
                 const std::atomic<bool>* cancel) {
                const ccgsl::cloud::CloudResumeResult r =
                    ccgsl::cloud::resumeBackupUpload(id, progress, cancel);
                err = r.error; // 该入口把错误放在结构体里(没有 error 出参)
                return r.ok;
            },
            [this, id](bool ok, const std::string& err) {
                if (ok) {
                    SetStatus(ccgsl::trs(L"继续上传完成。"));
                    // 列表(状态/卷数):这是**自动**跟进的刷新 ⇒ 走 BackgroundRefresh,
                    // 它盖不动粘着的安全拒绝消息(见 SetStatusEx)。
                    RefreshBackups(ccgsl::cloud::StatusOrigin::BackgroundRefresh);
                    OnRefreshQuota();  // 配额(续传后 usedBytes 会变)
                    return;
                }
                if (cloudResumeImpossible(err)) {
                    // 裁决 §7-M3:本地没有分卷清单 ⇒ **不假装续传**:该行从此只给
                    // 「放弃并删除」,并给一句人话解释(不是把服务端错误原文甩给用户)。
                    m_resumeUnavailable.insert(id);
                    SetStatus(ccgsl::trs(L"无法续传: ") + ccgsl::utf8ToWide(err));
                    ShowMessage(ccgsl::trs(L"无法续传"), cloudResumeUnavailableText());
                    RenderBackups();
                    return;
                }
                // 其它失败(网络/服务端 5xx/404 …)保留「继续上传」,允许重试。
                SetStatus(ccgsl::trs(L"继续上传失败: ") + ccgsl::utf8ToWide(err));
                ShowMessage(ccgsl::trs(L"继续上传失败"), ccgsl::utf8ToWide(err));
                RenderBackups();
            });
    }

    // 删除/放弃的**结果文案**(B3,裁决 M1/M2 的链条)。
    void CloudSavePage::ShowDeleteResult(bool abandoned, const ccgsl::cloud::CloudDeleteReceipt& receipt)
    {
        const auto state = receipt.remoteDelete;
        const bool recycled = receipt.note.find("回收站") != std::string::npos;
        const std::wstring title = state == "done" ? (recycled ? ccgsl::trs(L"已移入回收站") : ccgsl::trs(L"文件已删除"))
            : state == "pending" ? ccgsl::trs(L"正在删除") : ccgsl::trs(L"备份已移除");
        const std::wstring note = ccgsl::utf8ToWide(receipt.note);
        const std::string token = ccgsl::cloud::loadAccount().token;
        if (token.empty()) {
            ShowMessage(title, cloudDeleteResultBody(note, m_trashedBytes, abandoned, state));
            return;
        }
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, token, abandoned, title, note, state]() {
            const auto quota = ccgsl::cloud::fetchMe(token);
            ccgsl::AppBus::instance().dispatch([weak, quota, abandoned, title, note, state, token]() {
                if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                    if (ccgsl::cloud::loadAccount().token != token) return;
                    if (quota.ok) strong->ApplyQuota(quota);
                    strong->ShowMessage(title, cloudDeleteResultBody(note, strong->m_trashedBytes,
                                                                     abandoned, state));
                }
            });
        });
    }

    // 短信登录的两个辅助入口(冷却倒计时 / 发码按钮文案)已整段删除 ——
    // 1 秒 tick 只在"验证码冷却"这个已删除的语义下才有意义。
    // 浏览器登录的等待**没有**倒计时 UI(SPEC §1.8 明令:不许把 180 秒做成进度承诺)。

    // ------------------------------------------------------- 备份列表 / 上传 ----

    void CloudSavePage::RefreshBackupsButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // 用户点的「刷新列表」也只产生**信息性**状态行 ⇒ BackgroundRefresh:
        // 它同样不许盖掉粘着的安全拒绝消息(那条消息是"为什么什么都没上传"的唯一解释)。
        ccgsl::ui::runUiAction("CloudSavePage", "RefreshBackups", [this] {
            RefreshBackups(ccgsl::cloud::StatusOrigin::BackgroundRefresh);
        });
    }

    void CloudSavePage::RefreshBackups(ccgsl::cloud::StatusOrigin origin)
    {
        if (!ccgsl::cloud::configured() || !ccgsl::cloud::isLoggedIn()) {
            RenderBackups();
            return;
        }
        BackupsPanel().Children().Clear();
        TextBlock loading;
        loading.Text(ccgsl::tr(L"正在读取云端备份列表…"));
        loading.Opacity(0.7);
        BackupsPanel().Children().Append(loading);
        RefreshBackupsButton().IsEnabled(false);
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, origin]() {
            std::string err;
            bool ok = false;
            try {
                ok = ccgsl::cloud::CloudBackupStore::instance().refreshFromServer(err);
            } catch (const winrt::hresult_error& e) {
                err = winrt::to_string(e.message());
            } catch (const std::exception& e) {
                err = e.what();
            } catch (...) {
                err = "unknown";
            }
            ccgsl::AppBus::instance().dispatch([weak, ok, err, origin]() {
                const auto strong = weak.get();
                if (!strong || !strong->uiAlive()) {
                    return;
                }
                try {
                    strong->RefreshBackupsButton().IsEnabled(true);
                    if (!ok) {
                        // 读失败是"用户这次动作的直接结果"(也可能是他点了刷新)
                        // ⇒ 按 UserAction 走:失败消息不许被任何东西挡住。
                        strong->SetStatus(ccgsl::trs(L"读取云端备份列表失败: ")
                                          + ccgsl::utf8ToWide(err));
                    } else {
                        // 信息性的一行 ⇒ 走闸门(T2:被凭据闸门拦下的消息不会被它冲掉)。
                        strong->SetStatusEx(ccgsl::trs(L"云端备份列表已更新。"), origin);
                    }
                    strong->RenderBackups();
                } catch (...) {
                }
            });
        });
    }

    void CloudSavePage::RenderBackups()
    {
        BackupsPanel().Children().Clear();
        std::vector<ccgsl::cloud::CloudBackupRecord> records;
        try {
            records = ccgsl::cloud::CloudBackupStore::instance().list();
        } catch (...) {
            records.clear();
        }
        if (records.empty()) {
            TextBlock empty;
            empty.Text(ccgsl::tr(L"云端还没有备份:在下面勾选服务器,再点「立即上传」。"));
            empty.Opacity(0.7);
            empty.TextWrapping(TextWrapping::Wrap);
            BackupsPanel().Children().Append(empty);
            return;
        }
        for (const auto& rec : records) {
            AppendBackupRow(rec);
        }
    }

    void CloudSavePage::RunBackupButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("CloudSavePage", "RunBackup", [this] { StartBackupAll(); });
    }

    void CloudSavePage::StartBackupAll()
    {
        ApplyPendingUploadTarget();
        if (!ccgsl::ui::pendingCloudUploadTarget().empty()) {
            SetStatus(ccgsl::trs(L"正在读取目标服务器，请稍候。"));
            return;
        }
        if (!ccgsl::cloud::isLoggedIn()) {
            SetStatus(ccgsl::trs(L"请先登录。"));
            return;
        }
        if (m_busy.load() || m_uploadChoosing) {
            SetStatus(ccgsl::trs(L"请先完成当前任务。"));
            return;
        }
        const auto servers = SelectedServers();
        if (servers.empty()) {
            SetStatus(ccgsl::trs(L"请选择要上传的服务器。"));
            return;
        }
        m_uploadChoosing = true;
        ShowBackupPreflight(servers);
    }

    void CloudSavePage::StartBackupNow(std::vector<UploadSelectionSnapshot> snapshots)
    {
        m_uploadChoosing = false;
        if (snapshots.empty()) {
            return;
        }
        if (m_busy.exchange(true)) {
            SetStatus(ccgsl::trs(L"请先完成当前任务。"));
            return;
        }
        SetStatus(ccgsl::trs(L"开始备份…"));
        ShowProgress(true, true);
        auto cancelSource = std::make_shared<std::atomic<bool>>(false);
        m_cancelSource = cancelSource;
        const ccgsl::cloud::CloudProgress progress = MakeProgressForwarder();
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, snapshots, cancelSource, progress]() {
            int okCount = 0;
            std::string lastError;
            bool canceled = false;
            for (const auto& snapshot : snapshots) {
                if (cancelSource->load()) {
                    canceled = true;
                    break;
                }
                // 用户确认时的每服快照;不再重读旧配置覆盖本次模式。
                const std::string& server = snapshot.server;
                const auto& sel = snapshot.selection;
                // 任务中心:与「备份服务器」同一个 kind,进度/取消都看得到。
                const std::string taskId = ccgsl::AppTasks::instance().beginTask(
                    "backup", ccgsl::wideToUtf8(ccgsl::trs(L"云备份 ")) + server, server);
                ccgsl::AppTasks::instance().setTaskCancel(taskId, [cancelSource]() {
                    cancelSource->store(true);
                });
                std::string err;
                bool ok = false;
                try {
                    ok = ccgsl::cloud::runBackup(server, cloudAutoDisplayName(server, sel.cloudUploadMode), sel, progress,
                                                 err, cancelSource.get());
                } catch (const winrt::hresult_error& e) {
                    err = winrt::to_string(e.message());
                } catch (const std::exception& e) {
                    err = e.what();
                } catch (...) {
                    err = "unknown";
                }
                ccgsl::AppTasks::instance().endTask(taskId);
                if (ok) {
                    ++okCount;
                } else {
                    lastError = server + ": " + err;
                }
                if (cancelSource->load()) {
                    canceled = true;
                    break;
                }
            }
            const size_t total = snapshots.size();
            ccgsl::AppBus::instance().dispatch([weak, okCount, lastError, canceled, total]() {
                const auto strong = weak.get();
                if (!strong || !strong->uiAlive()) {
                    return;
                }
                try {
                    strong->m_busy.store(false);
                    strong->m_cancelSource.reset();
                    strong->ShowProgress(false, false);
                    std::wstring msg = ccgsl::trs(L"云备份结束:成功 ") + std::to_wstring(okCount)
                                       + L" / " + std::to_wstring(total);
                    if (canceled) {
                        msg += ccgsl::trs(L"(已取消,未处理的服务器没有上传)");
                    }
                    if (!lastError.empty()) {
                        msg += ccgsl::trs(L";最近一次失败: ") + ccgsl::utf8ToWide(lastError);
                    }
                    strong->SetStatus(msg);
                    if (!lastError.empty()) strong->ShowMessage(ccgsl::trs(L"上传未完成"), msg);
                    // 自动跟进的列表刷新 ⇒ BackgroundRefresh:它**盖不掉**上面那句
                    // 安全拒绝(真机实测:这里原来会把 credential_blocked 的原文在
                    // 67~75 ms 内冲掉,用户根本读不到)。
                    strong->RefreshBackups(ccgsl::cloud::StatusOrigin::BackgroundRefresh);
                } catch (...) {
                }
            });
        });
    }

    void CloudSavePage::CancelBackupButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        try {
            if (m_cancelSource) {
                m_cancelSource->store(true);
                SetStatus(ccgsl::trs(L"正在取消:当前分片结束后停止。"));
            }
            CancelBackupButton().IsEnabled(false);
        } catch (...) {
        }
    }

    std::vector<std::string> CloudSavePage::SelectedServers() const
    {
        std::vector<std::string> out;
        // P5:勾选状态与名字同处一个 VM(m_cards)⇒ 不可能错位(旧实现是两个并行数组)。
        for (const ServerCardVM& vm : m_cards) {
            if (!vm.box) {
                continue;
            }
            bool checked = false;
            try {
                checked = winrt::unbox_value_or<bool>(vm.box.IsChecked(), false);
            } catch (...) {
                checked = false;
            }
            if (checked) {
                out.push_back(vm.name);
            }
        }
        return out;
    }

    ccgsl::cloud::BackupSelection CloudSavePage::CurrentSelection() const
    {
        ccgsl::cloud::BackupSelection sel;
        // 缺省值由 BackupSelection 自己给(SPEC 第 11 节契约值):控件不存在时
        // 就保持契约缺省,不在这里重复写一遍默认表。
        const auto on = [](const CheckBox& cb, bool def) {
            if (!cb) {
                return def;
            }
            try {
                return winrt::unbox_value_or<bool>(cb.IsChecked(), def);
            } catch (...) {
                return def;
            }
        };
        sel.includeWorlds = on(m_optWorlds, sel.includeWorlds);
        sel.includeMods = on(m_optMods, sel.includeMods);
        sel.includePlugins = on(m_optPlugins, sel.includePlugins);
        sel.includeConfig = on(m_optConfig, sel.includeConfig);
        sel.includeLibraries = on(m_optLibraries, sel.includeLibraries);
        sel.includeVersions = on(m_optVersions, sel.includeVersions);
        sel.includeCoreJar = on(m_optCoreJar, sel.includeCoreJar);
        sel.includeRunningData = on(m_optRunningData, sel.includeRunningData);
        return sel;
    }

    std::vector<std::string> CloudSavePage::LocalServerNames() const
    {
        std::vector<std::string> names;
        try {
            for (const auto& v : ccgsl::CCGSLServerManager::instance().serverList()) {
                if (!v.is_object()) {
                    continue;
                }
                const std::string name = ccgsl::jget(v, "name", std::string());
                if (!name.empty()) {
                    names.push_back(name);
                }
            }
        } catch (...) {
        }
        return names;
    }

    // ------------------------------------------------- 通用后台任务 / 进度 ----

    void CloudSavePage::runCloudTask(const std::wstring& startText, bool withCancel,
                                     const CloudOp& op,
                                     const std::function<void(bool, const std::string&)>& done)
    {
        if (m_busy.exchange(true)) {
            SetStatus(ccgsl::trs(L"已有云存档任务在执行,请等它结束。"));
            return;
        }
        SetStatus(startText);
        ShowProgress(true, withCancel);
        auto cancelSource = std::make_shared<std::atomic<bool>>(false);
        m_cancelSource = cancelSource;
        const ccgsl::cloud::CloudProgress progress = MakeProgressForwarder();
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, op, done, progress, cancelSource, withCancel]() {
            std::string err;
            bool ok = false;
            try {
                ok = op(err, progress, withCancel ? cancelSource.get() : nullptr);
            } catch (const winrt::hresult_error& e) {
                err = winrt::to_string(e.message());
            } catch (const std::exception& e) {
                err = e.what();
            } catch (...) {
                err = "unknown";
            }
            ccgsl::AppBus::instance().dispatch([weak, done, ok, err]() {
                const auto strong = weak.get();
                if (!strong || !strong->uiAlive()) {
                    return;
                }
                try {
                    strong->m_busy.store(false);
                    strong->m_cancelSource.reset();
                    strong->ShowProgress(false, false);
                    // done 只在这里被调用(存活闸门之后),因此它可以安全地
                    // 捕获页面 this。
                    if (done) {
                        done(ok, err);
                    }
                } catch (...) {
                }
            });
        });
    }

    ccgsl::cloud::CloudProgress CloudSavePage::MakeProgressForwarder()
    {
        // 进度节流:内核按字节回调,同一个 (phase, percent) 只派发一次 ——
        // 否则一个 10 GiB 的包会给 UI 队列灌几万条派发(见 AppBus::dispatchSaturated)。
        const auto weak = get_weak();
        const auto lastPhase = std::make_shared<std::string>();
        const auto lastPercent = std::make_shared<int>(-2);
        return [weak, lastPhase, lastPercent](const std::string& phase, int percent,
                                             const std::string& detail) {
            if (phase == *lastPhase && percent == *lastPercent) {
                return;
            }
            *lastPhase = phase;
            *lastPercent = percent;
            ccgsl::AppBus::instance().dispatch([weak, phase, percent, detail]() {
                const auto strong = weak.get();
                if (!strong || !strong->uiAlive()) {
                    return;
                }
                try {
                    strong->RenderProgress(phase, percent, detail);
                } catch (...) {
                }
            });
        };
    }

    void CloudSavePage::ShowProgress(bool visible, bool withCancel)
    {
        ProgressPanel().Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
        if (visible) {
            BackupProgressBar().Value(0);
            BackupProgressText().Text(ccgsl::tr(L"正在准备…"));
            ToolTipService::SetToolTip(BackupProgressText(), box_value(ccgsl::tr(L"正在准备…")));
        }
        CancelBackupButton().Visibility(withCancel ? Visibility::Visible : Visibility::Collapsed);
        CancelBackupButton().IsEnabled(withCancel);
    }

    void CloudSavePage::RenderProgress(const std::string& phase, int percent,
                                       const std::string& detail)
    {
        const double v = percent < 0 ? 0.0 : (percent > 100 ? 100.0 : double(percent));
        BackupProgressBar().Value(v);
        const hstring line(cloudProgressLine(phase, percent, detail));
        BackupProgressText().Text(line);
        ToolTipService::SetToolTip(BackupProgressText(), box_value(line));
    }

    void CloudSavePage::SetStatus(const std::wstring& text)
    {
        // 既有调用点(进度、提示、错误)一律按"用户动作的结果"处理:它们最相关,
        // 允许盖掉粘着的安全拒绝消息(否则界面会永久钉着一句话)。
        SetStatusEx(text, ccgsl::cloud::StatusOrigin::UserAction);
    }

    void CloudSavePage::SetStatusEx(const std::wstring& text, ccgsl::cloud::StatusOrigin origin)
    {
        // ★ 安全拒绝消息的**持久化闸门**(真机 run10-341:凭据闸门那句原文只活了
        //   67~75 ms,就被一次无关的列表刷新盖掉了 —— 用户根本没机会读到)。
        //   判定与规则**只有一份**(core/CCGSLBackupMsg.h 的 applyStatusUpdate)。
        const std::string utf8 = ccgsl::wideToUtf8(text);
        ccgsl::cloud::applyStatusUpdate(m_statusGate, utf8, origin);
        // 显示的是**闸门里的那一句**,不是这次的入参:被忽略的刷新不许把界面改掉。
        StatusText().Text(hstring(ccgsl::utf8ToWide(m_statusGate.text)));
    }

    void CloudSavePage::RefreshFilterSummary()
    {
        FilterSummaryText().Text(ccgsl::tr(L"备份会跳过日志和缓存，并隐藏敏感配置。"));
    }

    void CloudSavePage::ShowMessage(const std::wstring& title, const std::wstring& body)
    {
        if (uiAlive() && XamlRoot()) {
            showCloudInfoDialog(XamlRoot(), title, body);
            return;
        }
        // 页面已撕:走全局弹窗出口,不静默丢结果。
        ccgsl::AppBus::instance().showGlobalDialog(title, body);
    }
}
