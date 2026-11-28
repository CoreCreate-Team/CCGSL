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
#include "ui/Pages/CoreBuildResponseGate.h"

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

    DownloadPage::DownloadPage()
    {
        // 取证埋点(临时):本页进入后进程会被 fail-fast 终结,而 VEH/terminate/
        // 未处理异常过滤器/XAML UnhandledException 全部被绕过 —— 唯一可用证据
        // 就是普通日志的最后一条。以下行的统一前缀为 probe:,定位完成后可整体删除。
        CCGSL_LOG_INFO("probe: download ctor enter");
        InitializeComponent();
        CCGSL_LOG_INFO("probe: download InitializeComponent done");
        auto& api = ccgsl::CCGSLDownloadApi::instance();

        api.setFastMirrorCoresCallback([weak = get_weak()](const json& cores) {
                        ccgsl::AppBus::instance().dispatch([weak, cores]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    strong.get()->m_cores = cores;
                    strong.get()->BuildCoreCards(cores);
                }
            });
        });

        api.setFastMirrorBuildsCallback([weak = get_weak()](const ccgsl::CoreTarget& target,
                                              const json& builds) {
                        ccgsl::AppBus::instance().dispatch(
                            [weak, target, builds]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    auto* page = strong.get();
                    const auto dlg = page->m_coreDialog;
                    if (!dlg || !dlg->versionBox || dlg->versionBox.SelectedIndex() < 0) return;
                    const ccgsl::ui::CoreBuildResponseView view{
                        dlg->open, page->currentSource(), dlg->coreName,
                        winrt::to_string(winrt::unbox_value_or<hstring>(dlg->versionBox.SelectedItem(), hstring{})),
                        page->m_dialogVersion};
                    if (!ccgsl::ui::shouldApplyCoreBuildResponse(view, "FastMirror", target)) return;
                    page->ApplyCoreBuilds(target.coreType, builds);
                }
            });
        });

        // 创云镜像:核心列表 / 版本 / 构建。
        api.setCoreyunCoresCallback([weak = get_weak()](const json& cores) {
                        ccgsl::AppBus::instance().dispatch([weak, cores]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    strong.get()->m_cores = cores;
                    strong.get()->BuildCoreCards(cores);
                }
            });
        });
        api.setCoreyunVersionsCallback([weak = get_weak()](const std::string& type, const json& versions) {
                        ccgsl::AppBus::instance().dispatch([weak, type, versions]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    strong.get()->ApplyCoreyunVersions(type, versions);
                }
            });
        });
        api.setCoreyunBuildsCallback([weak = get_weak()](const ccgsl::CoreTarget& target,
                                            const json& builds) {
                        ccgsl::AppBus::instance().dispatch(
                            [weak, target, builds]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    auto* page = strong.get();
                    const auto dlg = page->m_coreDialog;
                    if (!dlg || !dlg->versionBox || dlg->versionBox.SelectedIndex() < 0) return;
                    const ccgsl::ui::CoreBuildResponseView view{
                        dlg->open, page->currentSource(), dlg->typeKey,
                        winrt::to_string(winrt::unbox_value_or<hstring>(dlg->versionBox.SelectedItem(), hstring{})),
                        page->m_dialogVersion};
                    if (!ccgsl::ui::shouldApplyCoreBuildResponse(view, "CoreYun", target)) return;
                    page->ApplyCoreyunBuilds(target.coreType, builds);
                }
            });
        });

        api.setApiErrorCallback([weak = get_weak()](const std::string&, const std::string& error) {
                        ccgsl::AppBus::instance().dispatch([weak, error]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    strong.get()->SourceStatus().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"加载失败: ")) + error));
                    if (auto dlg = strong.get()->m_coreDialog; dlg && dlg->open && dlg->statusTb) {
                        dlg->statusTb.Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"加载失败: ")) + error));
                    }
                }
            });
        });

        auto& task = ccgsl::CCGSLDownloadTask::instance();
        task.setProgressCallback([weak = get_weak()](int64_t, int64_t) {
                        ccgsl::AppBus::instance().dispatch([weak]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    strong.get()->RenderQueue();
                }
            });
        });
        task.setFinishedCallback([weak = get_weak()](bool ok, const std::string& error) {
                        ccgsl::AppBus::instance().dispatch([weak, ok, error]() {
                // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                    strong.get()->OnDownloadFinished(ok, error);
                }
            });
        });

        {
            auto& cfg = ccgsl::CCGSLConfigManager::instance();
            const std::string migrated = cfg.value("Download", "sourceMigratedToCoreyun", "0");
            if (migrated != "1") {
                cfg.setValue("Download", "downloadSource", "CoreYun");
                cfg.setValue("Download", "sourceMigratedToCoreyun", "1");
            }
        }
        // 初始化镜像源下拉框(与设置页共用 Download.downloadSource 配置)。
        m_suppressSourceEvent = true;
        {
            const std::string src = currentSource();
            const auto box = SourceBox();
            for (const auto& item : box.Items()) {
                const auto cbi = item.try_as<ComboBoxItem>();
                if (!cbi) {
                    continue;
                }
                const std::string tag = winrt::to_string(
                    winrt::unbox_value_or<hstring>(cbi.Tag(), hstring{}));
                if (tag == src) {
                    box.SelectedItem(item);
                    break;
                }
            }
        }
        m_suppressSourceEvent = false;

        CCGSL_LOG_INFO("probe: download callbacks registered");
        // 重活**不进构造函数**(懒加载)。
        //
        // 构造函数跑在 ContentFrame().Content(...) 的同步点上;高速切页时
        // 「建完立刻被销毁」是常态。在构造里铺骨架、读已下载核心清单、发起首次
        // 网络拉取、再起一次全盘 Java 探测,等于给一个马上就要销毁的页面启动
        // 一整串异步工作 —— 它们落地时页面早就没了(实测:这条链正是
        // 0xC000027B fail-fast 闪退的温床,见 ui/CardUtils.h 的 DecodeAliveGate)。
        // 改成:进入可视树(Loaded)之后再启动,且启动前再确认页面还活着;
        // 建完就被切走的页面(从未 Loaded)一次重活都不做。
        Loaded([weak = get_weak()](IInspectable const&, RoutedEventArgs const&) {
            const auto strong = weak.get();
            if (!strong || !strong->uiAlive()) {
                return; // 已经不在了:什么都不启动
            }
            strong->StartInitialLoad();
        });
    }

    // 首次进入可视树的初始化(懒加载落点)。幂等:Loaded 可能因重新挂载再次触发。
    void DownloadPage::StartInitialLoad()
    {
        if (m_initialLoadStarted) {
            return;
        }
        m_initialLoadStarted = true;
        CCGSL_LOG_INFO("probe: download page Loaded (已进入可视树)");
        // 后台探测已安装 Java 的最高大版本:核心版本对话框据此自动选择
        // 兼容版本(26.x 核心需要 Java 25,盲目选最新版会导致无法启动)。
        {
            const auto weak = get_weak();
            ccgsl::AppBus::instance().runWorker([weak]() {
                int best = -1;
                try {
                    const json arr = ccgsl::CCGSLJavaDetector::detect();
                    if (arr.is_array()) {
                        for (const auto& j : arr) {
                            if (!j.is_object()) {
                                continue;
                            }
                            best = (std::max)(best, javaMajorOf(ccgsl::jget(j, "version", std::string())));
                        }
                    }
                } catch (...) {
                }
                ccgsl::AppBus::instance().dispatch([weak, best]() {
                    // 页面可能已被导航切走(对象还活着但脱离视觉树):先判存活再碰元素,
            // 否则 XAML 会抛 E_UNEXPECTED,逃出去就是 fail-fast 闪退。
            if (const auto strong = weak.get(); strong && strong.get()->uiAlive()) {
                        strong.get()->m_bestJavaMajor = best;
                        strong.get()->ReapplyJavaCompatibleVersion();
                    }
                });
            });
        }
        RefreshSource();
        CCGSL_LOG_INFO("probe: download RefreshSource done");
        BuildDownloadedCards();
        CCGSL_LOG_INFO("probe: download BuildDownloadedCards done (first load)");
    }

    DownloadPage::~DownloadPage()
    {
        // 取证埋点(临时):本页注册的是全局单例回调([this] 捕获)。析构会把这些
        // 回调清空 —— 若析构发生在「新页面构造之后」,就会把新页面的注册一起清掉。
        // 这一行用来看清「旧页析构」相对「新页构造」的先后与是否贴近崩溃时刻。
        // 先置"已销毁":回调可能正在队列里(已经被 dispatch 出去),它们醒来时
        // 必须先看到这个标志,不能再碰已经脱离视觉树的元素 —— 那正是
        // E_UNEXPECTED(fail-fast 闪退)的来源。
        m_disposed.store(true);
        CCGSL_LOG_INFO("probe: download dtor enter (m_disposed=true)");
        // 刻意**不**在这里清空单例回调:WinUI 可能在新页面构造之后才析构旧页面,
        // 清空会把新页面刚注册的回调一起清掉(回调丢失、界面不更新);而旧页面
        // 的回调本身已经被 m_disposed + get_weak() 双重挡住,留着是安全的。
        // 新页面构造时会覆盖这些回调(见构造函数)。
    }

}
