#include "pch.h"
#include "SettingsPage.xaml.h"
#if __has_include("SettingsPage.g.cpp")
#include "SettingsPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLStartupController.h"
#include "core/CCGSLSystemInfo.h"
#include "core/CCGSLAiClient.h"
#include "core/CCGSLUpdateService.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include "nlohmann/json.hpp"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#include <winternl.h>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "SettingsPageDetail.h"

    SettingsPage::SettingsPage()
    {
        InitializeComponent();

        // AI test result callback (fired from a background thread).
        ccgsl::CCGSLAiClient::instance().setTestFinishedCallback([weak = get_weak()](uint64_t generation, bool ok, const std::string& err) {
            ccgsl::AppBus::instance().dispatch([weak, generation, ok, err]() {
                if (!ccgsl::CCGSLAiClient::instance().isTestCurrent(generation)) return;
                const auto self = weak.get();
                if (!self) return;
                if (ok) {
                    self->m_aiStatus.Text(ccgsl::tr(L"连接成功"));
                } else {
                    self->m_aiStatus.Text(ccgsl::tr(L"连接失败: ") + H(err));
                }
            });
        });

        // Update check result callback → 关于卡片内联状态(无弹窗)。
        ccgsl::CCGSLUpdateService::instance().setUpdateCheckedCallback(
            [weak = get_weak()](bool hasUpdate, const std::string& latest, const std::string& current,
                   const std::string& url, const std::string& error) {
                ccgsl::AppBus::instance().dispatch([weak, hasUpdate, latest, current, url, error]() {
                    const auto self = weak.get();
                    if (!self) return;
                    try {
                        if (self->m_updateStatus) {
                            if (!error.empty()) {
                                self->m_updateStatus.Text(
                                    ccgsl::tr(L"检查更新失败: ") + H(error));
                            } else if (hasUpdate) {
                                self->m_updateStatus.Text(
                                    ccgsl::tr(L"发现新版本 ") + H(latest) + ccgsl::tr(L"(当前 ")
                                    + H(current) + ccgsl::tr(L")。更新会保留你的服务器、配置与 AI 设置。"));
                            } else {
                                self->m_updateStatus.Text(
                                    ccgsl::tr(L"已是最新版本(当前 ") + H(current) + ccgsl::tr(L")。"));
                            }
                        }
                        if (self->m_updateNowBtn) {
                            if (self->m_updateNowClickToken.value) {
                                self->m_updateNowBtn.Click(self->m_updateNowClickToken);
                                self->m_updateNowClickToken = {};
                            }
                            self->m_updateNowBtn.Visibility(
                                hasUpdate && error.empty() && !url.empty()
                                    ? Visibility::Visible : Visibility::Collapsed);
                            if (hasUpdate && error.empty() && !url.empty()) {
                                self->m_updateNowClickToken = self->m_updateNowBtn.Click([weak, latest, url](auto&&, auto&&) {
                                    if (const auto strong = weak.get()) {
                                        strong.get()->StartUpdate(latest, url);
                                    }
                                });
                            }
                        }
                    } catch (...) {
                    }
                });
            });

        BuildSettings();
    }

    // 下载并应用更新(设置页内联进度条;完成后启动更新器并退出重启)。
    void SettingsPage::StartUpdate(const std::string& version, const std::string& url)
    {
        try {
            if (ccgsl::CCGSLUpdateService::instance().anyServerRunning()) {
                if (m_updateStatus) {
                    m_updateStatus.Text(ccgsl::tr(L"有服务器正在运行,请先停止所有服务器再更新。"));
                }
                return;
            }
        } catch (...) {
        }
        try {
            if (m_updateBar) {
                m_updateBar.Visibility(Visibility::Visible);
                m_updateBar.Value(0);
            }
            if (m_updateNowBtn) {
                m_updateNowBtn.Visibility(Visibility::Collapsed);
            }
            if (m_checkUpdateBtn) {
                m_checkUpdateBtn.IsEnabled(false);
            }
            if (m_updateStatus) {
                m_updateStatus.Text(ccgsl::tr(L"正在下载更新包…"));
            }
        } catch (...) {
        }

        const auto weak = get_weak();
        ccgsl::CCGSLUpdateService::instance().applyUpdate(
            version, url,
            [weak](const std::string& phase, int percent, const std::string& detail) {
                ccgsl::AppBus::instance().dispatch([weak, phase, percent, detail]() {
                    if (const auto strong = weak.get()) {
                        try {
                            if (strong->m_updateBar) {
                                if (phase == "extract" || phase == "done") {
                                    strong->m_updateBar.Value(100);
                                } else if (percent >= 0 && percent <= 100) {
                                    strong->m_updateBar.Value(percent);
                                }
                            }
                            if (strong->m_updateStatus) {
                                strong->m_updateStatus.Text(hstring(ccgsl::utf8ToWide(detail)));
                            }
                        } catch (...) {
                        }
                    }
                });
            },
            [weak](bool ok, const std::string& stagingOrErr) {
                if (ok) {
                    // 更新包就绪:退出进程,退出前主窗口启动 CCGSLUpdater.exe。
                    ccgsl::AppBus::instance().setPendingUpdateBat(stagingOrErr);
                    ccgsl::AppBus::instance().requestQuit();
                } else {
                    ccgsl::AppBus::instance().dispatch([weak, stagingOrErr]() {
                        if (const auto strong = weak.get()) {
                            try {
                                if (strong->m_updateStatus) {
                                    strong->m_updateStatus.Text(
                                        ccgsl::tr(L"更新失败: ") + H(stagingOrErr));
                                }
                                if (strong->m_updateNowBtn) {
                                    strong->m_updateNowBtn.Visibility(Visibility::Visible);
                                }
                                if (strong->m_checkUpdateBtn) {
                                    strong->m_checkUpdateBtn.IsEnabled(true);
                                }
                            } catch (...) {
                            }
                        }
                    });
                }
            });
    }

    SettingsPage::~SettingsPage()
    {
        // Both singleton callbacks keep only weak references. A newer page may
        // already own the subscription; this old destructor must not clear it.
    }

    // F-600 卡片构建上下文:外壳(标题 + 卡片 + 行容器)的三步仪式只在这里一份。
    // 语句顺序与改前逐字一致:先写标题、再建卡、返回行容器;卡片由调用方在填完行
    // 之后 commit() 挂进 root。
    StackPanel SettingsPage::CardHost::begin(const wchar_t* title)
    {
        TextBlock hdr;
        hdr.Text(ccgsl::tr(title));
        hdr.FontSize(18);
        hdr.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        root.Children().Append(hdr);
        card = makeCard(*page);
        return cardRows(card);
    }

    void SettingsPage::CardHost::commit()
    {
        root.Children().Append(card);
    }

    void SettingsPage::BuildSettings()
    {
        CardHost host;
        host.root = RootPanel();
        host.page = this;

        buildServerSettingsCard(host);
        buildModpackConverterCard(host);
        buildNewServerSettingsCard(host);
        buildDownloadSettingsCard(host);
        buildConsoleSettingsCard(host);
        buildSteamSettingsCard(host);
        buildMcpCard(host);
        buildAiDirectCard(host);
        buildProgramSettingsCard(host);
        buildAboutCard(host);
    }
}
