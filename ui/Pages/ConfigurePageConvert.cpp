// ConfigurePageConvert.cpp - 整合包转服务端(CurseForge / Modrinth / MCBBS)。
//
// 从 ConfigurePage.xaml.cpp 按变化轴拆出(B10-6 / F-416):转换入口弹窗、转换任务
// 编排(任务条 + 完成回调 + 目录选择)、转换结果的服务器注册(改名 / 移动 / 落库)
// 只落在本文件。类声明 ConfigurePage.xaml.h 未改动。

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

    std::string ConfigurePage::SanitizeServerName(const std::string& name)
    {
        return ccgsl::sanitizeFileName(name, 40, "ModpackServer");
    }

    void ConfigurePage::ConvertGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        try {
            ContentDialog dialog;
            ccgsl::ui::applyDialogTheme(dialog);
            dialog.Title(box_value(ccgsl::tr(L"整合包转服务端")));
            dialog.PrimaryButtonText(ccgsl::tr(L"开始转换"));
            dialog.CloseButtonText(ccgsl::tr(L"取消"));
            dialog.DefaultButton(ContentDialogButton::Primary);
            dialog.XamlRoot(XamlRoot());

            ccgsl::ui::applyDialogTheme(dialog);
            StackPanel panel;
            panel.Spacing(10);
            panel.MinWidth(420);

            TextBlock tip;
            tip.Text(ccgsl::tr(L"选择 CurseForge / Modrinth / MCBBS 整合包(.zip / .mrpack),自动过滤客户端模组并生成可开服的服务端。"));
            tip.Opacity(0.75);
            tip.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(tip);

            TextBlock lbl1;
            lbl1.Text(ccgsl::tr(L"整合包文件"));
            lbl1.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
            panel.Children().Append(lbl1);

            TextBox pathBox;
            pathBox.PlaceholderText(ccgsl::tr(L"选择或输入 .zip / .mrpack 文件路径"));
            panel.Children().Append(pathBox);

            Button pickBtn;
            pickBtn.Content(box_value(ccgsl::tr(L"浏览…")));
            pickBtn.HorizontalAlignment(HorizontalAlignment::Left);
            pickBtn.Click([pathBox](auto&&, auto&&) {
                std::string path;
                if (ccgsl::pickOpenFile(
                        ccgsl::AppBus::instance().mainWindowHandle(),
                        path)) {
                    pathBox.Text(hstring(ccgsl::utf8ToWide(path)));
                }
            });
            panel.Children().Append(pickBtn);

            TextBlock lbl2;
            lbl2.Text(ccgsl::tr(L"服务器名称(可选)"));
            lbl2.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
            panel.Children().Append(lbl2);

            TextBox nameBox;
            nameBox.PlaceholderText(ccgsl::tr(L"留空则使用整合包名称"));
            panel.Children().Append(nameBox);

            TextBlock credit;
            credit.Text(ccgsl::tr(L"内置转换引擎在本机完成,支持 CurseForge / Modrinth 整合包格式。"));
            credit.FontSize(11);
            credit.Opacity(0.6);
            credit.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(credit);

            dialog.Content(panel);

            const auto weak = get_weak();
            dialog.PrimaryButtonClick([pathBox, nameBox, weak](ContentDialog const&,
                                                               ContentDialogButtonClickEventArgs const& args) {
                const std::string path = winrt::to_string(pathBox.Text());
                const std::string low = ccgsl::toLower(path);
                if (path.empty() || !(ccgsl::endsWith(low, ".zip")
                                      || ccgsl::endsWith(low, ".mrpack"))) {
                    args.Cancel(true);
                    return;
                }
                if (!ccgsl::fileExists(path)) {
                    args.Cancel(true);
                    return;
                }
                const std::string name = winrt::to_string(nameBox.Text());
                if (const auto strong = weak.get()) {
                    // 延迟到弹窗完全关闭后再启动转换:同一 XamlRoot 不能同时
                    // 存在两个 ContentDialog(设置弹窗未关时进度弹窗会被吞)。
                    strong.get()->m_pendingStartPath = path;
                    strong.get()->m_pendingStartName = name;
                    strong.get()->m_startRequested = true;
                }
            });
            dialog.Closed([weak](ContentDialog const&, ContentDialogClosedEventArgs const&) {
                if (const auto strong = weak.get()) {
                    if (strong->m_startRequested) {
                        strong->m_startRequested = false;
                        const std::string path = strong->m_pendingStartPath;
                        const std::string name = strong->m_pendingStartName;
                        strong->m_pendingStartPath.clear();
                        strong->m_pendingStartName.clear();
                        strong->StartConvert(path, name);
                    }
                }
            });
            ccgsl::ui::showDialogTotal(dialog);
        } catch (...) {
        }
    }

    void ConfigurePage::StartConvert(const std::string& zipPath, const std::string& desiredName)
    {
        auto& svc = ccgsl::CCGSLModpackConverter::instance();
        if (svc.active()) {
            ShowConvertResult(ccgsl::trs(L"正在转换另一个整合包。请等待转换完成后再试。"));
            return;
        }
        m_pendingConvertName = desiredName.empty() ? std::string() : SanitizeServerName(desiredName);
        const std::string taskId = ccgsl::AppBus::instance().beginTask(
            "convert", "整合包转服务端", m_pendingConvertName);

        // 完成回调独立于进度弹窗与页面存活:点「后台运行」或切页后照常收尾。
        const auto weak = get_weak();
        const std::string pendingName = m_pendingConvertName;
        svc.setFinishCallback([weak, taskId, pendingName](bool ok, const std::string& err) {
            ccgsl::AppBus::instance().dispatch([weak, taskId, pendingName, ok, err]() {
                if (!taskId.empty()) {
                    ccgsl::AppBus::instance().endTask(taskId);
                }
                if (ok) {
                    const auto onDone = [weak](const std::wstring& message) {
                        if (const auto strong = weak.get()) {
                            strong->ShowConvertResult(message);
                        } else {
                            ccgsl::AppBus::instance().showGlobalDialog(L"提示", message);
                        }
                    };
                    const auto doRegister = [pendingName, onDone]() {
                        RegisterConvertedServerImpl(pendingName, onDone);
                    };
                    if (const auto strong = weak.get()) {
                        // 转换状态弹窗刚自动关闭;延后一个队列周期再弹目录选择,
                        // 避免同一 XamlRoot 同时存在两个 ContentDialog。
                        ccgsl::AppBus::instance().dispatch([strong, doRegister]() {
                            try {
                                ccgsl::ui::ensureServerDirChosen(
                                    strong->XamlRoot(), [doRegister](bool proceed) {
                                        if (proceed) {
                                            doRegister();
                                        } else {
                                            ccgsl::AppBus::instance().showGlobalDialog(
                                                ccgsl::trs(L"提示"), ccgsl::trs(L"已取消转换。未选择服务器安装目录。"));
                                        }
                                    });
                            } catch (...) {
                                doRegister();
                            }
                        });
                    } else {
                        doRegister();
                    }
                } else {
                    const std::wstring message = ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"转换失败: ")) + err);
                    if (const auto strong = weak.get()) {
                        strong->ShowConvertResult(message);
                    } else {
                        ccgsl::AppBus::instance().showGlobalDialog(L"提示", message);
                    }
                }
            });
        });

        (void)desiredName; // 目标名称由整合包清单决定(见 CCGSLModpackConverter.h)
        svc.startConversion(zipPath);
        ShowConvertStatusDialog();
    }

    void ConfigurePage::ShowConvertStatusDialog()
    {
        ccgsl::ui::showConvertStatusDialog(XamlRoot());
    }

    void ConfigurePage::ShowConvertResult(const std::wstring& message)
    {
        try {
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(ccgsl::tr(L"提示")));
            dlg.Content(box_value(hstring(message)));
            dlg.CloseButtonText(ccgsl::tr(L"确定"));
            dlg.XamlRoot(XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
        }
    }

    void ConfigurePage::RegisterConvertedServerImpl(const std::string& pendingName,
                                                    const std::function<void(const std::wstring&)>& onDone)
    {
        auto& svc = ccgsl::CCGSLModpackConverter::instance();
        const std::string installPath = svc.installPath();
        const std::string modpackName = svc.modpackName();
        std::string loader = svc.loaderType();
        const std::string mcVersion = svc.mcVersion();
        const std::string loaderVersion = svc.loaderVersion();
        if (loader == "fabric-loader") {
            loader = "fabric";
        }
        std::string name = pendingName;
        if (name.empty()) {
            name = SanitizeServerName(modpackName);
        }
        CCGSL_LOG_INFO("注册转换服务器: installPath=" + installPath + " name=" + name);
        std::string javaExe;
        for (const auto& cand : ccgsl::CCGSLJavaDetector::candidates()) {
            std::string dir = ccgsl::trim(cand);
            while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
                dir.pop_back();
            }
            const std::string exe = dir + "/bin/java.exe";
            if (ccgsl::fileExists(exe)) {
                javaExe = exe;
                break;
            }
        }
        ccgsl::AppBus::instance().runWorker([installPath, name, loader, mcVersion, loaderVersion, javaExe, onDone]() {
            std::wstring message;
            try {
                std::string finalName = name;
                int suffix = 1;
                while (ccgsl::CCGSLServerManager::instance().serverExists(finalName)) {
                    finalName = name + "_" + std::to_string(suffix++);
                }
                // 安装目录一律 UTF-8 → 宽(std::filesystem 会把窄串按 CP_ACP/GBK
                // 解释):中文/空格/emoji 的安装目录会让 rename/create_directories
                // 乱码或直接抛 1113,表现为"移动服务端文件失败,请手动移动"。
                const std::string destDir = ccgsl::serverRootDir() + "/" + finalName;
                std::error_code ec;
                std::filesystem::rename(ccgsl::fsPath(installPath), ccgsl::fsPath(destDir), ec);
                if (ec) {
                    ec.clear();
                    std::filesystem::create_directories(ccgsl::fsPath(destDir), ec);
                    if (ec || !ccgsl::copyPath(installPath, destDir)) {
                        message = L"移动服务端文件失败,请手动移动: " + ccgsl::utf8ToWide(installPath);
                        ccgsl::AppBus::instance().fireServersChanged();
                        ccgsl::AppBus::instance().dispatch([onDone, message]() {
                            if (onDone) {
                                onDone(message);
                            }
                        });
                        return;
                    }
                }
                const json input = ccgsl::buildServerInputJson(
                    finalName, javaExe, ccgsl::kFormMemoryMinDefaultMb,
                    ccgsl::kFormMemoryMaxDefaultMb, ccgsl::kDefaultMemoryUnit, json::array(),
                    "utf-8", "utf-8", "Grass.png", loader, "run.bat",
                    json{{"mc_version", mcVersion}, {"loader", loader},
                         {"loader_version", loaderVersion}});
                const std::string err = ccgsl::CCGSLServerManager::instance().createServer(
                    input, "", true);
                if (!err.empty()) {
                    message = L"服务器注册失败: " + ccgsl::utf8ToWide(err);
                } else {
                    message = L"转换完成!服务器「" + ccgsl::utf8ToWide(finalName)
                              + L"」已加入管理列表,可直接启动。";
                }
            } catch (const std::exception& e) {
                message = L"服务器注册异常: " + ccgsl::utf8ToWide(e.what());
            } catch (...) {
                message = L"服务器注册异常(未知错误)";
            }
            ccgsl::AppBus::instance().fireServersChanged();
            ccgsl::AppBus::instance().dispatch([onDone, message]() {
                if (onDone) {
                    onDone(message);
                }
            });
        });
    }
}
