#pragma once

#include "AiServerPage.g.h"

#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "core/CCGSLAiAccount.h" // aiLoginNeedOf(四态判定的唯一实现)/ AiAccount / 匿名公共池文案
#include "core/CCGSLAiSession.h"
#include "ui/MdRenderer.h"   // ccgsl::ui::BubbleKind(F-395 气泡状态):文件作用域包含

namespace winrt::CCGSL::implementation
{
    struct AiServerPage : AiServerPageT<AiServerPage>
    {
        AiServerPage();
        ~AiServerPage();

        void Send_Click(winrt::Windows::Foundation::IInspectable const& sender,
                        winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void Clear_Click(winrt::Windows::Foundation::IInspectable const& sender,
                         winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void InputBox_KeyDown(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);
        void PlanAccept_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PlanReject_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // 需求「登陆页面在ai开服页面也可以弹窗提示登陆,不用去云存档(且一次登陆,云存档/ai公用)」:
        // 顶部登录条的按钮。未登录 ⇒ 弹「登录 CCGSL 通行证」窗(主按钮起**同一个**浏览器
        // 登录流程,见 ui/BrowserLoginFlow.h);已登录但凭据没取到 ⇒ 只重拉凭据(**不**再登录)。
        void AiLoginButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        // 官方 AI 通道"要不要引导"的**四种**状态。**必须分得开**,而且**登录不再是门槛**
        // (需求:用户可以不登陆ccgsl通行证即可享受ai;登陆后即可不受限制)。
        // 判据**只有一份实现** = core/CCGSLAiAccount.h 的纯函数 aiLoginNeedOf
        // (本页只把它包成成员名;口径与边界写在那个函数的头注释里),
        // 于是四态判定可以在 macOS 上单编单跑(scripts/pure_logic_ai_login_state_test.cpp
        // 覆盖全部 16 种组合)。
        //   · Anonymous        公共池凭据在用 ⇒ **工作状态**:不弹窗、不拦发送,
        //                      顶部只给"升级为账号额度"的**可选**入口;
        //   · CredentialMissing 已登录但账号凭据没取到 ⇒ 「重试获取」;
        //   · Upgrade          未登录且连公共池凭据都没有 ⇒ 登录入口(= 升级路径);
        //   · None             自有服务商,或账号凭据已就绪。
        //   额度用尽(账号的 / 公共池的)是**另外**两个独立状态,判据
        //   ai::aiCredentialBlocksNewChat() + 文案 aiQuotaTerminalTextFor()。
        using LoginNeed = ccgsl::ai::AiLoginNeed;
        LoginNeed loginNeed() const;
        // 顶部登录条(状态句 + 按钮)的**唯一渲染点**:与额度条同一次刷新
        // (ApplyAiQuota:首屏 / 后台刷新回来 / 登录成功 / 页面重新进入)驱动。
        void ApplyAiLoginAffordance();
        void ShowAiLoginDialog();             // 「需要登录 CCGSL 通行证」弹窗(主按钮 = 登录 / 注册)
        void ShowAiCredentialMissingDialog(); // 「凭据还没就绪」弹窗(主按钮 = 重试获取)
        void StartAiBrowserLogin();           // 起**同一份**浏览器登录流程(不另写实现)
        void RetryAiCredentialFetch();        // 只重拉 AI 凭据(已登录,不该再弹登录)
        void ShowAiManualLoginUrlDialog(const std::string& manualUrl); // 浏览器打不开时的手工入口
        void sendCurrent();
        void onSessionChanged(int what);   // 会话事件(在 UI 线程执行)
        void renderAll();                  // 从会话快照全量重渲染
        void renderAllInner();             // 实际渲染(由 renderAll 兜底保护)
        void ensureStreamBubble();         // busy 时创建/更新流式气泡
        void removeStreamBubble();
        void toggleStreamThink(const Microsoft::UI::Xaml::Controls::TextBlock& thinkText,
                               const Microsoft::UI::Xaml::Controls::Button& thinkBtn);
        void showPlanCard(const std::string& planJson);
        void showOpCard(const std::string& opJson);
        void executePlan();
        void executeOp();
        // kind 取代 (user, error) 两个 bool:F-395。
        void appendBubble(const std::string& text, ccgsl::ui::BubbleKind kind,
                          const std::string& processText = std::string());
        void setBusy(bool busy, const std::wstring& text);
        void updateToolStatus();          // 输入栏转圈旁「调用 XXX 工具中」提示
        // 官方 AI 服务请求失败提示弹窗(带「前往设置」跳转;额度用尽时另有一套文案)。
        void showAiFailureDialog(const std::string& err);
        // 顶部「官方 AI 服务剩余试用额度」进度条:**取值与渲染的唯一实现**
        // (照 CloudSavePage::ApplyQuota():首屏与刷新都走这里,避免两处口径漂移)。
        // 只画条、不显示任何数字(用户拍板)。
        void ApplyAiQuota();
        // 后台刷新一次凭据(已登录通行证才会真的发请求),回来后回 UI 线程重渲染。
        // 未登录时不发任何字节,只把界面切到"请登录通行证"的形态。
        void RefreshAiQuotaAsync();
        Microsoft::UI::Xaml::UIElement makeThinkFoldContent(bool expanded, size_t len);
        void scrollToBottom();
        // 全局任务状态(后台执行进度/结果跨页面保留)。
        void applyAiTaskState();

        uint64_t m_sessionToken = 0; // 会话监听 token
        uint64_t m_aiTaskToken = 0;
        // 流式输出气泡(视图态)。
        Microsoft::UI::Xaml::Controls::Border m_streamBubble{ nullptr };
        Microsoft::UI::Xaml::Controls::TextBlock m_streamText{ nullptr };
        // 深度思考折叠区:默认折叠,点击展开查看思考过程。
        Microsoft::UI::Xaml::Controls::TextBlock m_streamThinkText{ nullptr };
        Microsoft::UI::Xaml::Controls::Button m_streamThinkButton{ nullptr };
        bool m_streamThinkVisible = false;
        bool m_aiFailDialogOpen = false; // 官方服务器失败提示弹窗去重
        // 登录 / 重试弹窗去重(同一时刻只弹一个;关闭与主按钮点击都会清掉)。
        bool m_aiLoginDialogOpen = false;
        // 登录流程 / 凭据重拉正在跑:同一个按钮变成「取消登录」,状态句换成"正在等待…"。
        bool m_aiLoginBusy = false;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct AiServerPage : AiServerPageT<AiServerPage, implementation::AiServerPage>
    {
    };
}
