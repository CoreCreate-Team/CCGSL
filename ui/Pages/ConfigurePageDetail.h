#pragma once

// ConfigurePage 的全局匿名命名空间工具块:Forge/Fabric 安装进度对话框状态与回调、
// JVM 参数/下拉框读取、Forge 完成回调(含 SEH 兜底)。
// 本头文件不含 #include:使用前必须已包含 pch.h 与相关头文件,并已声明
// `using json = nlohmann::json;`、`using namespace winrt;`、
// `using namespace Microsoft::UI::Xaml;`、`using namespace Microsoft::UI::Xaml::Controls;`,
// 再于全局作用域包含本文件(与 ConfigurePage.xaml.cpp 原匿名块位置一致)。

namespace {

// Forge 自动安装进度对话框的共享状态(回调与 UI 线程之间传递)。
// 高频更新(XAML 内容对话框在密集刷新下会触发内部异常)在此合并节流。
struct ForgeInstallDlgState {
    ContentDialog dialog{ nullptr };
    TextBox logTb{ nullptr };
    ProgressBar bar{ nullptr };
    TextBlock percentTb{ nullptr };
    bool open = false;
    std::wstring pendingLog;
    std::chrono::steady_clock::time_point lastLogFlush{};
    std::chrono::steady_clock::time_point lastDownloadFlush{};
};

// 构建安装进度面板(进度条 + 状态文字 + 日志框)。
StackPanel buildInstallPanel(const std::shared_ptr<ForgeInstallDlgState>& dlg,
                             const winrt::hstring& infoText, bool indeterminate)
{
    StackPanel panel;
    panel.Spacing(8);
    panel.MinWidth(460);
    TextBlock info;
    info.Text(infoText);
    info.TextWrapping(TextWrapping::Wrap);
    panel.Children().Append(info);
    ProgressBar bar;
    bar.Minimum(0);
    bar.Maximum(100);
    if (indeterminate) {
        bar.IsIndeterminate(true);
    } else {
        bar.Value(0);
    }
    panel.Children().Append(bar);
    TextBlock percentTb;
    percentTb.Text(ccgsl::tr(L"准备中…"));
    percentTb.FontSize(11);
    percentTb.Opacity(0.7);
    panel.Children().Append(percentTb);
    TextBox logTb;
    logTb.IsReadOnly(true);
    logTb.AcceptsReturn(true);
    logTb.TextWrapping(TextWrapping::Wrap);
    logTb.MinHeight(220);
    logTb.MaxHeight(320);
    panel.Children().Append(logTb);
    dlg->logTb = logTb;
    dlg->bar = bar;
    dlg->percentTb = percentTb;
    return panel;
}

// 安装进度弹窗(Fabric/Forge 共用):标题 + 说明 + 进度条 + 日志框。
void showInstallDialog(const winrt::weak_ref<winrt::CCGSL::implementation::ConfigurePage>& weak,
                       const std::shared_ptr<ForgeInstallDlgState>& dlg,
                       const winrt::hstring& title, const winrt::hstring& infoText, bool indeterminate)
{
    ccgsl::AppBus::instance().dispatch([weak, dlg, title, infoText, indeterminate]() {
        if (const auto strong = weak.get()) {
            ContentDialog dialog;
            ccgsl::ui::applyDialogTheme(dialog);
            dialog.Title(box_value(title));
            dialog.CloseButtonText(ccgsl::tr(L"后台运行"));
            dialog.XamlRoot(strong.get()->XamlRoot());
            ccgsl::ui::applyDialogTheme(dialog);
            dialog.Content(buildInstallPanel(dlg, infoText, indeterminate));
            dlg->dialog = dialog;
            dlg->open = true;
            // 关闭检测用 Closed 事件;不在 ShowAsync 恢复协程里触碰状态。
            dialog.Closed([dlg](ContentDialog const&, ContentDialogClosedEventArgs const&) {
                dlg->open = false;
            });
            ccgsl::ui::showDialogTotal(dialog);
        }
    });
}

// 对话框日志回调:合并日志行,每 250ms 最多刷新一次 TextBox。
std::function<void(const std::string&)> makeDlgLogSink(const std::shared_ptr<ForgeInstallDlgState>& dlg)
{
    return [dlg](const std::string& line) {
        ccgsl::AppBus::instance().dispatch([dlg, line]() {
            if (dlg && dlg->open && dlg->logTb) {
                dlg->pendingLog += ccgsl::utf8ToWide(line) + L"\n";
                const auto now = std::chrono::steady_clock::now();
                if (now - dlg->lastLogFlush < std::chrono::milliseconds(250)) {
                    return;
                }
                dlg->lastLogFlush = now;
                std::wstring t = dlg->logTb.Text().c_str();
                t += dlg->pendingLog;
                if (t.size() > 64 * 1024) {
                    t.erase(0, t.size() - 64 * 1024);
                }
                dlg->logTb.Text(hstring(t));
                dlg->pendingLog.clear();
            }
        });
    };
}

// 下载进度回调:每 200ms 最多刷新一次进度条。
std::function<void(const std::string&, int64_t, int64_t)> makeDlgProgressSink(
    const std::shared_ptr<ForgeInstallDlgState>& dlg)
{
    return [dlg](const std::string& file, int64_t received, int64_t total) {
        ccgsl::AppBus::instance().dispatch([dlg, file, received, total]() {
            if (dlg && dlg->open && dlg->bar && dlg->percentTb) {
                const auto now = std::chrono::steady_clock::now();
                if (now - dlg->lastDownloadFlush < std::chrono::milliseconds(200)) {
                    return;
                }
                dlg->lastDownloadFlush = now;
                if (total > 0) {
                    dlg->bar.IsIndeterminate(false);
                    dlg->bar.Value(static_cast<double>(received) * 100.0
                                   / static_cast<double>(total));
                } else {
                    dlg->bar.IsIndeterminate(true);
                }
                dlg->percentTb.Text(
                    hstring(ccgsl::utf8ToWide(file) + L"  "
                            + std::to_wstring(received / 1024 / 1024) + L" MB / "
                            + (total > 0 ? std::to_wstring(total / 1024 / 1024)
                                         : std::wstring(L"?"))
                            + L" MB"));
            }
        });
    };
}

// JVM 参数(高级):一行一个。
std::vector<std::string> readJvmArgs(const TextBox& box)
{
    std::vector<std::string> args;
    const std::wstring text = box.Text().c_str();
    std::wstring line;
    std::wistringstream iss(text);
    while (std::getline(iss, line)) {
        const std::string trimmed = ccgsl::trim(ccgsl::wideToUtf8(line));
        if (!trimmed.empty()) {
            args.push_back(trimmed);
        }
    }
    return args;
}

// 读取下拉框选中项内容(未选中时用默认值兜底)。
std::string readComboContent(const ComboBox& box, const std::wstring& fallback)
{
    const auto item = box.SelectedItem().try_as<ComboBoxItem>();
    return item ? winrt::to_string(winrt::unbox_value_or<hstring>(item.Content(), fallback))
                : winrt::to_string(fallback);
}

// __except 块内不能出现需要析构的 C++ 临时对象,日志经纯 C 字面量转发。
void logForgeFinishSeh(const char* msg)
{
    ccgsl::CCGSLLogger::instance().error(msg);
}

// Forge 安装完成回调的参数包。
struct ForgeFinishArgs {
    winrt::weak_ref<winrt::CCGSL::implementation::ConfigurePage> weak;
    std::string serverName;
    std::shared_ptr<ForgeInstallDlgState> dlg;
    bool ok = false;
    std::string msg;
    json result;
};

// Forge 安装完成后的处理:纯文件配置更新 + 极简 UI 分发(前置声明)。
void applyForgeFinish(const ForgeFinishArgs& a);

// SEH 包裹层:跨线程 COM 调用会以 RPC_E_WRONG_THREAD 击穿 C++ catch(...),
// 由 __try 兜底保证安装线程与进程不被杀死。本函数自身不声明任何需要
// 析构的局部对象(C2712 限制),参数包由调用方构造。
void applyForgeFinishSeh(const ForgeFinishArgs& args)
{
    __try {
        applyForgeFinish(args);
    } __except (GetExceptionCode() == 0x8001010D
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        logForgeFinishSeh("Forge 完成回调: 捕获跨线程 COM 调用 "
                          "(RPC_E_WRONG_THREAD)，配置可能未更新");
    }
}

// Forge 安装完成后的处理:纯文件配置更新 + 极简 UI 分发。
// 在安装器工作线程调用;绝不在此触碰 XAML/WinRT 对象。
void applyForgeFinish(const ForgeFinishArgs& a)
{
    const auto& weak = a.weak;
    const std::string& serverName = a.serverName;
    const auto& dlg = a.dlg;
    const bool ok = a.ok;
    const std::string& msg = a.msg;
    const json& result = a.result;
    std::string finalErr;
    if (ok && result.is_object()) {
        try {
            json cfg = ccgsl::CCGSLServerManager::instance().readServerConfig(serverName);
            json jvm = cfg.is_object() && cfg.contains("jvm_arg") && cfg["jvm_arg"].is_array()
                           ? cfg["jvm_arg"] : json::array();
            const json resultJvm = result.contains("jvm_args") && result["jvm_args"].is_array()
                                       ? result["jvm_args"] : json::array();
            for (const auto& a : resultJvm) {
                if (a.is_string()) {
                    jvm.push_back(a.get<std::string>());
                }
            }
            cfg["jvm_arg"] = jvm;
            cfg["server_type"] = ccgsl::jget(result, "server_type", std::string("forge"));
            cfg["icon"] = ccgsl::jget(result, "icon", std::string("Anvil.png"));
            if (!cfg.contains("extra_data")) cfg["extra_data"] = json::object();
            if (cfg["extra_data"].is_object()) {
                const auto minecraft = ccgsl::jget(result, "mc_version", std::string());
                const auto loader = ccgsl::jget(result, "forge_version", std::string());
                if (!minecraft.empty()) cfg["extra_data"]["mc_version"] = minecraft;
                if (!loader.empty()) cfg["extra_data"]["loader_version"] = loader;
            }
            if (result.contains("core_file")) {
                cfg["core_file_name"] = result["core_file"];
            }
            finalErr = ccgsl::CCGSLServerManager::instance().updateServer(serverName, cfg, "", false);
        } catch (const std::exception& e) {
            finalErr = std::string("配置更新异常: ") + e.what();
        } catch (...) {
            finalErr = "配置更新异常(未知)";
        }
    }
    const bool good = ok && finalErr.empty();
    const std::string uiMsg =
        good ? "Forge 安装完成！" : ("Forge 安装失败: " + (finalErr.empty() ? msg : finalErr));
    CCGSL_LOG_INFO("Forge 安装回调: ok=" + std::to_string(ok ? 1 : 0) + " err=[" + finalErr
                   + "] msg=[" + msg + "]");
    ccgsl::AppBus::instance().dispatch([weak, dlg, good, uiMsg]() {
        if (dlg && dlg->open && dlg->dialog) {
            dlg->dialog.Hide();
        }
        if (const auto strong = weak.get()) {
            auto* page = strong.get();
            page->StatusText().Text(hstring(ccgsl::utf8ToWide(uiMsg)));
            if (!good) {
                ContentDialog errDlg;
                ccgsl::ui::applyDialogTheme(errDlg);
                errDlg.Title(box_value(ccgsl::tr(L"Forge 安装失败")));
                errDlg.CloseButtonText(ccgsl::tr(L"知道了"));
                errDlg.XamlRoot(page->XamlRoot());
                ccgsl::ui::applyDialogTheme(errDlg);
                StackPanel ep;
                ep.Spacing(8);
                ep.MinWidth(400);
                TextBlock et;
                et.TextWrapping(TextWrapping::Wrap);
                et.Text(hstring(ccgsl::utf8ToWide(uiMsg)));
                ep.Children().Append(et);
                errDlg.Content(ep);
                ccgsl::ui::showDialogTotal(errDlg);
            }
        }
        ccgsl::AppBus::instance().requestNav("manager");
    });
}

} // namespace
