#pragma once

#include "DownloadPage.g.h"

#include "nlohmann/json.hpp"

// 队列条目状态(F-452:枚举 + 取消文案的唯一来源)。文件作用域包含 ——
// 不要挪进下面的 namespace(XAML TU 里嵌套 namespace ccgsl:: 会遮蔽)。
#include "ui/Pages/DownloadState.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct DownloadPage : DownloadPageT<DownloadPage>
    {
        DownloadPage();
        ~DownloadPage();

        // 界面是否还可用:本页的回调挂在全局单例上,回调回来时页面可能已经
        // 被导航切走(对象还活着、但已脱离视觉树)。此时再碰它的元素,XAML 会抛
        // hresult_error(E_UNEXPECTED) —— 逃出去就是 fail-fast 闪退(崩溃码
        // 0xC000027B,模块 Microsoft.UI.Xaml.dll)。
        // 注意只能在 UI 线程调用(IsLoaded 是 UI 属性)。
        bool uiAlive() const
        {
            return !m_disposed.load() && IsLoaded();
        }
        std::atomic<bool> m_disposed{ false };

        void RefreshSourceButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CoreCard_ItemClick(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::Controls::ItemClickEventArgs const& e);
        void DownloadedCard_ItemClick(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::Controls::ItemClickEventArgs const& e);
        void DownloadedToggle_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                    winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CustomDownloadButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void OpenFolderButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                    winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void RecordsButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // 下载记录对话框主体(异常由 RecordsButton_Click 的隔离层处理)。
        void ShowRecordsDialog();
        void PauseButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ResumeButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CancelButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ClearButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QueueExpand_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QueueCollapse_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SourceBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void CategoryBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                          winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);

    private:
        // Version-picker dialog state (shared with the builds callback).
        struct DialogState;

        struct QueueItem {
            std::string url;
            std::string fileName;
            // F-452:状态是枚举(值域由编译器保证);对外文本用
            // ccgsl::ui::downloadStateKey()。默认值 = 入队前的等待态。
            ccgsl::ui::DownloadState state = ccgsl::ui::DownloadState::Waiting;
            std::string error;
            // 核心下载元数据(镜像源卡片点击下载时填写,记录进下载记录)。
            std::string coreType;   // 核心类型(如 Paper)
            std::string mcVersion;  // 游戏版本(如 1.20.1)
            std::string buildLabel; // 构建版本(如 #196)
        };

        // 首次进入可视树后的初始化(懒加载落点):构造函数只装界面与回调,
        // 铺骨架/读已下载清单/发起首次拉取/全盘 Java 探测全部推迟到这里。
        void StartInitialLoad();
        bool m_initialLoadStarted = false;

        void RefreshSource();
        void BuildCoreCards(const nlohmann::json& cores);
        // 卡片渲染主体(异常由 BuildCoreCards 的隔离层统一处理)。
        void BuildCoreCardsInner(const nlohmann::json& cores);
        void BuildDownloadedCards();
        // 已下载核心渲染主体(异常由 BuildDownloadedCards 的隔离层处理)。
        void BuildDownloadedCardsInner();
        // 「已下载的核心」大卡片展开/收起(高度+透明度缓动动画)。
        void animateDownloadedSection(bool expand);
        // 右侧下载列表栏展开/收起(宽度缓动动画)。
        void animateQueuePanel(bool expand);
        void OpenCoreDialog(const std::string& coreName);
        void ApplyCoreBuilds(const std::string& name, const nlohmann::json& builds);
        void ApplyCoreyunVersions(const std::string& type, const nlohmann::json& versions);
        void ApplyCoreyunBuilds(const std::string& type, const nlohmann::json& builds);
        // 构建列表渲染主体(异常由 ApplyCoreyunBuilds 的隔离层处理)。
        void ApplyCoreyunBuildsInner(const std::string& type, const nlohmann::json& builds);
        void StartCoreDownload(const std::string& coreName, const std::string& buildLabel,
                               const std::string& url);
        void OnDownloadFinished(bool ok, const std::string& error);
        // 完成收尾主体(异常由 OnDownloadFinished 的隔离层处理)。
        void OnDownloadFinishedInner(bool ok, const std::string& error);
        void Enqueue(const std::string& url, const std::string& fileName,
                     const std::string& coreType = std::string(),
                     const std::string& mcVersion = std::string(),
                     const std::string& buildLabel = std::string());
        void ProcessQueue();
        void RenderQueue();
        // 队列渲染主体(异常由 RenderQueue 的隔离层处理)。
        void RenderQueueInner();
        std::string currentSource() const;
        void RunAutoTest();
        void AutoTestTick();
        void UpdateJavaHint(const std::shared_ptr<DialogState>& dlg);
        void ReapplyJavaCompatibleVersion();
        void buildCoreVersionDialog(const std::string& coreName,
                                    const nlohmann::json& versions,
                                    bool coreyun,
                                    const std::string& typeKey,
                                    const std::shared_ptr<DialogState>& dlg);
        // buildCoreVersionDialog 拆分出的三个子步骤(头部/版本选择/构建加载)。
        void buildVersionDialogHeader(
            const winrt::Microsoft::UI::Xaml::Controls::StackPanel& panel,
            const std::string& coreName);
        winrt::Microsoft::UI::Xaml::Controls::ComboBox buildVersionSelector(
            const winrt::Microsoft::UI::Xaml::Controls::StackPanel& panel,
            const nlohmann::json& versions, bool coreyun, const std::string& typeKey);
        void loadBuildsForSelection(const std::shared_ptr<DialogState>& dlg,
                                    const std::string& coreName, bool coreyun);
        void appendCoreCard(const std::string& name, const nlohmann::json& core,
                            const winrt::Microsoft::UI::Xaml::Controls::GridView& grid);

        // Version-picker dialog state (shared with the builds callback).
        struct DialogState {
            winrt::Microsoft::UI::Xaml::Controls::ContentDialog dialog{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::ComboBox versionBox{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::StackPanel buildsPanel{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock statusTb{ nullptr };
            winrt::Microsoft::UI::Xaml::Controls::TextBlock javaHint{ nullptr };
            bool open = false; // false once the dialog has closed
            std::string coreName;
            std::string typeKey; // 创云镜像的核心键(如 PAPER)
        };

        nlohmann::json m_cores = nlohmann::json::array();
        std::shared_ptr<DialogState> m_coreDialog;
        std::string m_dialogVersion;
        std::vector<QueueItem> m_queue;
        bool m_suppressSourceEvent = false; // 初始化选中时抑制刷新
        bool m_suppressCategoryEvent = false; // 分类框填充时抑制重渲染
        std::string m_category = "全部";
        int m_bestJavaMajor = -1; // 已安装 Java 的最高大版本(-1=未探测)
        bool m_autoTestDone = false;
        int m_autoTestAttempts = 0;
        winrt::Microsoft::UI::Xaml::DispatcherTimer m_autoTestTimer{ nullptr };
        // 已下载核心大卡片的伸缩动画(存为成员,动画期间保活)。
        winrt::Microsoft::UI::Xaml::Media::Animation::Storyboard m_downloadedStoryboard{ nullptr };
        // 右侧下载列表栏的伸缩动画。
        winrt::Microsoft::UI::Xaml::Media::Animation::Storyboard m_queueStoryboard{ nullptr };
        // 已下载核心个数(用于「为 0 时默认收起、从 0 变有时自动展开」)。
        int m_downloadedCount = -1;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct DownloadPage : DownloadPageT<DownloadPage, implementation::DownloadPage>
    {
    };
}
