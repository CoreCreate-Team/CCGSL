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
#include "core/CCGSLIconCache.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "ui/AppBus.h"
#include "ui/ActionGuard.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/Pages/BuildListRender.h"   // F-463:构建列表渲染单一来源(必须在文件作用域包含,见该头说明)

#include "nlohmann/json.hpp"

#include <algorithm>
#include <vector>

#include "core/CCGSLVersion.h"
#include <chrono>
#include <filesystem>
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

    void DownloadPage::RunAutoTest()
    {
        CCGSL_LOG_INFO("autoTest: start");
        OpenCoreDialog("Paper");
        m_autoTestAttempts = 0;
        m_autoTestTimer = DispatcherTimer{};
        m_autoTestTimer.Interval(std::chrono::seconds(2));
        const auto weak = get_weak();
        // 自测定时器 tick:同样经隔离执行(自测钩子不应成为崩溃入口)。
        m_autoTestTimer.Tick([weak](IInspectable const&, IInspectable const&) {
            ccgsl::ui::runUiAction("DownloadPage", "AutoTestTick", [weak]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    strong.get()->AutoTestTick();
                }
            });
        });
        m_autoTestTimer.Start();
    }

    void DownloadPage::AutoTestTick()
    {
        auto dlg = m_coreDialog;
        ++m_autoTestAttempts;
        if (dlg && dlg->open && dlg->buildsPanel && dlg->buildsPanel.Children().Size() > 0) {
            const auto first = dlg->buildsPanel.Children().GetAt(0).try_as<Button>();
            if (first) {
                const std::string url = winrt::to_string(
                    winrt::unbox_value_or<hstring>(first.Tag(), hstring{}));
                const std::string label = winrt::to_string(
                    winrt::unbox_value_or<hstring>(first.Content(), hstring{}));
                CCGSL_LOG_INFO("autoTest: builds rendered, first=" + label + " url=" + url);
                try {
                    m_autoTestTimer.Stop();
                } catch (...) {
                }
                dlg->dialog.Hide();
                if (!url.empty()) {
                    StartCoreDownload(dlg->coreName, label, url);
                } else {
                    CCGSL_LOG_ERROR("autoTest: first build url empty");
                }
                return;
            }
        }
        if (m_autoTestAttempts >= 30) {
            try {
                m_autoTestTimer.Stop();
            } catch (...) {
            }
            CCGSL_LOG_ERROR("autoTest: timeout waiting builds (dialog open="
                            + std::to_string(dlg && dlg->open) + ")");
        }
    }

    void DownloadPage::ApplyCoreBuilds(const std::string& name, const json& builds)
    {
        // 取证埋点:FastMirror 分支"构建列表"异步结果的 UI 侧处理耗时。
        ccgsl::ui::ProbeScope probeApplyCoreBuilds("download ApplyCoreBuilds(构建列表)");
        // FastMirror 分支的同类隔离(与 ApplyCoreyunBuilds 一致)。
        ccgsl::ui::runUiAction("DownloadPage", "ApplyCoreBuilds", [this, &name, &builds]() {
            auto dlg = m_coreDialog;
            if (!dlg || !dlg->open || !dlg->buildsPanel || dlg->coreName != name) {
                return;
            }
            // 构建列表渲染走单一实现(F-463):与创云镜像分支共用同一份
            // 版式/点击行为。这一分支的构建数据没有 url,也没有 size。
            std::vector<ccgsl::ui::BuildListEntry> entries;
            if (builds.is_array()) {
                for (const auto& b : builds) {
                    if (!b.is_object()) {
                        continue;
                    }
                    ccgsl::ui::BuildListEntry e;
                    e.label = ccgsl::ui::buildEntryLabel(
                        ccgsl::jget(b, "core_version", std::string()),
                        ccgsl::jget(b, "name", std::string("build")));
                    entries.push_back(std::move(e));
                }
            }
            const std::string coreName = name;
            const auto weak = get_weak();
            ccgsl::ui::renderBuildListInto(
                dlg->buildsPanel, dlg->statusTb, entries,
                [weak, coreName](const std::string& label, const std::string&) {
                    // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
                    // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
                    if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                        strong.get()->StartCoreDownload(coreName, label, std::string());
                    }
                });
        }, [this](const std::wstring& msg) {
            try {
                if (auto dlg = m_coreDialog; dlg && dlg->statusTb) {
                    dlg->statusTb.Text(hstring(ccgsl::trs(L"获取构建列表失败: ") + msg));
                }
            } catch (...) {
            }
        });
    }

    void DownloadPage::ApplyCoreyunVersions(const std::string& type, const json& versions)
    {
        // 取证埋点:创云镜像"版本列表"异步结果回到 UI 线程后的处理耗时。
        ccgsl::ui::ProbeScope probeApplyCoreyunVersions("download ApplyCoreyunVersions(版本列表)");
        ccgsl::ui::runUiAction("DownloadPage", "ApplyCoreyunVersions", [this, &type, &versions]() {
            auto dlg = m_coreDialog;
            if (!dlg || !dlg->open || !dlg->versionBox || dlg->typeKey != type) {
                CCGSL_LOG_INFO("coreyun versions ignored: open="
                               + std::to_string(dlg && dlg->open) + " typeKey="
                               + (dlg ? dlg->typeKey : std::string("?")) + " got=" + type);
                return;
            }
            CCGSL_LOG_INFO("coreyun versions for " + type + ": "
                           + std::to_string(versions.is_array() ? versions.size() : 0));
            auto cb = dlg->versionBox;
            cb.Items().Clear();
            if (!versions.is_array()) {
                return;
            }
            // 按版本号从高到低排序后填充:默认选中最高的(且与已装 Java
            // 兼容)版本,镜像返回顺序不再影响默认选项。
            std::vector<std::string> sortedVersions;
            for (const auto& v : versions) {
                if (v.is_string()) {
                    sortedVersions.push_back(ccgsl::sanitizeUiText(v.get<std::string>(), 64));
                }
            }
            sortedVersions.erase(std::remove(sortedVersions.begin(), sortedVersions.end(),
                                             std::string()), sortedVersions.end());
            std::sort(sortedVersions.begin(), sortedVersions.end(),
                      [](const std::string& a, const std::string& b) {
                          return ccgsl::compareVersion(a, b) > 0;
                      });
            for (const auto& v : sortedVersions) {
                cb.Items().Append(box_value(hstring(ccgsl::utf8ToWide(v))));
            }
            // 默认选中排序后的最高版本(如 26.2 正式版);若已装 Java 不满足,
            // Java 提示会给出所需版本(可到「Java 下载」页安装)。
            if (cb.Items().Size() > 0) {
                cb.SelectedIndex(0);
            }
            UpdateJavaHint(dlg);
            if (cb.Items().Size() == 0 && dlg->statusTb) {
                dlg->statusTb.Text(ccgsl::tr(L"该核心暂无可用版本。"));
            }
        }, [this](const std::wstring& msg) {
            try {
                if (auto dlg = m_coreDialog; dlg && dlg->statusTb) {
                    dlg->statusTb.Text(hstring(ccgsl::trs(L"获取版本列表失败: ") + msg));
                }
            } catch (...) {
            }
        });
    }

    void DownloadPage::UpdateJavaHint(const std::shared_ptr<DialogState>& dlg)
    {
        if (!dlg || !dlg->javaHint || !dlg->versionBox || dlg->versionBox.SelectedIndex() < 0) {
            return;
        }
        const std::string v = winrt::to_string(
            winrt::unbox_value_or<hstring>(dlg->versionBox.SelectedItem(), hstring{}));
        if (v.empty()) {
            return;
        }
        const int need = minJavaForVersion(v);
        std::wstring text;
        if (m_bestJavaMajor > 0) {
            if (need <= m_bestJavaMajor) {
                text = L"该版本需要 Java " + std::to_wstring(need) + L" 及以上，当前已检测到 Java "
                     + std::to_wstring(m_bestJavaMajor) + L"。";
            } else {
                text = L"此版本需要 Java " + std::to_wstring(need) + L" 或更高版本。当前检测到的最高版本为 Java "
                     + std::to_wstring(m_bestJavaMajor) + L"。请先在“Java 下载”中安装所需版本，再启动服务器。";
            }
        } else {
            text = L"该版本需要 Java " + std::to_wstring(need) + L" 及以上。";
        }
        try {
            dlg->javaHint.Text(hstring(text));
        } catch (...) {
        }
    }

    void DownloadPage::ReapplyJavaCompatibleVersion()
    {
        // Java 探测完成(或更晚)时:若当前选中版本与已安装 Java 不兼容,
        // 自动切到最新的兼容版本(重新拉取构建)。
        auto dlg = m_coreDialog;
        if (!dlg || !dlg->open || !dlg->versionBox || m_bestJavaMajor <= 0) {
            return;
        }
        const auto cb = dlg->versionBox;
        if (cb.Items().Size() == 0 || cb.SelectedIndex() < 0) {
            return;
        }
        const std::string cur = winrt::to_string(
            winrt::unbox_value_or<hstring>(cb.SelectedItem(), hstring{}));
        if (minJavaForVersion(cur) <= m_bestJavaMajor) {
            UpdateJavaHint(dlg);
            return; // 已兼容
        }
        for (uint32_t i = 0; i < cb.Items().Size(); ++i) {
            const std::string v = winrt::to_string(
                winrt::unbox_value_or<hstring>(cb.Items().GetAt(i), hstring{}));
            if (minJavaForVersion(v) <= m_bestJavaMajor) {
                cb.SelectedIndex(static_cast<int>(i)); // 触发 SelectionChanged → 重新拉构建
                return;
            }
        }
        UpdateJavaHint(dlg);
    }

    void DownloadPage::ApplyCoreyunBuilds(const std::string& type, const json& builds)
    {
        // 崩溃现场还原(生产 veh-last.log):镜像构建回调在 UI 队列里执行,
        // 「导航到下载页」与「构建列表返回」竞态时,弹窗/面板已被替换,
        // 回调里的元素访问会抛 hresult_error 并终结进程(0xE06D7363)。
        // 因此整段按镜像源分段隔离:异常 → 状态文本 + 日志,界面保持可用。
        const std::string typeKey = ccgsl::sanitizeUiText(type, 32);
        ccgsl::ui::runUiAction("DownloadPage", "ApplyCoreyunBuilds", [this, &typeKey, &builds]() {
            ApplyCoreyunBuildsInner(typeKey, builds);
        }, [this](const std::wstring& msg) {
            try {
                if (auto dlg = m_coreDialog; dlg && dlg->statusTb) {
                    dlg->statusTb.Text(hstring(ccgsl::trs(L"获取构建列表失败: ") + msg));
                } else {
                    SourceStatus().Text(hstring(ccgsl::trs(L"获取构建列表失败: ") + msg));
                }
            } catch (...) {
            }
        });
    }

    void DownloadPage::ApplyCoreyunBuildsInner(const std::string& type, const json& builds)
    {
        // 取证埋点:创云镜像"构建列表"异步结果的 UI 侧渲染耗时。
        ccgsl::ui::ProbeScope probeApplyCoreyunBuildsInner(
            "download ApplyCoreyunBuildsInner(构建列表)");
        auto dlg = m_coreDialog;
        if (!dlg || !dlg->open || !dlg->buildsPanel || dlg->typeKey != type) {
            CCGSL_LOG_INFO("coreyun builds ignored: open="
                           + std::to_string(dlg && dlg->open) + " typeKey="
                           + (dlg ? dlg->typeKey : std::string("?")) + " got=" + type);
            return;
        }
        CCGSL_LOG_INFO("coreyun builds for " + type + ": "
                       + std::to_string(builds.is_array() ? builds.size() : 0));
        // 与 FastMirror 分支共用同一份渲染(F-463);这一分支多 url 与 size 后缀。
        // 构建标签/文件名/URL 都是镜像数据:净化后再进 UI,
        // size 允许为数字或数字字符串(jget 不会抛),非法值退化为空。
        std::vector<ccgsl::ui::BuildListEntry> entries;
        if (builds.is_array()) {
            for (const auto& b : builds) {
                if (!b.is_object()) {
                    continue;
                }
                ccgsl::ui::BuildListEntry e;
                e.label = ccgsl::ui::buildEntryLabel(
                    ccgsl::jget(b, "core_version", std::string()),
                    ccgsl::jget(b, "name", std::string("build")));
                e.sizeText = ccgsl::ui::buildSizeSuffix(
                    ccgsl::jget(b, "size", static_cast<long long>(0)));
                e.url = ccgsl::sanitizeUiText(ccgsl::jget(b, "url", std::string()), 512);
                // 保留原有的 file 净化调用(它的结果虽然不进 UI,但净化本身是
                // "不可信输入先过一遍"的一部分;行为与收敛前一致)。
                (void)ccgsl::sanitizeUiText(ccgsl::jget(b, "file", std::string()), 128);
                entries.push_back(std::move(e));
            }
        }
        const std::string coreName = dlg->coreName;
        const auto weak = get_weak();
        ccgsl::ui::renderBuildListInto(
            dlg->buildsPanel, dlg->statusTb, entries,
            [weak, coreName](const std::string& label, const std::string& url) {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
                // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
                if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    strong.get()->StartCoreDownload(coreName, label, url);
                }
            });
    }

    void DownloadPage::Enqueue(const std::string& url, const std::string& fileName,
                               const std::string& coreType, const std::string& mcVersion,
                               const std::string& buildLabel)
    {
        // 队列/渲染/启动任一环异常都不允许逃到 UI 回调之外。
        // 取证埋点:入队(写文件/建卡片/起下载)。
        ccgsl::ui::ProbeScope probeEnqueue("download Enqueue(入队)");
        ccgsl::ui::runUiAction("DownloadPage", "Enqueue", [this, &url, &fileName,
                                                           &coreType, &mcVersion, &buildLabel]() {
            if (url.empty()) {
                if (QueueList()) {
                    RenderQueue();
                }
                SourceStatus().Text(ccgsl::tr(L"缺少下载链接，无法开始下载。"));
                return;
            }
            QueueItem item;
            item.url = url;
            item.coreType = ccgsl::sanitizeUiText(coreType, 64);
            item.mcVersion = ccgsl::sanitizeUiText(mcVersion, 32);
            item.buildLabel = ccgsl::sanitizeUiText(buildLabel, 48);
            item.fileName = ccgsl::sanitizeFileName(fileName, 255, "download");
            item.state = ccgsl::ui::DownloadState::Waiting;
            m_queue.push_back(item);
            RenderQueue();
            ProcessQueue();
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(L"下载失败: " + msg));
            } catch (...) {
            }
        });
    }

    void DownloadPage::ProcessQueue()
    {
        // 取证埋点:队列推进(取下一个任务并启动下载)。
        ccgsl::ui::ProbeScope probeProcessQueue("download ProcessQueue(队列推进)");
        ccgsl::ui::runUiAction("DownloadPage", "ProcessQueue", [this]() {
            auto& task = ccgsl::CCGSLDownloadTask::instance();
            if (task.isDownloading()) {
                return;
            }
            for (auto& item : m_queue) {
                if (item.state == ccgsl::ui::DownloadState::Waiting) {
                    item.state = ccgsl::ui::DownloadState::Downloading;
                    const std::string dest = "CCGSL/Downloads/" + item.fileName;
                    std::error_code ec;
                    std::filesystem::create_directories("CCGSL/Downloads", ec);
                    if (ccgsl::fileExists(dest)) {
                        const std::string policy = ccgsl::CCGSLConfigManager::instance()
                                                       .value("Download", "saveSameFileException", "ask");
                        if (policy == "stop") {
                            item.state = ccgsl::ui::DownloadState::Error;
                            item.error = "同名文件已存在";
                            RenderQueue();
                            ProcessQueue();
                            return;
                        }
                    }
                    if (!task.start(item.url, dest)) {
                        // 起始失败(地址/目标为空)不能静默:留在队列里标明原因。
                        item.state = ccgsl::ui::DownloadState::Error;
                        item.error = "无法开始下载。请检查下载链接和保存位置。";
                        RenderQueue();
                        return;
                    }
                    RenderQueue();
                    return;
                }
            }
        });
    }

    void DownloadPage::RenderQueue()
    {
        ccgsl::ui::runUiAction("DownloadPage", "RenderQueue", [this]() {
            RenderQueueInner();
        });
    }

    void DownloadPage::RenderQueueInner()
    {
        // 取证埋点:下载队列列表重建(进度回调高频触发)。
        ccgsl::ui::ProbeScope probeRenderQueueInner("download RenderQueueInner(队列重建)", true);
        const auto& task = ccgsl::CCGSLDownloadTask::instance();
        const auto list = QueueList();
        if (!list) {
            return;
        }
        list.Children().Clear();
        for (const auto& item : m_queue) {
            StackPanel row;
            row.Orientation(Orientation::Vertical);
            row.Spacing(2);
            row.Margin(ThicknessHelper::FromLengths(0, 0, 0, 4));

            TextBlock nameTb;
            nameTb.Text(H(item.fileName));
            nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
            row.Children().Append(nameTb);

            // 状态文本 = 历史字面量(单一来源),逐字不变。
            std::wstring status = ccgsl::utf8ToWide(ccgsl::ui::downloadStateKey(item.state));
            if (item.state == ccgsl::ui::DownloadState::Downloading && task.isDownloading()) {
                const int64_t total = task.totalBytes();
                if (total > 0) {
                    status = L"下载中 " + std::to_wstring(static_cast<int>(task.progress() * 100)) + L"%";
                } else {
                    status = L"下载中 " + std::to_wstring(task.receivedBytes() / 1024 / 1024) + L" MB";
                }
            } else if (item.state == ccgsl::ui::DownloadState::Error && !item.error.empty()) {
                status = L"错误: " + ccgsl::utf8ToWide(item.error);
            }
            TextBlock statusTb;
            statusTb.Text(hstring(status));
            statusTb.FontSize(11);
            statusTb.Opacity(0.7);
            row.Children().Append(statusTb);

            if (item.state == ccgsl::ui::DownloadState::Downloading) {
                ProgressBar bar;
                bar.Height(4);
                if (task.totalBytes() > 0) {
                    bar.Value(task.progress() * 100);
                    bar.Maximum(100);
                } else {
                    bar.IsIndeterminate(true);
                }
                row.Children().Append(bar);
            }
            list.Children().Append(row);
        }
    }

    void DownloadPage::RecordsButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ccgsl::ui::runUiAction("DownloadPage", "RecordsButton_Click", [this]() {
            ShowRecordsDialog();
        });
    }

    void DownloadPage::ShowRecordsDialog()
    {
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(ccgsl::tr(L"下载记录")));
        dialog.PrimaryButtonText(ccgsl::tr(L"清空记录"));
        dialog.CloseButtonText(ccgsl::tr(L"关闭"));
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        ScrollViewer sv;
        sv.MaxHeight(400);
        StackPanel panel;
        panel.Spacing(6);
        bool any = false;
        for (const auto& item : m_queue) {
            if (!ccgsl::ui::isTerminalDownloadState(item.state)) {
                continue;
            }
            any = true;
            std::wstring line = ccgsl::utf8ToWide(item.fileName);
            if (item.state == ccgsl::ui::DownloadState::Finished) {
                line += L" — 完成";
            } else if (item.state == ccgsl::ui::DownloadState::Error) {
                line += L" — 错误: " + ccgsl::utf8ToWide(item.error);
            } else {
                line += L" — 已取消";
            }
            TextBlock tb;
            tb.Text(hstring(line));
            tb.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(tb);
        }
        if (!any) {
            TextBlock tb;
            tb.Text(ccgsl::tr(L"暂无下载记录。"));
            tb.Opacity(0.7);
            panel.Children().Append(tb);
        }
        sv.Content(panel);
        dialog.Content(sv);

        const auto show = [this, dialog]() -> winrt::fire_and_forget {
            // 闭包随函数返回销毁:首次挂起前拷贝到协程帧局部变量。
            ContentDialog dlg = dialog;
            try {
                // 弹窗走**唯一出口**(同根串行化;结果照旧交回来;失败照旧抛)。
                const auto result = co_await ccgsl::ui::showDialogQueued(dlg);
                if (result == ContentDialogResult::Primary) {
                    std::erase_if(m_queue, [](const QueueItem& item) {
                        return ccgsl::ui::isTerminalDownloadState(item.state);
                    });
                    RenderQueue();
                }
            } catch (...) {
            }
        };
        show();
    }

    void DownloadPage::CustomDownloadButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // XAML 点击回调:弹窗建立/内容装配整链隔离,异常不逃出回调边界。
        ccgsl::ui::runUiAction("DownloadPage", "CustomDownloadButton_Click", [this]() {
            ContentDialog dialog;
            ccgsl::ui::applyDialogTheme(dialog);
            dialog.Title(box_value(ccgsl::tr(L"自定义下载")));
            dialog.PrimaryButtonText(ccgsl::tr(L"下载"));
            dialog.CloseButtonText(ccgsl::tr(L"取消"));
            dialog.DefaultButton(ContentDialogButton::Primary);
            dialog.XamlRoot(XamlRoot());

            ccgsl::ui::applyDialogTheme(dialog);
            StackPanel panel;
            panel.Spacing(8);
            TextBox urlBox;
            urlBox.PlaceholderText(ccgsl::tr(L"输入下载链接"));
            panel.Children().Append(urlBox);
            dialog.Content(panel);

            // URL 必须在主按钮点击回调内读取:ShowAsync 恢复时弹窗内容已拆解,
            // 在恢复协程里触碰 urlBox 会访问已销毁对象导致闪退。
            dialog.PrimaryButtonClick([this, urlBox](ContentDialog const&,
                                                    ContentDialogButtonClickEventArgs const&) {
                try {
                    const std::string url = winrt::to_string(urlBox.Text());
                    if (!url.empty()) {
                        Enqueue(url, fileNameFromUrl(url));
                    }
                } catch (...) {
                }
            });
            ccgsl::ui::showDialogTotal(dialog);
        }, [this](const std::wstring& msg) {
            try {
                SourceStatus().Text(hstring(ccgsl::trs(L"自定义下载失败: ") + msg));
            } catch (...) {
            }
        });
    }

}
