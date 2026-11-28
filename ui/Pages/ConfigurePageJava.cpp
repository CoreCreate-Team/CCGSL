// ConfigurePageJava.cpp - Java 运行时检测结果与下载入口。
//
// 从 ConfigurePage.xaml.cpp 按变化轴拆出(B10-6 / F-416):Java 候选列表的填充
// 规则、检测结果的增量应用(ApplyJavaResults)与下载跳转只落在本文件。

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

#include <algorithm>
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

namespace
{
    struct UpdatingJavaChoices {
        explicit UpdatingJavaChoices(bool& flag) : flag(flag), previous(flag) { flag = true; }
        ~UpdatingJavaChoices() { flag = previous; }
        bool& flag;
        bool previous;
    };
}

namespace winrt::CCGSL::implementation
{

    void ConfigurePage::RefreshJavaList()
    {
        JavaBox().PlaceholderText(ccgsl::tr(L"正在检测 Java…"));
        CCGSL_LOG_INFO("java: thread start");
        const int refreshGen = ++m_javaRefreshGen;
        const bool importDetected = ImportFolderFormActive() && ccgsl::jget(m_importFolderDetect, "ok", false);
        const int folderGen = importDetected ? m_importFolderDetectGen : -1;
        const int javaNeed = importDetected ? ccgsl::jget(m_importFolderDetect, "java_need", 0) : 0;
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, refreshGen, folderGen, javaNeed]() {
            try {
                CCGSL_LOG_INFO("java: detect begin");
                ccgsl::CCGSLJavaDetector::detectProgressive(
                    [weak, refreshGen, folderGen, javaNeed](const json& javas, bool finalUpdate) {
                        const std::string text = javas.dump();
                        const std::string recommended = finalUpdate && folderGen >= 0
                            ? ccgsl::CCGSLJavaDetector::pickDetectedJava(javas, javaNeed).path : std::string();
                        ccgsl::AppBus::instance().dispatch([weak, text, finalUpdate, refreshGen, folderGen, recommended]() {
                            if (const auto strong = weak.get()) {
                                strong->ApplyJavaScanResult(text, finalUpdate, refreshGen, folderGen, recommended);
                            }
                        });
                    });
            } catch (const winrt::hresult_error& e) {
                CCGSL_LOG_ERROR("java: hresult_error 0x"
                                + ccgsl::hresultHex(static_cast<unsigned>(e.code())) + " "
                                + winrt::to_string(e.message()));
            } catch (const std::exception& e) {
                CCGSL_LOG_ERROR("java: std exception: " + std::string(e.what()));
            } catch (...) {
                CCGSL_LOG_ERROR("java: unknown exception");
            }
        });
    }

    void ConfigurePage::ApplyJavaScanResult(const std::string& jsonText, bool finalUpdate, int refreshGen,
                                            int folderGen, const std::string& recommended)
    {
        if (m_javaRefreshGen != refreshGen) {
            return;
        }
        if (finalUpdate && folderGen == m_importFolderDetectGen && ImportFolderFormActive()) {
            m_importFolderDetect["java_path"] = recommended;
        }
        ApplyJavaResults(jsonText, finalUpdate);
    }

    std::string ConfigurePage::SelectedJavaPath()
    {
        const auto index = JavaBox().SelectedIndex();
        return index >= 0 && static_cast<size_t>(index) < m_javaPaths.size()
            ? m_javaPaths[index] : std::string();
    }

    void ConfigurePage::ChooseJavaPath(const std::string& previousPath)
    {
        const bool folderDetected = m_mode == "importfolder" && SubpagePanel().Visibility() == Visibility::Visible
            && ccgsl::jget(m_importFolderDetect, "ok", false);
        const auto recommended = folderDetected
            ? ccgsl::jget(m_importFolderDetect, "java_path", std::string()) : std::string();
        if (!m_userJavaPath.empty() && std::find(m_javaPaths.begin(), m_javaPaths.end(), m_userJavaPath) == m_javaPaths.end()
            && !ccgsl::fileExists(m_userJavaPath)) {
            m_userJavaPath.clear();
        }
        const auto& preferred = !m_userJavaPath.empty() ? m_userJavaPath : folderDetected ? recommended : previousPath;
        const auto found = std::find(m_javaPaths.begin(), m_javaPaths.end(), preferred);
        const UpdatingJavaChoices update(m_updatingJavaChoices);
        if (!preferred.empty() && found != m_javaPaths.end()) {
            JavaBox().SelectedIndex(static_cast<int>(found - m_javaPaths.begin()));
        } else if (!preferred.empty() && (!m_userJavaPath.empty() || folderDetected) && ccgsl::fileExists(preferred)) {
            // 两次异步扫描可能以不同顺序返回。当前已识别或手选的路径仍须可选、可保存。
            JavaBox().Items().Append(box_value(hstring(ccgsl::utf8ToWide(preferred))));
            m_javaPaths.push_back(preferred);
            JavaBox().SelectedIndex(static_cast<int>(m_javaPaths.size() - 1));
        } else {
            JavaBox().SelectedIndex(folderDetected || m_javaPaths.empty() ? -1 : 0);
        }
        UpdateImportFolderJavaSummary();
    }

    void ConfigurePage::JavaBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_updatingJavaChoices) {
            return;
        }
        const auto path = SelectedJavaPath();
        if (!path.empty()) {
            m_userJavaPath = path;
            UpdateImportFolderJavaSummary();
        }
    }

    void ConfigurePage::ApplyJavaResults(const std::string& jsonText, bool finalUpdate)
    {
        try {
            const json javas = json::parse(jsonText);
            const auto previousPath = SelectedJavaPath();
            const UpdatingJavaChoices update(m_updatingJavaChoices);
            JavaBox().Items().Clear();
            m_javaPaths.clear();
            if (javas.is_array()) {
                for (const auto& j : javas) {
                    if (j.is_object()) {
                        const std::string path = ccgsl::jget(j, "path", std::string());
                        const std::string version = ccgsl::jget(j, "version", std::string());
                        const std::wstring label =
                            ccgsl::utf8ToWide(ccgsl::javaDisplayLabel(path, version));
                        JavaBox().Items().Append(box_value(hstring(label)));
                        m_javaPaths.push_back(path);
                    }
                }
            }
            ChooseJavaPath(previousPath);
            if (finalUpdate) {
                JavaBox().PlaceholderText(ccgsl::tr(L"选择 Java"));
                JavaHintPanel().Visibility(
                    JavaBox().Items().Size() == 0 ? Visibility::Visible : Visibility::Collapsed);
            }
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("java: ApplyJavaResults: " + std::string(e.what()));
        }
    }

    void ConfigurePage::JavaDownload_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::AppBus::instance().requestNav("java");
    }

    void ConfigurePage::JavaRefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshJavaList();
    }
}
