#pragma once

#include "ServerSettingsPage.g.h"
#include "ui/ServerDetailContext.h"

#include "nlohmann/json.hpp"

#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct ServerSettingsPage : ServerSettingsPageT<ServerSettingsPage>
    {
        ServerSettingsPage();
        explicit ServerSettingsPage(ccgsl::ui::ServerDetailContextPtr owner);

        void RefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void JavaRefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PickCoreButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                  winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SaveButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // 内存单位切换:调整 Min/Max 的下限与步进,并把已填数值换算过去。
        void MemoryUnitBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                            winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);

    public:
        // UI-thread fill helper used by the background detector via weak ref.
        void ApplyJavaResults(const std::string& jsonText);

    private:
        ccgsl::ui::ServerDetailContextPtr m_owner;
        ccgsl::ui::ServerDetailSnapshot ownerSnapshot() const {
            return m_owner ? m_owner->snapshot() : ccgsl::ui::ServerDetailSnapshot{};
        }
        void LoadConfig();
        // 内存输入框的下限/步进跟随单位(见 ServerSettingsPage.xaml.cpp 实现说明)。
        void ApplyMemoryUnitLimits();
        // 读取"单位"下拉的当前值(未选中按 M 处理)。
        std::string currentMemUnit();
        void RefreshJavaList();
        void Save();
        void UpdateSteamVisibility();
        void BuildEggConfigPanel();
        // BuildEggConfigPanel 分解出的单行助手。
        winrt::Microsoft::UI::Xaml::Controls::StackPanel makeEggVarRow(
            const nlohmann::json& v, const std::string& env, const nlohmann::json& varValues);

        std::vector<std::string> m_javaPaths;
        std::vector<std::string> m_eggVarEnv;
        std::vector<winrt::Microsoft::UI::Xaml::Controls::TextBox> m_eggVarEditors;
        nlohmann::json m_eggGame = nlohmann::json::object();
        std::string m_newCorePath;
        // LoadConfig 里会程序化设置单位下拉,那不表示用户切换了单位:
        // 期间抑制换算,否则刚读出来的内存值会被再换算一次。
        bool m_loadingConfig = false;
        // 上一次生效的单位(仅用于判断"用户到底换没换")。
        std::string m_memUnitShown = "M";
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ServerSettingsPage : ServerSettingsPageT<ServerSettingsPage, implementation::ServerSettingsPage>
    {
    };
}
