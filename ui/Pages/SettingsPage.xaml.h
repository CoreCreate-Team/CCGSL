#pragma once

#include "SettingsPage.g.h"

#include <string>

namespace winrt::CCGSL::implementation
{
    struct SettingsPage : SettingsPageT<SettingsPage>
    {
        SettingsPage();
        ~SettingsPage();

    private:
        // F-600:设置页卡片构建上下文。
        // 改前 `StackPanel& root` + `const std::function<void(const std::wstring&)>& addHeader`
        // 这一对值成对穿过 10 个 buildXxxCard 签名与 10 个调用点,每个实现体开头/结尾
        // 还要各重抄一遍同一段仪式(addHeader → makeCard → cardRows … → root.Append)。
        // 现在只传一个 host;外壳(标题层级/内边距/可折叠)想改只动这里的 begin/commit。
        // 方法定义在 SettingsPage.xaml.cpp —— 卡片外壳用的 makeCard/cardRows 是
        // 页面级匿名命名空间 helper,只在该 TU 内可见。
        struct CardHost {
            winrt::Microsoft::UI::Xaml::Controls::StackPanel root{ nullptr };
            SettingsPage* page{ nullptr }; // makeCard(receiver) 的 receiver(样式开关)
            winrt::Microsoft::UI::Xaml::Controls::Border card{ nullptr }; // 正在构建的卡片
            // 写一节标题 + 开一张卡片,返回行容器(调用方照旧逐行 append)。
            winrt::Microsoft::UI::Xaml::Controls::StackPanel begin(const wchar_t* title);
            // 把当前卡片挂到 root。**必须在填完行之后调用**:卡片进入视觉树的顺序
            // 有语义(阴影是 Loaded 一次性回调,见 ui/CardUtilsStyle.h)。
            void commit();
        };

        void BuildSettings();
        void buildServerSettingsCard(CardHost& host);
        void buildModpackConverterCard(CardHost& host);
        void buildNewServerSettingsCard(CardHost& host);
        void buildDownloadSettingsCard(CardHost& host);
        void buildConsoleSettingsCard(CardHost& host);
        void buildSteamSettingsCard(CardHost& host);
        void buildMcpCard(CardHost& host);
        void buildAiDirectCard(CardHost& host);
        void buildProgramSettingsCard(CardHost& host);
        void buildAboutCard(CardHost& host);
        void ConfigureAutoStartServers();
        void ShowSystemReport();
        // 下载并应用更新(进度对话框 → 更新脚本 → 退出重启)。
        void StartUpdate(const std::string& version, const std::string& url);

        winrt::Microsoft::UI::Xaml::Controls::TextBox m_aiBaseUrl;
        winrt::Microsoft::UI::Xaml::Controls::TextBox m_aiModel;
        winrt::Microsoft::UI::Xaml::Controls::PasswordBox m_aiApiKey;
        winrt::Microsoft::UI::Xaml::Controls::TextBlock m_aiStatus;
        // 更新区(关于卡片内联进度,无弹窗)。
        winrt::Microsoft::UI::Xaml::Controls::TextBlock m_updateStatus{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ProgressBar m_updateBar{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button m_checkUpdateBtn{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button m_updateNowBtn{ nullptr };
        winrt::event_token m_updateNowClickToken{};
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct SettingsPage : SettingsPageT<SettingsPage, implementation::SettingsPage>
    {
    };
}
