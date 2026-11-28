#pragma once

#include "JavaPage.g.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace ccgsl::java_install { class Operation; }

namespace winrt::CCGSL::implementation
{
    struct JavaPage : JavaPageT<JavaPage>
    {
        JavaPage();
        ~JavaPage();

        // 界面是否还可用:本页发起的图标解码是异步的(SetSourceAsync 经
        // AppBus 回到 UI 线程),回来时页面可能已被导航切走 —— 那时让 XAML
        // 处理这张 BitmapImage 会抛 E_UNEXPECTED 并 fail-fast(0xC000027B,
        // 无弹窗无报告)。口径与 DownloadPage::uiAlive 一致(仅 UI 线程)。
        bool uiAlive() const
        {
            return !m_disposed.load() && IsLoaded();
        }
        std::atomic<bool> m_disposed{ false };

        void SourceBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void OracleButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void OpenlistButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                  winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        void StartDownload(const std::string& url, const std::string& fileName,
                           const std::string& version, long long knownSize = -1);
        void StartInstall(const std::string& version);
        bool BeginInstall();
        void EndInstall(const std::shared_ptr<ccgsl::java_install::Operation>& operation);
        void BuildCards();
        void LoadOpenlistCards();
        void ResolveOpenlistAndInstall(const std::string& dirName);
        void PickOpenlistFile(const std::string& platPath, const std::string& dirName);
        // Java 版本卡片规格。
        struct JavaCardSpec {
            winrt::Microsoft::UI::Xaml::Controls::GridView grid{ nullptr };
            winrt::hstring title;
            winrt::hstring desc;
            winrt::hstring buttonName;
            std::function<void()> onInstall;
        };
        void AppendJavaCard(const JavaCardSpec& spec);
        void ShowResult(const std::wstring& message);
        // Download completion keeps the lease through extraction and registration.
        static void finishJdkInstall(const winrt::weak_ref<JavaPage>& weak,
                                     const std::wstring& zipW,
                                     const std::wstring& jdkDirW,
                                     const std::string& version,
                                     const std::string& fileName,
                                     const winrt::Microsoft::UI::Xaml::Controls::ContentDialog& dialog,
                                     const std::shared_ptr<ccgsl::java_install::Operation>& operation,
                                     const std::string& taskId,
                                     bool ok,
                                     const std::string& err);

        std::string m_arch = "x64";   // 检测到的 CPU 架构(x64 / arm64 / x86)
        std::string m_source = "openlist"; // adoptium | microsoft | openlist
        bool m_installing = false;
        std::shared_ptr<ccgsl::java_install::Operation> m_installOperation;
        // 首次进入可视树后的初始化(懒加载落点):构造期只装界面,卡片(含一次
        // 网络拉取)推迟到 Loaded —— 高速切页时"建完立刻被切走"的页面不该发请求。
        void StartInitialLoad();
        bool m_ready = false;
        bool m_initialLoadStarted = false;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct JavaPage : JavaPageT<JavaPage, implementation::JavaPage>
    {
    };
}
