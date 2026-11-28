#pragma once

#include "ServerCommandPage.g.h"
#include "ui/ServerDetailContext.h"

// 控制台诊断日志闸门(每页一份)—— F-532 单一来源,见该头注释。
#include "ConsoleLineSplit.h"

#include <cstdint>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct ServerCommandPage : ServerCommandPageT<ServerCommandPage>
    {
        ServerCommandPage();
        explicit ServerCommandPage(ccgsl::ui::ServerDetailContextPtr owner);
        ~ServerCommandPage();

        void SendButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CommandInput_KeyDown(winrt::Windows::Foundation::IInspectable const& sender,
                                  winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);
        void DifficultyBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                            winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void GamemodeButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                  winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void WhitelistButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void OpButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                            winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void KickButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BanButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                             winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SaveButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void StopButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void KillButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ErrorAnalyzeButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ColorModeToggle_Changed(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        ccgsl::ui::ServerDetailContextPtr m_owner;
        ccgsl::ui::ServerDetailSnapshot ownerSnapshot() const {
            return m_owner ? m_owner->snapshot() : ccgsl::ui::ServerDetailSnapshot{};
        }
        void Send();
        void SendCommand(const std::wstring& cmd);
        void QueueAppend(const std::wstring& text);
        void FlushPending();
        void AppendText(const std::wstring& text);
        void AppendColoredLine(const std::wstring& line);
        void ScrollToEnd();
        bool EnsureRunning();
        void ShowNotRunningDialog();

        uint64_t m_outputToken = 0;
        uint64_t m_errorToken = 0;
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_flushTimer{ nullptr };
        std::wstring m_flushPending;
        std::wstring m_buffer;
        // 当前未成行的那一行(带光标:'\r' 覆盖语义要跨 flush 保持)。
        // 原来是裸 std::wstring m_pendingLine —— 它按 '\n' 切行、把裸 '\r'
        // 留在行内容里,于是 ConPTY 回显指令的"首字符 + '\r' + 整行重绘"
        // 被渲染成 `ssay hi`(生产反馈)。规则本身在 ui/Pages/ConsoleLineSplit.h。
        ccgsl::ui::ConsoleLineAssembler m_lineAsm;
        std::vector<std::wstring> m_history;
        int m_historyPos = -1;
        bool m_suppressDifficulty = false;
        bool m_colorMode = true; // #3 终端显示风格:true=CCGSL 着色翻译,false=原始文本
        // F-532:诊断日志闸门**每页一份**(原来是 AppendColoredLine 里的函数级
        // static —— 进程级共享,任何一页打满 200 行就会让其余页静默不再记录)。
        ccgsl::ui::ConsoleLogGate m_logGate;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ServerCommandPage : ServerCommandPageT<ServerCommandPage, implementation::ServerCommandPage>
    {
    };
}
