#pragma once

#include "ModPage.g.h"

#include "core/CCGSLDownloadTask.h"

// 加载器选项(vocab + 值 + 显示名)的单一来源(F-511)。文件作用域包含 ——
// ModPageDetail.h 是在 implementation 命名空间里文本包含的,类型必须先可见。
#include "ui/Pages/ModLoaderChoice.h"

#include "nlohmann/json.hpp"

#include <winrt/Microsoft.UI.Xaml.Input.h>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    // 安装选项弹窗与资源列表共用的项目信息(匿名命名空间 helper 也直接读取)。
    struct ProjectInfo {
        std::string source; // modrinth | curseforge | hangar
        std::string id;     // modrinth project_id / curseforge id
        std::string slug;   // hangar slug
        std::string title;
        std::string desc;
        std::string iconUrl;
    };

    // 图标批量换装槽:本页所有图标就绪后一次性应用,避免逐个弹出闪烁。
    struct ModIconSlot {
        winrt::Microsoft::UI::Xaml::Controls::Image img{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border skeletonBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Border letterBox{ nullptr };
        std::string url;
    };
    struct ModIconBatch {
        int gen = 0;
        std::vector<ModIconSlot> slots;
    };

    struct ModPage : ModPageT<ModPage>
    {
        ModPage();
        ~ModPage();

        // 界面是否还可用:本页把回调/异步解码挂在全局单例与图标缓存上,它们
        // 回来时页面可能已被导航切走(对象还活着、但已脱离视觉树)。此时再碰
        // 它的元素、或让 XAML 去处理本页发起的 BitmapImage,XAML 会抛
        // E_UNEXPECTED 并**直接 fail-fast**(0xC000027B,无弹窗无报告)。
        // 口径与 DownloadPage::uiAlive 完全一致(仅 UI 线程可调用)。
        bool uiAlive() const
        {
            return !m_disposed.load() && IsLoaded();
        }
        std::atomic<bool> m_disposed{ false };

        void SearchButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SearchBox_KeyDown(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);
        void SourceBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void VersionBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                         winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void TypeBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void McimToggle_Changed(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ServerOnlyToggle_Changed(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PrevPage_Click(winrt::Windows::Foundation::IInspectable const& sender,
                            winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void NextPage_Click(winrt::Windows::Foundation::IInspectable const& sender,
                            winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

        // 自定义安装:最近一次拉取的发布版本列表(供下载时按版本号取直链)。
        // makeVersionReloader(匿名命名空间 helper)需要直接读写,故设为 public。
        nlohmann::json m_verList;
        std::string m_verListKey;

    private:
        // 首次进入可视树后的初始化(懒加载落点,见 .cpp 构造函数末尾的注释)。
        void StartInitialLoad();
        bool m_initialLoadStarted = false;

        void Refresh();
        void LoadVersionList();
        void ApplyList(const std::string& text, int gen);
        void BuildCards(const nlohmann::json& data);
        void FetchTranslations();
        void UpdatePager();
        void OpenServerPicker(const ProjectInfo& project);
        void OpenInstallOptions(const ProjectInfo& project, const std::string& serverName,
                                bool startCustom = false);
        void ShowIncompatibleDialog(const ProjectInfo& project, const std::string& serverName,
                                    const std::string& mc, const std::string& loader);
        // 智能/自定义安装参数包。
        struct ModDownloadSpec {
            ProjectInfo project;
            std::string serverName;
            std::string customMc;
            // F-511:加载器选择带词表(改前是裸 std::string,含义由 project.source
            // 隐式决定,curseforge 分支下游还要 atoi 反解)。空值 = 智能模式。
            ccgsl::ui::LoaderOption customLoader;
            std::string customVersionKey;
        };
        void StartDownload(const ModDownloadSpec& spec);
        void StartDownloadFile(const std::string& url, const std::string& fileName,
                               const std::wstring& dirW, const std::string& title);
        void ShowResult(const std::wstring& message);
        // StartDownload / BuildCards 分解出的助手(机械搬移,行为不变)。
        bool resolveCustomVersionDownload(
            const ModDownloadSpec& spec,
            const std::function<void(const std::string&, const std::string&)>& beginDownload,
            const std::function<void(const std::string&)>& fail);
        void startPlatformResolve(
            const ProjectInfo& project, const std::string& mc, const std::string& loader,
            int cfLoader, bool mcimAccel, const std::string& cacheKey,
            const winrt::weak_ref<winrt::CCGSL::implementation::ModPage>& weak,
            const std::function<void(const std::string&, const std::string&)>& beginDownload,
            const std::function<void(const std::string&)>& fail,
            const std::function<void()>& incompatible);
        void appendModCard(const ProjectInfo& project, const std::shared_ptr<ModIconBatch>& batch);
        // StartDownloadFile 分解出的助手(机械搬移,行为不变)。
        winrt::Microsoft::UI::Xaml::Controls::ContentDialog buildDownloadProgressDialog(
            const std::string& fileName, const std::wstring& destW,
            const std::shared_ptr<std::atomic<bool>>& started);
        static void finishSingleFileDownload(
            const winrt::weak_ref<winrt::CCGSL::implementation::ModPage>& weak,
            const winrt::Microsoft::UI::Xaml::Controls::ContentDialog& dialog,
            const ccgsl::CCGSLDownloadTask::ProgressCallback& savedProgress,
            const ccgsl::CCGSLDownloadTask::FinishedCallback& savedFinished,
            bool ok, const std::string& err,
            const std::wstring& destW, const std::string& fileName);
        void runSingleFileDownload(const std::string& url, const std::wstring& destW);

        std::vector<ProjectInfo> m_projects;
        std::vector<winrt::Microsoft::UI::Xaml::Controls::TextBlock> m_descBoxes;
        int m_page = 0;        // 0 起
        int m_totalCount = 0;  // 平台返回的总数
        int m_listGen = 0;     // 列表代数(翻译回填/过期响应校验,避免串页)
        bool m_ready = false;  // 构造函数完成后才允许刷新(XAML 事件在初始化期会触发)
        bool m_versionBoxLoading = false; // 版本列表回填期间抑制 SelectionChanged 刷新
        // 解析结果缓存: source|id|loader|mc → (url, fileName),避免重复拉取大版本 JSON。
        std::map<std::string, std::pair<std::string, std::string>> m_resolveCache;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ModPage : ModPageT<ModPage, implementation::ModPage>
    {
    };
}
