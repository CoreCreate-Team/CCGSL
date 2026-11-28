// DownloadPageFinish.cpp - 下载完成收尾(成功 / 失败两条路径)。
//
// 从 DownloadPage.xaml.cpp 按变化轴拆出(B10-7 / F-451):完成后的落盘记录、
// 列表刷新与提示文案的改动只落在本文件。类声明 DownloadPage.xaml.h 未改动。

#include "pch.h"
#include "DownloadPage.xaml.h"
#if __has_include("DownloadPage.g.cpp")
#include "DownloadPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "ui/AppBus.h"
#include "ui/ActionGuard.h"
#include "ui/I18nApply.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
// 卡片版式族单一来源(B4b):文件作用域包含(不要放进下面的 implementation 命名空间)。
#include "ui/Pages/CoreCardChrome.h"

#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include "nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <regex>
#include <set>
#include <thread>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "DownloadPageDetail.h"

    void DownloadPage::OnDownloadFinished(bool ok, const std::string& error)
    {
        // 下载完成回调(后台线程 → UI 队列):整段隔离,失败给状态文本。
        ccgsl::ui::ProbeScope probeOnDownloadFinished("download OnDownloadFinished(收尾)");
        ccgsl::ui::runUiAction("DownloadPage", "OnDownloadFinished", [this, ok, &error]() {
            OnDownloadFinishedInner(ok, error);
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"下载收尾失败: ") + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::OnDownloadFinishedInner(bool ok, const std::string& error)
    {
        // 收尾针对的是**当前处于下载态的那一条**,不是队首:失败/取消的条目按设计
        // 留在队列里(见下面 "stay visible with their status"),所以队首完全可能是
        // 上一条的终止态 —— 改前这里只看 `m_queue.front()`,一旦队首是终止态,后续
        // 下载的收尾被整段丢掉:队列行永远停在 downloading、不弹失败框、ProcessQueue
        // 也不再推进(用户侧表现 = 下载队列卡死)。正常情况"队首就是下载项",行为不变。
        const auto active = std::find_if(m_queue.begin(), m_queue.end(), [](const QueueItem& item) {
            return item.state == ccgsl::ui::DownloadState::Downloading;
        });
        if (active != m_queue.end()) {
            if (ok) {
                active->state = ccgsl::ui::DownloadState::Finished;
                const std::string fileName = active->fileName;
                // 核心下载:把 核心类型/游戏版本/构建版本 一并写入下载记录,
                // 「已下载的核心」卡片区据此展示。
                const std::string coreType = active->coreType;
                const std::string mcVersion = active->mcVersion;
                const std::string buildLabel = active->buildLabel;
                CCGSL_LOG_INFO("download finished: " + fileName);
                ccgsl::AppBus::instance().runWorker([fileName, coreType, mcVersion, buildLabel]() {
                    ccgsl::CCGSLDownloadEntries::instance().addCoreEntry(
                        fileName,
                        nlohmann::json{
                            {"size", ccgsl::fileSize("CCGSL/Downloads/" + fileName)},
                            {"time", std::chrono::system_clock::now().time_since_epoch().count()},
                            {"core_type", coreType},
                            {"mc_version", mcVersion},
                            {"build", buildLabel},
                        });
                });
                if (ccgsl::AppBus::instance().pendingSimple()) {
                    ccgsl::AppBus::instance().consumePendingSimple();
                    std::error_code ec;
                    // 中文/emoji 核心名:必须 fsPath(UTF-8→宽)+fsPathUtf8(宽→UTF-8),
                    // 直接 absolute(窄串).string() 会按 CP_ACP 双向乱码,
                    // 导致新建页「找不到核心文件」。
                    const std::string abs = ccgsl::fsPathUtf8(
                        std::filesystem::absolute(ccgsl::fsPath("CCGSL/Downloads/" + fileName), ec));
                    ccgsl::AppBus::instance().setPendingCore(abs);
                    ccgsl::AppBus::instance().requestNav("configure");
                }
            } else if (ccgsl::ui::downloadStateForFailure(error)
                       == ccgsl::ui::DownloadState::Canceled) {
                // 用户取消(任务回调文案 = ccgsl::kDownloadCancelledError):
                // 落到取消态,不弹失败框。判定收敛在 downloadStateForFailure()。
                active->state = ccgsl::ui::DownloadState::Canceled;
            } else {
                active->state = ccgsl::ui::DownloadState::Error;
                active->error = error;
                CCGSL_LOG_ERROR("download failed: " + error);
                ContentDialog errDlg;
                ccgsl::ui::applyDialogTheme(errDlg);
                errDlg.Title(box_value(ccgsl::tr(L"下载失败")));
                errDlg.Content(box_value(hstring(
                    ccgsl::trs(L"「") + ccgsl::utf8ToWide(active->fileName)
                    + ccgsl::trs(L"」下载失败:\n") + ccgsl::utf8ToWide(error))));
                errDlg.CloseButtonText(ccgsl::tr(L"知道了"));
                errDlg.XamlRoot(XamlRoot());
                ccgsl::ui::applyDialogTheme(errDlg);
                ccgsl::ui::showDialogTotal(errDlg);
            }
            // Failed/cancelled items stay visible with their status.
        }
        RenderQueue();
        BuildDownloadedCards();
        ProcessQueue();
    }
}
