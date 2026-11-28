#include "pch.h"
#include "ConfigurePage.xaml.h"
#if __has_include("ConfigurePage.g.cpp")
#include "ConfigurePage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLFabricInstaller.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLForgeInstaller.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLModpackConverter.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/ServerDirPrompt.h"

#include "nlohmann/json.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <shobjidl_core.h>
#include <sstream>
#include <thread>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

#include "ConfigurePageDetail.h"

namespace winrt::CCGSL::implementation
{
    ConfigurePage::~ConfigurePage()
    {
        // 先置"已销毁":异步图标解码回来时不得再碰本页(见 uiAlive)。
        m_disposed.store(true);
    }

    ConfigurePage::ConfigurePage()
    {
        InitializeComponent();
        // 图标几何由 C++ 构建(绕过 XamlCompiler 的几何解析),形状严格对应原 SVG。
        McGuideIcon().Data(ccgsl::ui::mcIconGeometry(36.0));
        SteamGuideIcon().Data(ccgsl::ui::steamIconGeometry(36.0));
        // 占位符不走遍历替换,按当前语言设置(英文模式下必须显式设置)。
        try {
            JavaBox().PlaceholderText(ccgsl::tr(L"选择 Java"));
            CorePathBox().PlaceholderText(ccgsl::tr(L"选择服务器核心文件 (jar / zip 整合包)，可直接粘贴路径"));
            NameBox().PlaceholderText(ccgsl::tr(L"例如: 我的生存服"));
            BedrockVersionBox().PlaceholderText(ccgsl::tr(L"正在获取基岩版版本列表…"));
            BedrockNameBox().PlaceholderText(ccgsl::tr(L"例如: 基岩生存服"));
            JvmArgsBox().PlaceholderText(ccgsl::tr(L"每行一个参数，例如 -XX:+UseG1GC"));
            ZipCoreBox().PlaceholderText(ccgsl::tr(L"选择整合包内的核心 jar"));
            CustomNameBox().PlaceholderText(ccgsl::tr(L"服务器名称(例如: 我的联机房)"));
            CustomBatBox().PlaceholderText(ccgsl::tr(L"选择 .bat / .cmd 启动脚本"));
            ImportFolderBox().PlaceholderText(ccgsl::tr(L"选择服务端文件夹(包含核心 jar 的目录)"));
            ImportFolderBatBox().PlaceholderText(ccgsl::tr(L"选择 .bat 启动脚本"));
        } catch (...) {
        }
        // Java detection runs when entering a sub-page,
        // not while the guide cards are showing.
        ShowGuideLevel(1);
        const std::string pendingCore = ccgsl::AppBus::instance().takePendingCore();
        if (!pendingCore.empty()) {
            ApplyPickedCore(pendingCore);
            // 基岩版服务端包会直接在 ApplyPickedCore 内路由到 bedrock 向导,
            // 不要再覆盖成简易模式。
            if (m_mode != "bedrock") {
                ShowMode("simple");
            }
        }
    }

}

