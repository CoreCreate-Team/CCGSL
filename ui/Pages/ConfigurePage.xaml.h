#pragma once

#include "ConfigurePage.g.h"

#include "nlohmann/json.hpp"

#include <atomic>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct ConfigurePage : ConfigurePageT<ConfigurePage>
    {
        ConfigurePage();
        ~ConfigurePage();

        // 界面是否还可用:本页的回调挂在全局单例上,回调回来时页面可能已经被
        // 导航切走(对象还活着、但已脱离视觉树)。此时再碰它的元素,XAML 会抛
        // hresult_error(E_UNEXPECTED) —— 逃出去就是 fail-fast 闪退(崩溃码
        // 0xC000027B,模块 Microsoft.UI.Xaml.dll)。口径与 DownloadPage::uiAlive
        // 完全一致;注意只能在 UI 线程调用(IsLoaded 是 UI 属性)。
        bool uiAlive() const
        {
            return !m_disposed.load() && IsLoaded();
        }
        std::atomic<bool> m_disposed{ false };

        void McGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                           winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SteamGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void GuideL2Back_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void GuideL3Back_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void NoviceGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ExpertGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PackGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                             winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BedrockGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BedrockRefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BedrockCreateButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ImportServerGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BackToGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ImportPickZipButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CustomGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                               winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PickCustomBatButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CreateCustomButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ImportFolderGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PickImportFolderButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                          winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // 导入服务端文件夹子页最底部的「导入！」按钮(专用按钮,避免被夹在字段中间)。
        void ImportFolderCreateButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                            winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ImportFolderLaunchBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                                    winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void ImportFolderBatBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                                 winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void JavaRefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void JavaBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void JavaDownload_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PickCoreButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                  winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PickDownloadedButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CorePathBox_TextChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::Controls::TextChangedEventArgs const& e);
        void CreateButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ConvertGuide_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // 内存单位切换:调整 Min/Max 输入框的下限与步进,并把已填数值换算过去。
        void MemoryUnitBox_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                            winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);

    private:
        // 内存输入框的下限/步进跟随单位(见 ConfigurePageCreate.cpp 的实现说明)。
        void ApplyMemoryUnitLimits();
        // 上一次生效的单位:只在"用户切换"时做数值换算,程序化回填不换算。
        std::string m_memUnitShown = "M";
        void RefreshJavaList();
        void ApplyJavaScanResult(const std::string& jsonText, bool finalUpdate, int refreshGen,
                                 int folderGen, const std::string& recommended);
        std::string SelectedJavaPath();
        void ChooseJavaPath(const std::string& previousPath);
        void RefreshBedrockVersions(); // 后台拉取版本列表并回填下拉框。
        void Create();
        void CreateBedrock();
        struct CreateInputSpec {
            std::string name;
            std::string javaPath;
            int minMemory = 0;
            int maxMemory = 0;
            std::string unit = "M";
            bool acceptEula = false;
            std::string mode;
            std::string coreFileName;
            std::string corePath;
            std::vector<std::string> jvmArgs;
            std::string outputDecoding = "ansi";
            std::string inputEncoding = "follow";
            // 创云镜像 Forge 预装包(zip):创建时解压安装并写 forge 启动配置。
            bool forgeZip = false;
            bool forgeZipNeo = false;
            std::string forgeZipWinArgs;
            bool quiltZip = false;
        };
        bool collectCreateInput(CreateInputSpec& spec);
        nlohmann::json buildInputJson(const CreateInputSpec& spec);
        void createServerWorker(const winrt::weak_ref<ConfigurePage>& weak, const nlohmann::json& input,
                                const CreateInputSpec& spec);
        bool runFabricInstall(const winrt::weak_ref<ConfigurePage>& weak, nlohmann::json& effectiveInput,
                              const std::string& corePath, const std::string& javaPath,
                              const std::string& serverName);
        void runForgeInstall(const winrt::weak_ref<ConfigurePage>& weak, const std::string& serverName,
                             const std::string& coreFileName, const std::string& javaPath);
        void ApplyPickedCore(const std::string& path);
        // 导入服务端文件夹:后台检测 + 创建。
        void DetectImportFolder(const std::string& path);
        bool ImportFolderFormActive();
        void ApplyImportFolderDetect(const nlohmann::json& det);
        void UpdateImportFolderJavaSummary();
        void CreateImportFolder();
        // zip 核心识别结果:Forge 预装包走解压安装;否则走整合包解压 UI。
        void StartModpackExtract(const std::string& zipPath);
        void ShowMode(const std::string& mode);
        void ShowGuideLevel(int level);
        void StartConvert(const std::string& zipPath, const std::string& desiredName);
        void ShowConvertStatusDialog();
        void ShowConvertResult(const std::wstring& message);
        static std::string SanitizeServerName(const std::string& name);
        // 转换完成后注册服务器(后台执行;完成后经 onDone 回传结果文案)。
        static void RegisterConvertedServerImpl(const std::string& pendingName,
                                                const std::function<void(const std::wstring&)>& onDone);

    public:
        // UI-thread fill helpers used by background workers via weak refs.
        // finalUpdate=false 为渐进式检测的中间阶段(不显示空列表提示、
        // 不恢复占位符),true 为最终结果。
        void ApplyJavaResults(const std::string& jsonText, bool finalUpdate = true);

    private:
        std::string m_mode = "simple"; // "simple" | "advanced" | "import" | "importfolder"
        int m_guideLevel = 1;          // 引导层级:1 服务器类型 / 2 我的世界方式 / 3 整合包方式
        std::string m_corePath;
        std::string m_customBatPath;
        std::string m_extractDir; // modpack extraction directory (temp)
        // 导入服务端文件夹:检测结果与选择。
        std::string m_importFolderPath;
        nlohmann::json m_importFolderDetect = nlohmann::json::object();
        std::wstring m_importFolderSummary;
        bool m_importFolderBusy = false;
        // 识别请求代次:重选文件夹时丢弃过期(慢)识别结果,避免覆盖新结果。
        int m_importFolderDetectGen = 0;
        // 创云镜像 Forge 预装包识别结果(ApplyPickedCore 异步回填)。
        bool m_coreForgeZip = false;
        bool m_coreQuiltZip = false;
        bool m_coreForgeZipNeo = false;
        bool m_coreZipDetectDone = false;
        std::string m_coreForgeZipWinArgs;
        std::vector<std::string> m_javaPaths;
        std::string m_userJavaPath;
        bool m_updatingJavaChoices = false;
        int m_javaRefreshGen = 0;
        bool m_javaLoaded = false; // java detect runs on first sub-page entry
        std::vector<std::string> m_bedrockVersions; // 基岩版版本列表(缓存/远端)
        bool m_bedrockCreating = false;             // 基岩版创建进行中(防重复点击)
        // #7 本地基岩版服务端包(ApplyPickedCore 识别 bedrock-server-*.zip 后路由到此,免下载)。
        std::string m_bedrockLocalZip;
        std::string m_bedrockLocalVersion;
        std::string m_pendingConvertName;
        std::string m_pendingStartPath;
        std::string m_pendingStartName;
        bool m_startRequested = false;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ConfigurePage : ConfigurePageT<ConfigurePage, implementation::ConfigurePage>
    {
    };
}
