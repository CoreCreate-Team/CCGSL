#include "pch.h"
#include "SteamPage.xaml.h"
#if __has_include("SteamPage.g.cpp")
#include "SteamPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLSteamService.h"
#include "core/CCGSLSteamVariableValidation.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Shapes;

namespace winrt::CCGSL::implementation
{
#include "SteamPageDetail.h"

    winrt::Microsoft::UI::Xaml::Controls::StackPanel SteamPage::buildEggVarRows(
        const nlohmann::json& vars,
        const std::shared_ptr<std::vector<TextBox>>& editors,
        const std::shared_ptr<std::vector<std::string>>& envNames)
    {
        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(460);

        bool any = false;
        if (vars.is_array()) {
            for (const auto& v : vars) {
                if (!v.is_object()) {
                    continue;
                }
                const std::string env = ccgsl::jget(v, "env_variable", std::string());
                if (env.empty()) {
                    continue;
                }
                bool viewable = true;
                if (v.contains("user_viewable") && v["user_viewable"].is_boolean()) {
                    viewable = v["user_viewable"].get<bool>();
                }
                bool editable = true;
                if (v.contains("user_editable") && v["user_editable"].is_boolean()) {
                    editable = v["user_editable"].get<bool>();
                }
                if (!viewable) {
                    continue;
                }
                any = true;
                panel.Children().Append(
                    ccgsl::ui::makeEggVarRow(v, env, json::object(), *editors, *envNames));
            }
        }
        if (!any) {
            TextBlock tb;
            tb.Text(W(ccgsl::trs(L"该 Egg 没有可配置的变量，将使用默认值部署。")));
            tb.Opacity(0.7);
            tb.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(tb);
        }
        return panel;
    }

    void SteamPage::PromptDeploy(const json& game)
    {
        // Pterodactyl-style variable form: every user-editable egg variable
        // gets an editor prefilled with its default value; the values are
        // substituted into the startup command ({{VAR}} templates).
        const std::string nameCn = ccgsl::jget(game, "name_cn", std::string());
        const std::string nameEn = ccgsl::jget(game, "name_en", std::string());
        const std::string name = !nameCn.empty() ? nameCn
            : (!nameEn.empty() ? nameEn : ccgsl::jget(game, "key", std::string("steam")));
        const json vars = ccgsl::jget(game, "variables", json::array());

        ContentDialog dialog;

        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(hstring(ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"部署「")) + name + "」"))));
        dialog.PrimaryButtonText(ccgsl::tr(L"开始部署"));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Primary);
        dialog.XamlRoot(XamlRoot());


        ccgsl::ui::applyDialogTheme(dialog);
        ScrollViewer sv;
        sv.MaxHeight(420);

        auto editors = std::make_shared<std::vector<TextBox>>();
        auto envNames = std::make_shared<std::vector<std::string>>();
        const StackPanel panel = buildEggVarRows(vars, editors, envNames);

        TextBlock validationText;
        validationText.TextWrapping(TextWrapping::Wrap);
        validationText.Visibility(Visibility::Collapsed);
        sv.Content(panel);
        StackPanel dialogContent;
        dialogContent.Spacing(10);
        dialogContent.Children().Append(validationText);
        dialogContent.Children().Append(sv);
        dialog.Content(dialogContent);

        dialog.PrimaryButtonClick(
            [this, game, name, editors, envNames, validationText](ContentDialog const&, ContentDialogButtonClickEventArgs const& args) {
                std::string validationMessage;
                if (!validateAndStartDeploy(game, name, editors, envNames, validationMessage)) {
                    args.Cancel(true);
                    validationText.Text(hstring(ccgsl::utf8ToWide(validationMessage)));
                    validationText.Visibility(Visibility::Visible);
                }
            });
        ccgsl::ui::showDialogTotal(dialog);
    }

    bool SteamPage::validateAndStartDeploy(
        const nlohmann::json& game,
        const std::string& name,
        const std::shared_ptr<std::vector<TextBox>>& editors,
        const std::shared_ptr<std::vector<std::string>>& envNames,
        std::string& validationMessage)
    {
        validationMessage.clear();
        json varValues = json::object();
        std::vector<std::string> editableFields;
        for (size_t i = 0; i < editors->size() && i < envNames->size(); ++i) {
            varValues[(*envNames)[i]] = winrt::to_string((*editors)[i].Text());
            if (!(*editors)[i].IsReadOnly()) {
                editableFields.push_back((*envNames)[i]);
            }
        }
        // Keep defaults for non-editable variables ({{VAR}} templates
        // must still resolve).
        const json allVars = ccgsl::jget(game, "variables", json::array());
        if (allVars.is_array()) {
            for (const auto& v : allVars) {
                if (v.is_object()) {
                    const std::string env = ccgsl::jget(v, "env_variable", std::string());
                    if (!env.empty() && !varValues.contains(env) && v.contains("default_value")) {
                        varValues[env] = v["default_value"];
                    }
                }
            }
        }
        ccgsl::SteamIntegerValidationError validationError;
        if (!ccgsl::validateSteamEggIntegerValues(allVars, varValues, editableFields, validationError)) {
            validationMessage = ccgsl::steamEggIntegerValidationMessage(validationError);
            return false;
        }
        const json server =
            ccgsl::CCGSLSteamService::instance().buildSteamServer(game, name, varValues);
        // 等本弹窗关闭后再执行后续(部署进度弹窗或错误提示):
        // 同一 XamlRoot 上同时显示两个 ContentDialog 会失败。
        const auto weak = get_weak();
        ccgsl::AppBus::instance().dispatch([weak, server]() {
            if (const auto strong = weak.get()) {
                auto* page = strong.get();
                if (!server.is_object() || server.empty()) {
                    ContentDialog errDlg;
                    ccgsl::ui::applyDialogTheme(errDlg);
                    errDlg.Title(box_value(W(ccgsl::trs(L"无法部署"))));
                    errDlg.Content(box_value(ccgsl::trs(
                        L"无法解析该 Egg 的启动命令（startup 模板可能有误）。\n请检查 egg 文件或查看日志。")));
                    errDlg.CloseButtonText(ccgsl::tr(L"知道了"));
                    errDlg.XamlRoot(page->XamlRoot());

                    ccgsl::ui::applyDialogTheme(errDlg);
                    ccgsl::ui::showDialogTotal(errDlg);
                    return;
                }
                page->StartDeploy(server);
            }
        });
        return true;
    }

    FrameworkElement SteamPage::BuildDeployedCard(const json& server, int globalIndex)
    {
        const std::string name = ccgsl::jget(server, "name", std::string());
        const json extra = ccgsl::jget(server, "extra_data", json::object());
        const std::string appid = ccgsl::jget(extra, "appid", std::string());
        const bool running = std::find(m_running.begin(), m_running.end(), name) != m_running.end();

        const auto cardBrush = lookupBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBg);
        const auto strokeBrush = lookupBrush(L"CardStrokeColorDefaultBrush", ccgsl::ui::kFallbackCardStroke);
        const auto fgBrush = lookupBrush(L"TextFillColorPrimaryBrush", ccgsl::ui::kFallbackTextPrimary);
        const auto fgSecondary = lookupBrush(L"TextFillColorSecondaryBrush", ccgsl::ui::kFallbackTextSecondary);

        Border card;
        card.Background(cardBrush);
        card.BorderBrush(strokeBrush);
        card.BorderThickness(ThicknessHelper::FromUniformLength(1));
        card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        card.Margin(ThicknessHelper::FromLengths(12, 12, 12, 12));
        card.Padding(ThicknessHelper::FromLengths(14, 12, 14, 12));

        StackPanel panel;
        panel.Spacing(8);

        // 游戏头图:优先 egg 风格头图(SteamIcons/<appid>.jpg,与游戏卡片一致),
        // 其次服务器自己的 steam_<appid>.jpg(SteamGridDB 下载)。
        {
            // 图标 key:extra_data 里没有 egg_key(历史字段从未写入),
            // 真正的 egg 名 key 存在 game_key 里,用它匹配仓库 SteamIcons。
            std::string eggKey = ccgsl::jget(extra, "egg_key", std::string());
            if (eggKey.empty()) {
                eggKey = ccgsl::jget(extra, "game_key", std::string());
            }
            std::string iconPath = ccgsl::CCGSLSteamService::instance().localIconPath(appid, eggKey);
            if (iconPath.empty()) {
                const std::string iconRel = ccgsl::serverRootDir() + "/" + name + "/steam_" + appid + ".jpg";
                if (ccgsl::fileExists(iconRel)) {
                    iconPath = iconRel;
                }
            }
            Border imgBorder;
            imgBorder.CornerRadius(CornerRadiusHelper::FromUniformRadius(6));
            imgBorder.Height(110);
            imgBorder.HorizontalAlignment(HorizontalAlignment::Stretch);
            if (!iconPath.empty()) {
                Image img;
                img.Stretch(Microsoft::UI::Xaml::Media::Stretch::UniformToFill);
                img.HorizontalAlignment(HorizontalAlignment::Stretch);
                img.VerticalAlignment(VerticalAlignment::Stretch);
                try {
                    Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp;
                    if (iconPath.rfind("http", 0) == 0) {
                        bmp.UriSource(Windows::Foundation::Uri(ccgsl::utf8ToWide(iconPath)));
                        img.Source(bmp);
                    } else if (ccgsl::ui::bitmapFromLocalFile(
                               iconPath, 0, bmp, {}, ccgsl::ui::pageAliveGate(get_weak()),
                               ccgsl::ui::DecodeSource{ "SteamPageDeploy.cpp 部署卡片图标",
                                                        ccgsl::ui::decodeFileBaseName(iconPath) })) {
                        img.Source(bmp);
                    }
                } catch (...) {
                }
                imgBorder.Child(img);
            } else {
                // 无图时显示 AppID 占位。
                TextBlock phTb;
                phTb.Text(H(appid));
                phTb.FontSize(20);
                phTb.Opacity(0.4);
                phTb.HorizontalAlignment(HorizontalAlignment::Center);
                phTb.VerticalAlignment(VerticalAlignment::Center);
                imgBorder.Child(phTb);
            }
            panel.Children().Append(imgBorder);
        }

        // 标题行:名称列(*)自动省略超长名称,徽标列(Auto)完整显示,
        // 不再因横向排布溢出被卡片裁切。
        Grid header;
        {
            ColumnDefinition c0;
            c0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            header.ColumnDefinitions().Append(c0);
            ColumnDefinition c1;
            c1.Width(GridLengthHelper::Auto());
            header.ColumnDefinitions().Append(c1);
        }
        TextBlock nameTb;
        nameTb.Text(H(name));
        nameTb.FontSize(16);
        nameTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        nameTb.Foreground(fgBrush);
        nameTb.TextTrimming(TextTrimming::CharacterEllipsis);
        nameTb.VerticalAlignment(VerticalAlignment::Center);
        header.Children().Append(nameTb);
        Grid::SetColumn(nameTb, 0);

        StackPanel badges;
        badges.Orientation(Orientation::Horizontal);
        badges.Spacing(6);
        badges.VerticalAlignment(VerticalAlignment::Center);
        header.Children().Append(badges);
        Grid::SetColumn(badges, 1);

        const auto addBadge = [&badges](const std::wstring& text, uint8_t r, uint8_t g, uint8_t bb) {
            ccgsl::ui::appendBadge(badges, text, r, g, bb);
        };
        addBadge(ccgsl::utf8ToWide(appid), 0x4D, 0x9F, 0xE3);
        addBadge(running ? L"运行中" : L"已停止", running ? 0x2E : 0x9E, running ? 0xCC : 0x9E, running ? 0x71 : 0x9E);
        panel.Children().Append(header);

        TextBlock sub;
        sub.Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"AppID: ")) + appid));
        sub.FontSize(12);
        sub.Foreground(fgSecondary);
        panel.Children().Append(sub);

        StackPanel actions;
        actions.Orientation(Orientation::Horizontal);
        actions.Spacing(4);
        const auto addAction = [&actions](const std::wstring& text, std::function<void()> handler) {
            HyperlinkButton btn;
            btn.Content(box_value(hstring(text)));
            btn.Padding(ThicknessHelper::FromLengths(4, 0, 4, 0));
            btn.FontSize(12);
            btn.Click([handler](auto&&, auto&&) { handler(); });
            actions.Children().Append(btn);
        };
        addAction(running ? L"停止" : L"启动", [this, name, running]() {
            if (running) {
                StopServer(name);
            } else {
                StartServer(name);
            }
        });
        addAction(L"编辑", [this, name]() { EditServer(name); });
        addAction(L"打开目录", [this, name]() { OpenServerFolder(name); });
        addAction(L"删除", [this, globalIndex, name]() { RemoveServer(globalIndex, name); });
        panel.Children().Append(actions);

        card.Child(panel);
        ccgsl::ui::styleCardFlat(card);
        // 部署中点击卡片:弹实时部署状态弹窗;否则打开服务器窗口。
        card.Tapped([this, name](auto&&, auto&&) {
            for (const auto& t : ccgsl::AppBus::instance().taskSnapshot()) {
                if (t.active && t.kind == "steam" && t.serverName == name) {
                    ccgsl::ui::showDeployStatusDialog(XamlRoot(), name);
                    return;
                }
            }
            EditServer(name);
        });
        return card;
    }

    void SteamPage::StartDeploy(const json& server)
    {
        auto& svc = ccgsl::CCGSLSteamService::instance();
        const std::string name = ccgsl::jget(server, "name", std::string());
        const json extra = ccgsl::jget(server, "extra_data", json::object());
        const std::string appid = ccgsl::jget(extra, "appid", std::string());
        const json directDownload = ccgsl::jget(extra, "direct_download", json::object());
        const bool direct = directDownload.is_object()
            && !ccgsl::jget(directDownload, "url", std::string()).empty();
        // 直链部署(非 SteamCMD 服务器)不依赖 SteamCMD,无需安装检查。
        if (!svc.isInstalled() && !direct) {
            if (!svc.installing()) SteamCmdInstallStatus().Text(W(ccgsl::trs(L"请先安装 SteamCMD")));
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(W(ccgsl::trs(L"尚未安装 SteamCMD"))));
            dlg.Content(box_value(ccgsl::tr(L"部署 Steam 游戏前需要先安装 SteamCMD。\n请点击上方「安装 SteamCMD」按钮完成安装后重试。")));
            dlg.CloseButtonText(ccgsl::tr(L"知道了"));
            dlg.XamlRoot(XamlRoot());

            ccgsl::ui::applyDialogTheme(dlg);
            ccgsl::ui::showDialogTotal(dlg);
            return;
        }
        if (svc.deploying()) {
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(W(ccgsl::trs(L"部署中"))));
            dlg.Content(box_value(ccgsl::tr(L"已有部署任务正在进行，请等待完成或取消后再试。")));
            dlg.CloseButtonText(ccgsl::tr(L"知道了"));
            dlg.XamlRoot(XamlRoot());

            ccgsl::ui::applyDialogTheme(dlg);
            ccgsl::ui::showDialogTotal(dlg);
            return;
        }
        if (appid.empty() || name.empty()) {
            CCGSL_LOG_ERROR("StartDeploy: 无效的部署配置 (appid='" + appid + "')");
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(W(ccgsl::trs(L"无法部署"))));
            dlg.Content(box_value(ccgsl::tr(L"无法解析该 Egg 的启动配置（缺少 AppID 或名称）。\n请检查 egg 文件后重试。")));
            dlg.CloseButtonText(ccgsl::tr(L"知道了"));
            dlg.XamlRoot(XamlRoot());

            ccgsl::ui::applyDialogTheme(dlg);
            ccgsl::ui::showDialogTotal(dlg);
            return;
        }
        const bool anonymous = ccgsl::jget(extra, "anonymous", true);
        const std::string branch = ccgsl::jget(extra, "branch", std::string());
        const bool windowsInstall = ccgsl::jget(extra, "windows_install", false);

        CCGSL_LOG_INFO("StartDeploy: appid=" + appid + " name=" + name
                       + " target=Servers/" + name);
        // Registration is a checked transaction. Never launch a child after
        // busy, stale-name, invalid-list, or failed metadata writes.
        std::string registrationError;
        ccgsl::ServerInstanceToken registeredInstance;
        try { registrationError = svc.registerSteamServer(server, {}, &registeredInstance); }
        catch (...) { registrationError = "保存 Steam 服务器登记失败。"; }
        if (registrationError.empty() && !registeredInstance)
            registrationError = "登记未能确认，未开始部署，请刷新后重试。";
        if (!registrationError.empty()) {
            ContentDialog errorDialog;
            ccgsl::ui::applyDialogTheme(errorDialog);
            errorDialog.Title(box_value(ccgsl::tr(L"无法部署")));
            errorDialog.Content(box_value(H(registrationError)));
            errorDialog.CloseButtonText(ccgsl::tr(L"知道了"));
            errorDialog.XamlRoot(XamlRoot());
            ccgsl::ui::showDialogTotal(errorDialog);
            return;
        }
        m_pendingServer = server;
        m_pendingServerInstance = registeredInstance;
        m_deployDone = false;
        ShowDeployDialog();
        const auto startError = svc.deploy(appid, ccgsl::serverRootDir() + "/" + name, anonymous, branch,
                   windowsInstall, directDownload, registeredInstance);
        if (!startError.empty() && !svc.deploying()) {
            RenderDeployTerminal(false, false, startError);
        }
    }

    void SteamPage::ShowDeployDialog()
    {
        ContentDialog dialog;
        ccgsl::ui::applyDialogTheme(dialog);
        dialog.Title(box_value(W(ccgsl::trs(L"部署进度"))));
        dialog.PrimaryButtonText(ccgsl::tr(L"取消部署"));
        dialog.CloseButtonText(ccgsl::tr(L"后台运行"));
        dialog.XamlRoot(XamlRoot());


        ccgsl::ui::applyDialogTheme(dialog);
        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(420);

        ProgressBar bar;
        bar.Minimum(0);
        bar.Maximum(100);
        bar.Value(0);
        bar.IsIndeterminate(false);
        panel.Children().Append(bar);

        TextBlock status;
        status.Text(W(L"正在准备部署…"));
        status.Opacity(0.7);
        status.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(status);

        TextBox log;
        log.IsReadOnly(true);
        log.AcceptsReturn(true);
        log.TextWrapping(TextWrapping::Wrap);
        log.MinHeight(200);
        log.MaxHeight(300);
        // This dialog is created only for a new StartDeploy. In-flight reopen
        // uses showDeployStatusDialog, which keeps reading the current buffer.
        log.Text(L"");
        panel.Children().Append(log);

        dialog.Content(panel);

        m_deployProgress = bar;
        m_deployStatus = status;
        m_deployLog = log;
        m_deployDialog = dialog;
        m_deployDialogOpen = true;

        // 日志/进度每秒整体刷新一次。
        m_deployTimer = DispatcherTimer{};
        m_deployTimer.Interval(std::chrono::seconds(1));
        const auto weakLog = get_weak();
        m_deployTimer.Tick([weakLog](IInspectable const&, IInspectable const&) {
            if (const auto strong = weakLog.get()) {
                strong.get()->RefreshDeployLog();
            }
        });
        m_deployTimer.Start();

        // 关闭检测用 Closed 事件(对话框对象仍存活);
        // 不在 ShowAsync 恢复协程里触碰状态。
        // 「取消部署」= 取消并终止部署;「后台运行」= 关闭弹窗但部署继续
        // (红点计数 + 管理页「部署中」状态可见)。
        dialog.Closed([this](ContentDialog const&, ContentDialogClosedEventArgs const& args) {
            m_deployDialogOpen = false;
            if (m_deployTimer) {
                try {
                    m_deployTimer.Stop();
                } catch (...) {
                }
            }
            if (!m_deployDone && args.Result() == ContentDialogResult::Primary) {
                ccgsl::CCGSLSteamService::instance().cancelDeploy();
            }
        });
        ccgsl::ui::showDialogTotal(dialog);
    }

}
