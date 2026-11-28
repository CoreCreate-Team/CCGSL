// ServerOverviewPageBackup.cpp - 备份与本机文件操作(存档备份 / 整服备份 / 启动脚本生成)。
//
// 从 ServerOverviewPage.xaml.cpp 按变更轴拆出(B10-11 / F-575):备份范围与压缩、
// 打开服务器目录、run 脚本生成只落在本文件。类声明 ServerOverviewPage.xaml.h 未改动。

#include "pch.h"
#include "ServerOverviewPage.xaml.h"
#if __has_include("ServerOverviewPage.g.cpp")
#include "ServerOverviewPage.g.cpp"
#endif

#include "core/CCGSLBackupFilter.h"
#include "core/CCGSLCloudAccount.h"
#include "core/CCGSLBackupContentStore.h" // §B8.6 第三行:读该服务器同一份选择
#include "core/CCGSLBackupTreeScan.h"     // worldDirsForServer
#include "core/CCGSLCloudBackup.h"
#include "core/CCGSLCloudConfig.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLFolderImport.h" // serverConfigHasMcFeatures:概览页归属判定
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLRconClient.h"
#include "core/CCGSLResourceMonitor.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLSteamEgg.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/Pages/CloudUploadModeDialog.h"

#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.Input.h>

#include <filesystem>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <functional>
#include <iomanip>
#include <map>
#include <memory>
#include <sstream>
#include <type_traits>
#include <utility>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Shapes;

namespace winrt::CCGSL::implementation
{
#include "ServerOverviewPageDetail.h"
#include "CloudUiHelpers.h" // 云备份文案/数值映射(与「云存档」页共用一份)

    void ServerOverviewPage::OpenFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const auto snapshot = ownerSnapshot();
        auto lease = snapshot.acquireLease();
        if (!lease) return;
        ccgsl::openLocalFile(ccgsl::CCGSLServerManager::instance().serverDir(snapshot.name));
    }

    void ServerOverviewPage::BackupSavesButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        BackupSaves();
    }

    void ServerOverviewPage::BackupServerButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        BackupServer();
    }

    void ServerOverviewPage::GenRunScriptButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        GenRunScript();
    }

    void ServerOverviewPage::BackupServer()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        std::string outPath;
        if (!ccgsl::pickSaveFile(
                ccgsl::AppBus::instance().mainWindowHandle(),
                name + "_backup.zip", outPath)) {
            return;
        }
        const std::string srcDir = ccgsl::ui::serverDetailDirectory(snapshot);
        if (srcDir.empty() || !snapshot.current()) return;
        StatusText().Text(ccgsl::tr(L"正在备份服务器…(可在任务中心查看进度)"));
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, name, srcDir, outPath, snapshot]() {
            auto lease = snapshot.acquireLease();
            if (!lease) return;
            // 任务中心进度:大存档备份不再"像死机"(生产反馈 #9)。
            const std::string taskId = ccgsl::AppTasks::instance().beginTask(
                "backup", ccgsl::wideToUtf8(ccgsl::trs(L"备份服务器 ")) + name, name);
            const bool ok = ccgsl::zipDirectoryEx(
                srcDir, outPath,
                [taskId](double pct, const std::string& file) {
                    ccgsl::AppTasks::instance().updateTask(
                        taskId, pct,
                        pct >= 100.0 ? ccgsl::trs(L"打包完成")
                                     : (ccgsl::trs(L"打包中 ") + std::to_wstring(static_cast<int>(pct))
                                        + L"% — " + ccgsl::utf8ToWide(file)));
                });
            ccgsl::AppTasks::instance().endTask(taskId);
            lease = {};
            ccgsl::AppBus::instance().dispatch([weak, ok, snapshot]() {
                if (const auto strong = weak.get(); strong && snapshot.current()) {
                    strong.get()->StatusText().Text(ok ? ccgsl::tr(L"服务器备份完成") : ccgsl::tr(L"服务器备份失败"));
                }
            });
        });
    }

    void ServerOverviewPage::BackupSaves()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        std::string outPath;
        if (!ccgsl::pickSaveFile(
                ccgsl::AppBus::instance().mainWindowHandle(),
                name + "_saves.zip", outPath)) {
            return;
        }
        const std::string srcDir = ccgsl::ui::serverDetailDirectory(snapshot);
        if (srcDir.empty() || !snapshot.current()) return;
        StatusText().Text(ccgsl::tr(L"正在备份存档…(可在任务中心查看进度)"));
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, name, srcDir, outPath, snapshot]() {
            auto lease = snapshot.acquireLease();
            if (!lease) return;
            // 单一实现:ccgsl::backupWorldSaves(与 MCP 工具共用)+ 任务进度。
            const std::string taskId = ccgsl::AppTasks::instance().beginTask(
                "backup", ccgsl::wideToUtf8(ccgsl::trs(L"备份存档 ")) + name, name);
            const ccgsl::WorldBackupResult r = ccgsl::backupWorldSaves(
                srcDir, name, outPath,
                [taskId](double pct, const std::string& file) {
                    ccgsl::AppTasks::instance().updateTask(
                        taskId, pct,
                        pct >= 100.0 ? ccgsl::trs(L"打包完成")
                                     : (ccgsl::trs(L"打包中 ") + std::to_wstring(static_cast<int>(pct))
                                        + L"% — " + ccgsl::utf8ToWide(file)));
                });
            ccgsl::AppTasks::instance().endTask(taskId);
            lease = {};
            ccgsl::AppBus::instance().dispatch([weak, r, snapshot]() {
                if (const auto strong = weak.get(); strong && snapshot.current()) {
                    strong.get()->StatusText().Text(r.ok ? ccgsl::tr(L"存档备份完成") : H(r.error));
                }
            });
        });
    }

    void ServerOverviewPage::CloudUploadButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        CloudUpload();
    }

    // 「上传到云」:把当前服务器按缺省备份选项(SPEC 第 11 节 BackupSelection 契约值)
    // 打包上传。进度复用本页既有的任务中心样板(beginTask/updateTask/endTask),
    // 并把阶段文案(task 的 status)写成中文 —— 内核的 phase 是 ASCII 关键字,
    // 不许直接显示给用户(见 ui/Pages/CloudUiHelpers.h)。
    void ServerOverviewPage::CloudUpload()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        if (name.empty()) return;
        ccgsl::ui::selectServerForCloudUpload(name);
        ccgsl::AppBus::instance().showMainWindow();
        ccgsl::AppBus::instance().requestNav("cloud");
    }

    void ServerOverviewPage::GenRunScript()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        const json cfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!cfg.is_object()) return;
        const std::string javaPath = ccgsl::jget(cfg, "java_path", std::string());
        // 内存三件套与 -Xms/-Xmx 形状都走单一来源(F-561 / F-574):改前这里与
        // core 的真实启动路径各拼一遍,jvm 参数一演进就会"导出的脚本与真实启动不一致"。
        const ccgsl::MemorySpec mem = ccgsl::memorySpecFromJson(cfg);
        const std::string core = ccgsl::jget(cfg, "core_file_name", std::string());

        std::string jvmArgs;
        if (cfg.is_object() && cfg.contains("jvm_arg") && cfg["jvm_arg"].is_array()) {
            for (const auto& a : cfg["jvm_arg"]) {
                if (a.is_string()) {
                    if (!jvmArgs.empty()) {
                        jvmArgs += " ";
                    }
                    jvmArgs += a.get<std::string>();
                }
            }
        }

        std::error_code ec;
        // 中文开服目录:fsPath(UTF-8→宽)再 absolute,最后 fsPathUtf8 取回
        // UTF-8;用窄串 path(...).string() 会让脚本文本里 cd 到乱码目录。
        const auto sourceDir = ccgsl::ui::serverDetailDirectory(snapshot);
        if (sourceDir.empty() || !snapshot.current()) return;
        const std::string serverDir = ccgsl::fsPathUtf8(std::filesystem::absolute(
            ccgsl::fsPath(sourceDir), ec));

        std::string script;
        script += "$host.ui.RawUI.WindowTitle=\"" + name + "\"\n";
        script += "cd \"" + serverDir + "\"\n";
        script += "$JavaPath = \"" + javaPath + "\"\n";
        script += "$JavaArgs = \"" + mem.xms() + " " + mem.xmx();
        if (!jvmArgs.empty()) {
            script += " " + jvmArgs;
        }
        script += " -jar " + core + " nogui\"\n";
        script += "Start-Process -FilePath $JavaPath -ArgumentList $JavaArgs -NoNewWindow -Wait\n";
        script += "pause\n";

        TextBox scriptBox;
        scriptBox.IsReadOnly(true);
        scriptBox.AcceptsReturn(true);
        scriptBox.TextWrapping(TextWrapping::Wrap);
        scriptBox.Height(320);
        scriptBox.Text(H(script));

        ContentDialog dialog;

        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(ccgsl::tr(L"生成启动脚本")));
        dialog.Content(scriptBox);
        dialog.PrimaryButtonText(ccgsl::tr(L"复制"));
        dialog.SecondaryButtonText(ccgsl::tr(L"保存"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        const auto show = [dialog, script, name, snapshot]() -> winrt::fire_and_forget {
            // 闭包随函数返回销毁:首次挂起前拷贝到协程帧局部变量。
            ContentDialog dlg = dialog;
            std::string scriptCopy = script;
            std::string nameCopy = name;
            auto ownerCopy = snapshot;
            try {
                // 弹窗走**唯一出口**(同根串行化;结果照旧交回来;失败照旧抛)。
                const auto result = co_await ccgsl::ui::showDialogQueued(dlg);
                if (!ownerCopy.current()) co_return;
                if (result == ContentDialogResult::Primary) {
                    Windows::ApplicationModel::DataTransfer::DataPackage pkg;
                    pkg.SetText(hstring(ccgsl::utf8ToWide(scriptCopy)));
                    Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(pkg);
                } else if (result == ContentDialogResult::Secondary) {
                    std::string outPath;
                    if (ccgsl::pickSaveFile(
                            ccgsl::AppBus::instance().mainWindowHandle(),
                            nameCopy + ".ps1", outPath)) {
                        // PowerShell 5.1 对「无 BOM 的 .ps1」按系统 ANSI(GBK)解码:
                        // 脚本内含中文开服目录/中文核心名时会被解成乱码,cd 失败。
                        // 存盘前补 UTF-8 BOM,PS 5.1 与 7.x 都按 UTF-8 读取。
                        ccgsl::writeFile(outPath, std::string("\xEF\xBB\xBF") + scriptCopy);
                    }
                }
            } catch (...) {
            }
        };
        show();
    }
}
