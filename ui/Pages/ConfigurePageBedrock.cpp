#include "pch.h"
#include "ConfigurePage.xaml.h"
#if __has_include("ConfigurePage.g.cpp")
#include "ConfigurePage.g.cpp"
#endif

#include "core/CCGSLBedrock.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/ServerDirPrompt.h"

#include <filesystem>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
    void ConfigurePage::BedrockGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowMode("bedrock");
    }

    void ConfigurePage::BedrockRefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        BedrockStatusText().Text(ccgsl::tr(L"正在获取基岩版版本列表…"));
        RefreshBedrockVersions();
    }

    // 后台拉取版本列表(缓存 24h,失败回退内置清单),回 UI 线程填下拉框。
    void ConfigurePage::RefreshBedrockVersions()
    {
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak]() {
            const nlohmann::json vl = ccgsl::bedrockVersionList();
            std::vector<std::string> vers;
            for (const auto& v : vl.value("versions", nlohmann::json::array())) {
                if (v.is_string()) {
                    vers.push_back(v.get<std::string>());
                }
            }
            ccgsl::AppBus::instance().dispatch([weak, vers, vl]() {
                if (const auto strong = weak.get()) {
                    strong->m_bedrockVersions = vers;
                    strong->BedrockVersionBox().Items().Clear();
                    for (const auto& v : vers) {
                        strong->BedrockVersionBox().Items().Append(
                            box_value(ccgsl::utf8ToWide(v)));
                    }
                    if (!vers.empty()) {
                        strong->BedrockVersionBox().SelectedIndex(0);
                        // #7 本地基岩版服务端包:版本列表就绪后自动选中对应版本。
                        if (!strong->m_bedrockLocalVersion.empty()) {
                            for (size_t i = 0; i < vers.size(); ++i) {
                                if (vers[i] == strong->m_bedrockLocalVersion) {
                                    strong->BedrockVersionBox().SelectedIndex(
                                        static_cast<int32_t>(i));
                                    break;
                                }
                            }
                        }
                    }
                    const std::string src = vl.value("source", "?");
                    strong->BedrockStatusText().Text(hstring(
                        ccgsl::trs(L"版本列表已更新(") + ccgsl::utf8ToWide(src) + ccgsl::trs(L",共 ")
                        + std::to_wstring(vers.size()) + ccgsl::trs(L" 个版本)")));
                }
            });
        });
    }

    void ConfigurePage::BedrockCreateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        CreateBedrock();
    }

    void ConfigurePage::CreateBedrock()
    {
        if (m_bedrockCreating) {
            return;
        }
        const std::string name = ccgsl::trim(winrt::to_string(BedrockNameBox().Text()));
        if (name.empty()) {
            BedrockStatusText().Text(ccgsl::tr(L"请填写服务器名称"));
            return;
        }
        if (ccgsl::hasIllegalFileNameChars(name)) {
            BedrockStatusText().Text(ccgsl::tr(L"服务器名称不能包含 \\ / : * ? \" < > | 字符"));
            return;
        }
        if (ccgsl::CCGSLServerManager::instance().serverExists(name)) {
            BedrockStatusText().Text(ccgsl::tr(L"该服务器名称已被使用，请输入其他名称。"));
            return;
        }
        // 镜像源选择(默认创云镜像);本地包免下载时仅保留记录,不参与下载。
        std::string source = "coreyun";
        const auto mirrorItem =
            BedrockMirrorBox().SelectedItem().try_as<ComboBoxItem>();
        if (mirrorItem) {
            const std::string tag = winrt::to_string(
                winrt::unbox_value_or<hstring>(mirrorItem.Tag(), hstring{}));
            if (tag == "official") {
                source = "official";
            }
        }
        // #7 本地基岩版服务端包优先(免下载);版本取文件名解析结果,
        // 解析失败时退回下拉框选择。
        const bool useLocal =
            !m_bedrockLocalZip.empty() && ccgsl::fileExists(m_bedrockLocalZip);
        std::string version;
        if (useLocal) {
            version = m_bedrockLocalVersion;
        }
        const int sel = BedrockVersionBox().SelectedIndex();
        if (version.empty() && sel >= 0 && static_cast<size_t>(sel) < m_bedrockVersions.size()) {
            version = m_bedrockVersions[sel];
        }
        if (version.empty()) {
            BedrockStatusText().Text(
                ccgsl::tr(L"无法识别基岩版版本。请选择「刷新版本」后重新选择版本，或重新选择服务端压缩包。"));
            return;
        }
        if (!useLocal) {
            ccgsl::CCGSLConfigManager::instance().setString("Bedrock", "downloadSource", source);
        }
        const std::wstring srcLabel =
            source == "official" ? ccgsl::trs(L"Minecraft 官方") : ccgsl::trs(L"创云镜像");
        const std::string localZip = useLocal ? m_bedrockLocalZip : std::string();
        const auto weak = get_weak();
        ccgsl::ui::ensureServerDirChosen(
            XamlRoot(), [this, weak, name, version, source, useLocal, localZip, srcLabel](
                            bool proceed) {
                if (!proceed) {
                    if (const auto strong = weak.get()) {
                        strong->BedrockStatusText().Text(ccgsl::tr(L"已取消创建服务器。"));
                    }
                    return;
                }
                if (const auto strong = weak.get()) {
                    if (strong->m_bedrockCreating) {
                        return; // 连点防护:已有创建在进行
                    }
                    strong->m_bedrockCreating = true;
                    strong->BedrockCreateButton().IsEnabled(false);
                    strong->BedrockStatusText().Text(
                        useLocal ? ccgsl::trs(L"正在从本地服务端压缩包安装…")
                                 : ccgsl::trs(L"正在从") + srcLabel
                                       + ccgsl::trs(L"下载 BDS 服务端(约 95MB,视网速需数分钟)…"));
                }
                ccgsl::AppBus::instance().runWorker(
                    [weak, name, version, source, useLocal, localZip]() {
            std::wstring fail;
            const auto report = [&](const std::wstring& msg) {
                ccgsl::AppBus::instance().dispatch([weak, msg, ok = fail.empty()]() {
                    if (const auto strong = weak.get()) {
                        strong->m_bedrockCreating = false;
                        strong->BedrockCreateButton().IsEnabled(true);
                        strong->BedrockStatusText().Text(hstring(msg));
                        if (ok) {
                            ccgsl::AppBus::instance().requestNav("manager");
                        }
                    }
                });
            };
            try {
                std::string zipPath;
                if (useLocal) {
                    zipPath = localZip;
                } else {
                    const nlohmann::json dl = ccgsl::bedrockDownload(version, source);
                    if (!dl.value("ok", false)) {
                        fail = ccgsl::utf8ToWide(
                            "下载失败: " + std::string(dl.value("error", "未知错误")));
                        report(fail);
                        return;
                    }
                    zipPath = std::string(dl.value("path", ""));
                }
                const std::string dir = ccgsl::serverRootDir() + "/" + name;
                std::error_code ec;
                std::filesystem::create_directories(
                    std::filesystem::path(ccgsl::utf8ToWide(dir)), ec);
                const ccgsl::ZipExtractResult zr = ccgsl::extractZip(zipPath, dir);
                if (!zr.ok) {
                    fail = ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"解压失败: ")) + zr.error);
                    report(fail);
                    return;
                }
                ccgsl::writeFile(dir + "/server.properties", ccgsl::bedrockDefaultProperties());
                nlohmann::json input = ccgsl::buildServerInputJson(
                    name, "", ccgsl::kMemoryUseDefaultSentinel, ccgsl::kMemoryUseDefaultSentinel,
                    ccgsl::kDefaultMemoryUnit, nlohmann::json::array(), "utf-8",
                    "follow", "Bedrock_Edition_icon_2.png", "bedrock",
                    "bedrock_server.exe",
                    nlohmann::json{{"bedrock_version", version},
                                   {"stop_commands", nlohmann::json::array({"stop"})},
                                   {"stop_method", "stdin"}});
                const std::string err =
                    ccgsl::CCGSLServerManager::instance().createServer(input, "", false);
                if (!err.empty()) {
                    fail = ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"创建失败: ")) + err);
                    report(fail);
                    return;
                }
                CCGSL_LOG_INFO("bedrock server created: " + name + " v" + version);
                report(L"创建成功!基岩版服务器 " + ccgsl::utf8ToWide(name) + L" 已就绪。");
            } catch (const std::exception& e) {
                fail = ccgsl::utf8ToWide(std::string("创建异常: ") + e.what());
                report(fail);
            } catch (...) {
                fail = L"创建异常(未知错误)";
                report(fail);
            }
                    });
            });
    }
}
