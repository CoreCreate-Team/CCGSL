// CloudSavePageCards.cpp - 云存档页的"一行备份 + 行内三个动作"。
//
// 从 CloudSavePage.xaml.cpp 按变更轴拆出(照 DownloadPageQueuePanel.cpp /
// ServerOverviewPageBackup.cpp 的做法):列表行的长相与「恢复 / 改名 / 删除」
// 三个动作的交互只落在这里,登录态与上传编排留在页文件。
//
// 三条硬约束(与页文件一致):
//   · 只调用 SPEC 第 11 节冻结接口(CloudBackupStore / restoreBackup);
//   · 每个异步动作都过 runCloudTask(忙闸门 + 后台线程 + get_weak()/uiAlive()
//     存活闸门 + 回 UI 线程);
//   · 弹窗**只**用 ui::showDialogTotal 这一个 ShowAsync 出口(ui/DialogUtils.h)。
//     校验与取值都写在 PrimaryButtonClick 里 —— 弹窗关闭之后其内容会被撕掉,
//     那时再读 TextBox/ComboBox 是本仓踩过的坑(SettingsPageBuildMisc.cpp:249-253)。

#include "pch.h"
#include "CloudSavePage.xaml.h"
#if __has_include("CloudSavePage.g.cpp")
#include "CloudSavePage.g.cpp"
#endif

#include "core/CCGSLCloudBackup.h"
#include "core/CCGSLCloudBackupStore.h"
#include "core/CCGSLCloudProvision.h"
#include "core/CCGSLCloudParts.h"
#include "core/CCGSLCloudRetryPlan.h"
#include "ui/Pages/CloudRestoreConfirmDialog.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLServerManager.h" // P4:validate(新服务器定名)/ ServerList(显式登记)
#include "core/CCGSLEncoding.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLLogger.h"
#include "ui/ActionGuard.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include <atomic>
#include <cstdio>
#include <ctime>
#include <type_traits>
#include <utility>
#include <string>
#include <vector>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "CloudSavePageDetail.h"

    bool canPrepareCloudEnvironment(const ccgsl::cloud::CloudInitPlan& plan)
    {
        std::string reason;
        return plan.present && ccgsl::cloud::canProvisionCloudRestore(plan, reason);
    }

    // ------------------------------------------------ F1:交接正文的单一来源 ----

    // "启动前还需补齐"那一段:第 9 阶段(SPEC §B12.3 步骤 9 = §B10.4 步骤 6 的启动前置
    // 校验)以前在界面上**没有任何出口** —— out.preStartSummary / preStartMissing 只有写
    // 没有读(run11 登记的第 6 项 ⑥)。这里把它接出来,而且**不另写一套文案**:逐条就是
    // restorePreStartCheck(与 startServer 同源)给出的那句原文。
    std::wstring coreFileHandoffPreStartText(const ccgsl::cloud::RestoreOutcome& out)
    {
        const auto& missing = out.environmentAttempted ? out.environmentMissing : out.preStartMissing;
        if (missing.empty()) return ccgsl::trs(L"启动前请检查服务器设置和 EULA。 ");
        std::wstring text = ccgsl::trs(L"仍需处理：");
        for (size_t i = 0; i < missing.size(); ++i) {
            text += (i == 0 ? L"" : L"、") + ccgsl::utf8ToWide(missing[i]);
        }
        return text;
    }

    std::wstring coreFileHandoffBodyText(const ccgsl::cloud::RestoreOutcome& out,
                                         bool includeCompletionRecord)
    {
        if (out.environmentMode == ccgsl::cloud::RestoreEnvironmentMode::Manual) {
            return ccgsl::trs(L"存档已恢复，请在服务器页手动配置核心、Java 和启动命令。");
        }
        std::wstring body = out.environmentSummary.empty()
            ? ccgsl::trs(L"存档已保留，需要补齐核心或 Java。")
            : ccgsl::utf8ToWide(out.environmentSummary);
        if (includeCompletionRecord) body = ccgsl::trs(L"数据已恢复，运行环境未完成。\n") + body;
        return body;
    }

    // ------------------------------------------------------------ 列表行 ----

    void CloudSavePage::AppendBackupRow(const ccgsl::cloud::CloudBackupRecord& rec)
    {

        Border card;
        card.BorderThickness(ThicknessHelper::FromUniformLength(1));
        card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        card.Padding(ThicknessHelper::FromLengths(12, 10, 12, 10));
        card.Background(lookupBrush(L"CardBackgroundFillColorSecondaryBrush",
                                   ccgsl::ui::kFallbackCardBgAlt));
        card.BorderBrush(lookupBrush(L"CardStrokeColorDefaultBrush",
                                    ccgsl::ui::kFallbackCardStroke));
        ccgsl::ui::styleCardFlat(card);

        Grid grid;
        ColumnDefinition colInfo;
        colInfo.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
        grid.ColumnDefinitions().Append(colInfo);
        ColumnDefinition colBtns;
        colBtns.Width(GridLengthHelper::Auto());
        grid.ColumnDefinitions().Append(colBtns);

        StackPanel info;
        info.Spacing(2);
        info.VerticalAlignment(VerticalAlignment::Center);
        TextBlock name;
        name.Text(rec.name.empty() ? ccgsl::tr(L"（未命名备份）") : H(rec.name));
        name.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
        name.TextWrapping(TextWrapping::Wrap);
        info.Children().Append(name);

        std::wstring meta = ccgsl::trs(L"服务器: ")
                            + (rec.server.empty() ? std::wstring(L"—")
                                                  : ccgsl::utf8ToWide(rec.server));
        meta += L"    " + cloudFmtBytes(rec.sizeBytes);
        if (!rec.createdAt.empty()) {
            meta += L"    " + cloudFormatTime(rec.createdAt);
        }
        meta += L"    " + cloudStateText(rec.state);
        // B1:多分卷才显示卷数;单卷旧路径返回空串(老用户界面不变)。
        // partCount/partsReady 是内核的**只读投影**,这里只用于显示。
        const std::wstring parts = cloudPartsText(rec.partCount, rec.partsReady);
        if (!parts.empty()) {
            meta += L"    " + parts;
        }
        TextBlock metaText;
        metaText.Text(hstring(meta));
        metaText.FontSize(12);
        metaText.Opacity(0.7);
        metaText.TextWrapping(TextWrapping::Wrap);
        info.Children().Append(metaText);
        grid.Children().Append(info);
        Grid::SetColumn(info, 0);

        StackPanel actions;
        actions.Orientation(Orientation::Horizontal);
        actions.Spacing(8);
        actions.VerticalAlignment(VerticalAlignment::Center);
        const auto weak = get_weak();
        const ccgsl::cloud::CloudBackupRecord record = rec;

        // B2:`uploading`(未完成)的行**不给恢复入口** —— 服务端还没 ready,
        // 放上去就是"看着可用、点了失败";改成提供「放弃并删除」(DELETE 对未完成
        // 备份有效,会释放配额)。判定口径在 CloudUiHelpers.h 的 cloudRestorable()
        // (纯函数,可单测):只有 state=="uploading" 才不可恢复,空 state 的老记录
        // 仍按可恢复处理。
        if (cloudRestorable(rec.state)) {
            Button restore;
            restore.Content(box_value(ccgsl::tr(L"恢复")));
            restore.Click([weak, record](IInspectable const&, RoutedEventArgs const&) {
                if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                    try {
                        strong->OpenRestoreDialog(record);
                    } catch (...) {
                    }
                }
            });
            actions.Children().Append(restore);
        }

        Button rename;
        rename.Content(box_value(ccgsl::tr(L"改名")));
        rename.Click([weak, record](IInspectable const&, RoutedEventArgs const&) {
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                try {
                    strong->OpenRenameDialog(record);
                } catch (...) {
                }
            }
        });
        actions.Children().Append(rename);

        // P2:「继续上传」只在 uploading 行出现,且该份备份没被判过"不可续传"
        // (§7-M3:本地没有分卷清单 ⇒ 只留「放弃并删除」)。
        if (cloudResumable(rec.state)
            && m_resumeUnavailable.find(rec.id) == m_resumeUnavailable.end()) {
            Button resume;
            resume.Content(box_value(ccgsl::tr(L"继续上传")));
            resume.Click([weak, record](IInspectable const&, RoutedEventArgs const&) {
                if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                    try {
                        strong->ResumeBackupUpload(record.id);
                    } catch (...) {
                    }
                }
            });
            actions.Children().Append(resume);
        }

        Button del;
        del.Content(box_value(ccgsl::tr(cloudRestorable(rec.state) ? L"删除"
                                                                  : L"放弃并删除")));
        del.Click([weak, record](IInspectable const&, RoutedEventArgs const&) {
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                try {
                    strong->OpenDeleteConfirm(record);
                } catch (...) {
                }
            }
        });
        actions.Children().Append(del);

        grid.Children().Append(actions);
        Grid::SetColumn(actions, 1);

        card.Child(grid);
        BackupsPanel().Children().Append(card);
    }

    // -------------------------------------------------------------- 改名 ----

    void CloudSavePage::OpenRenameDialog(const ccgsl::cloud::CloudBackupRecord& rec)
    {
        if (m_busy.load()) {
            SetStatus(ccgsl::trs(L"云存档正在处理其他任务，请稍后再试。"));
            return;
        }
        ContentDialog dlg;
        ccgsl::ui::applyDialogTheme(dlg);
        dlg.Title(box_value(ccgsl::tr(L"重命名云端备份")));
        dlg.PrimaryButtonText(ccgsl::tr(L"保存"));
        dlg.CloseButtonText(ccgsl::tr(L"取消"));
        dlg.DefaultButton(ContentDialogButton::Primary);
        dlg.XamlRoot(XamlRoot());
        ccgsl::ui::applyCloudDialogLayout(dlg);

        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(0);
        TextBlock tip;
        tip.Text(ccgsl::tr(L"备份名称须为 1 至 80 个字符，不可包含控制字符。"));
        tip.Opacity(0.7);
        tip.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(tip);
        TextBox box;
        box.Text(H(rec.name));
        box.MaxLength(80);
        panel.Children().Append(box);
        dlg.Content(panel);
        ccgsl::ui::applyDialogTheme(dlg);

        const std::string id = rec.id;
        const auto weak = get_weak();
        dlg.PrimaryButtonClick([weak, box, id](ContentDialog const&,
                                              ContentDialogButtonClickEventArgs const& args) {
            try {
                // 校验放在这里:弹窗还开着,TextBox 还在(关闭后内容即被撕掉)。
                const std::string name = cloudTrim(winrt::to_string(box.Text()));
                const size_t chars = cloudUtf8CharCount(name);
                if (chars < 1 || chars > 80) {
                    args.Cancel(true); // 保持弹窗打开,让用户改
                    if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                        strong->SetStatus(ccgsl::trs(L"备份名称须为 1 至 80 个字符。"));
                    }
                    return;
                }
                if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                    strong->RenameBackup(id, name);
                }
            } catch (...) {
            }
        });
        ccgsl::ui::showDialogTotal(dlg);
    }

    void CloudSavePage::RenameBackup(const std::string& id, const std::string& newName)
    {
        runCloudTask(
            ccgsl::trs(L"正在重命名云端备份…"), false,
            [id, newName](std::string& err, const ccgsl::cloud::CloudProgress&,
                          const std::atomic<bool>*) {
                return ccgsl::cloud::CloudBackupStore::instance().renameOnServer(id, newName, err);
            },
            // done 只在 runCloudTask 的存活闸门之后被调用(见该函数的实现),
            // 所以这里捕获页面 this 是安全的。
            [this, newName](bool ok, const std::string& err) {
                if (ok) {
                    SetStatus(ccgsl::trs(L"已重命名为: ") + ccgsl::utf8ToWide(newName));
                    RenderBackups();
                } else {
                    SetStatus(ccgsl::trs(L"重命名失败: ") + ccgsl::utf8ToWide(err));
                    ShowMessage(ccgsl::trs(L"重命名失败"), ccgsl::utf8ToWide(err));
                }
            });
    }

    // -------------------------------------------------------------- 删除 ----

    void CloudSavePage::OpenDeleteConfirm(const ccgsl::cloud::CloudBackupRecord& rec)
    {
        if (m_busy.load()) {
            SetStatus(ccgsl::trs(L"云存档正在处理其他任务，请稍后再试。"));
            return;
        }
        // B2:未完成(uploading)的条目走"放弃并删除"的措辞 —— 它删掉的是
        // 已上传的分卷,不会保留。
        const bool abandoned = !cloudRestorable(rec.state);

        ContentDialog dlg;
        ccgsl::ui::applyDialogTheme(dlg);
        dlg.Title(box_value(ccgsl::tr(abandoned ? L"放弃并删除" : L"删除云端备份")));
        dlg.PrimaryButtonText(ccgsl::tr(abandoned ? L"放弃并删除" : L"立即删除文件"));
        dlg.CloseButtonText(ccgsl::tr(L"取消"));
        dlg.XamlRoot(XamlRoot());
        ccgsl::ui::applyCloudDialogLayout(dlg);

        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(0);
        TextBlock line1;
        line1.Text(hstring(ccgsl::trs(abandoned ? L"将放弃并删除这个未完成的备份: "
                                                : L"将从云端删除这个备份: ")
                           + ccgsl::utf8ToWide(rec.name)));
        line1.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(line1);
        TextBlock line2;
        line2.Text(hstring(ccgsl::trs(L"服务器: ")
                           + (rec.server.empty() ? std::wstring(L"—")
                                                 : ccgsl::utf8ToWide(rec.server))
                           + L"    " + cloudFmtBytes(rec.sizeBytes)));
        line2.Opacity(0.75);
        line2.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(line2);
        TextBlock line3;
        // B3:第三行**条件化**(裁决 M1/M2)—— 回收站文案只在"已知 trashedBytes>0"
        // 时出现;localdisk 后端删除是真释放,写死它就是假话。已知的回收站占用来自
        // 最近一次 /me(m_trashedBytes),删除**之后**的那次结果还会以服务端 note /
        // 最新的 trashedBytes 为准,见 DeleteBackup()/ShowDeleteResult()。
        line3.Text(hstring(cloudDeleteConfirmTail(abandoned, m_trashedBytes)));
        line3.Opacity(0.75);
        line3.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(line3);
        dlg.Content(panel);
        ccgsl::ui::applyDialogTheme(dlg);

        const std::string id = rec.id;
        const std::string display = rec.name;
        const auto weak = get_weak();
        dlg.PrimaryButtonClick([weak, id, display, abandoned](ContentDialog const&,
                                                             ContentDialogButtonClickEventArgs const&) {
            try {
                if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                    strong->DeleteBackup(id, display, abandoned);
                }
            } catch (...) {
            }
        });
        ccgsl::ui::showDialogTotal(dlg);
    }

    void CloudSavePage::DeleteBackup(const std::string& id, const std::string& displayName,
                                     bool abandoned)
    {
        const auto receipt = std::make_shared<ccgsl::cloud::CloudDeleteReceipt>();
        runCloudTask(
            ccgsl::trs(abandoned ? L"正在放弃并删除…" : L"正在删除云端备份…"), false,
            [id, receipt](std::string& err, const ccgsl::cloud::CloudProgress&,
                 const std::atomic<bool>*) {
                return ccgsl::cloud::CloudBackupStore::instance().deleteOnServer(id, err, receipt.get());
            },
            [this, displayName, abandoned, receipt](bool ok, const std::string& err) {
                if (ok) {
                    // 无空格 token:同时充当"本文件真的被编进 exe"的见证串(别改成 ": " 风格)。
                    ccgsl::CCGSLLogger::instance().info("cloudsave:delete ok id-len="
                                                 + std::to_string(displayName.size()));
                    const auto state = receipt->remoteDelete;
                    const bool recycled = receipt->note.find("回收站") != std::string::npos;
                    SetStatus(ccgsl::trs(state == "done" ? (recycled ? L"已移入回收站：" : L"文件已删除：")
                        : state == "pending" ? L"正在删除：" : L"备份已移除：")
                        + ccgsl::utf8ToWide(displayName));
                    // 状态栏与弹窗使用同一份本次回执;刷新用量不改变删除事实。
                    ShowDeleteResult(abandoned, *receipt);
                    RenderBackups();
                } else {
                    SetStatus(ccgsl::trs(L"删除失败: ") + ccgsl::utf8ToWide(err));
                    ShowMessage(ccgsl::trs(L"删除失败"), ccgsl::utf8ToWide(err));
                }
            });
    }

    // -------------------------------------------------------------- 恢复 ----

    void CloudSavePage::OpenRestoreDialog(const ccgsl::cloud::CloudBackupRecord& rec)
    {
        if (m_busy.load()) {
            SetStatus(ccgsl::trs(L"云存档正在处理其他任务，请稍后再试。"));
            return;
        }
        // B4:纵深防御 —— 未完成(uploading)的备份不能恢复。按钮已经不给入口,
        // 这里再挡一次(例如将来别的入口调用它)。
        if (!cloudRestorable(rec.state)) {
            SetStatus(ccgsl::trs(L"备份尚未上传完成，暂时无法恢复。"));
            return;
        }
        // P4(§B10.4 步骤 1 / §B11 判据 9g/9h):目标有两类 ——
        //   ① 本机已有的服务器(同机恢复,核心文件本来就在本地);
        //   ② **恢复为新服务器**(换设备/空目录的第一件事;以前这里直接拒绝,
        //      正是判据 9g 要钉掉的那句"先在「新建」或「管理」页创建/导入一个服务器")。
        const std::vector<std::string> names = LocalServerNames();

        ContentDialog dlg;
        ccgsl::ui::applyDialogTheme(dlg);
        dlg.Title(box_value(ccgsl::tr(L"恢复备份")));
        dlg.PrimaryButtonText(ccgsl::tr(L"下载并检查"));
        dlg.CloseButtonText(ccgsl::tr(L"取消"));
        dlg.DefaultButton(ContentDialogButton::Primary);
        dlg.XamlRoot(XamlRoot());
        ccgsl::ui::applyCloudDialogLayout(dlg);

        StackPanel panel;
        panel.Spacing(8);
        panel.HorizontalAlignment(HorizontalAlignment::Stretch);
        TextBlock tip;
        tip.Text(ccgsl::tr(L"检查完成后，再确认恢复。"));
        tip.Opacity(0.8);
        tip.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(tip);
        TextBlock srcLine;
        srcLine.Text(hstring(ccgsl::trs(L"备份: ") + ccgsl::utf8ToWide(rec.name) + L"    "
                             + cloudFormatTime(rec.createdAt) + L"    "
                             + cloudFmtBytes(rec.sizeBytes)));
        srcLine.Opacity(0.7);
        srcLine.FontSize(12);
        srcLine.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(srcLine);

        ComboBox target;
        target.Header(box_value(ccgsl::tr(L"恢复到")));
        target.HorizontalAlignment(HorizontalAlignment::Stretch);
        int preselect = 0;
        for (size_t i = 0; i < names.size(); ++i) {
            target.Items().Append(box_value(H(names[i])));
            if (names[i] == rec.server) {
                preselect = static_cast<int>(i);
            }
        }
        // 最后一项永远是"恢复为新服务器"(§B11 判据 9h:目标下拉里必须有它)。
        const std::wstring newLabel = ccgsl::trs(L"新建服务器");
        target.Items().Append(box_value(hstring(newLabel)));
        target.SelectedIndex(preselect);
        panel.Children().Append(target);

        TextBox newName;
        newName.Header(box_value(ccgsl::tr(L"新服务器名称")));
        newName.HorizontalAlignment(HorizontalAlignment::Stretch);
        newName.Text(H(rec.server.empty() ? std::string("恢复的服务器") : rec.server));
        newName.Visibility(static_cast<size_t>(target.SelectedIndex()) == names.size()
            ? Visibility::Visible : Visibility::Collapsed);
        target.SelectionChanged([newName, count = names.size()](IInspectable const& sender,
                                                                            SelectionChangedEventArgs const&) {
            const auto combo = sender.as<ComboBox>();
            newName.Visibility(static_cast<size_t>(combo.SelectedIndex()) == count
                ? Visibility::Visible : Visibility::Collapsed);
        });
        panel.Children().Append(newName);
        TextBlock nameError;
        nameError.TextWrapping(TextWrapping::Wrap);
        nameError.Visibility(Visibility::Collapsed);
        panel.Children().Append(nameError);
        dlg.Content(panel);
        ccgsl::ui::applyDialogTheme(dlg);

        const std::string id = rec.id;
        const auto weak = get_weak();
        dlg.PrimaryButtonClick([weak, target, names, id, newName, nameError](ContentDialog const&,
                                                                 ContentDialogButtonClickEventArgs const& args) {
            try {
                // 取值在这里(弹窗还开着);ShowAsync 返回后控件即被撕掉。
                const int idx = target.SelectedIndex();
                if (idx < 0 || static_cast<size_t>(idx) > names.size()) {
                    args.Cancel(true);
                    return;
                }
                const bool isNew = static_cast<size_t>(idx) == names.size();
                std::string name;
                if (isNew) {
                    name = winrt::to_string(newName.Text());
                } else {
                    name = names[static_cast<size_t>(idx)];
                }
                const auto strong = weak.get();
                if (!strong || !strong->uiAlive()) {
                    return;
                }
                if (isNew) {
                    // ★ 步骤 1:定名**必须**过 CCGSLServerManager::validate
                    //   (serverDir 是字符串拼接,validate 是唯一防线;判据 9i)。
                    // 只校验**名字**(validate() 是整张新建表单;这里只定了名字那一步)
                    const std::string verr =
                        ccgsl::CCGSLServerManager::instance().validateServerName(name);
                    if (!verr.empty()) {
                        args.Cancel(true); // 弹窗保持打开,用户改名字
                        nameError.Text(ccgsl::tr(L"此服务器名称不可用，请输入其他名称。"));
                        nameError.Visibility(Visibility::Visible);
                        strong->SetStatus(ccgsl::trs(L"服务器名不合法: ")
                                          + ccgsl::utf8ToWide(verr));
                        return;
                    }
                }
                strong->StartRestorePrepare(id, name, isNew);
            } catch (...) {
                args.Cancel(true);
            }
        });
        ccgsl::ui::showDialogTotal(dlg);
    }

    // P4 阶段一:下载全部分卷 + 逐卷 sha 校验 + 读包内清单逐条核对 + 算"将要恢复什么"。
    // 全程**目标目录零改动**(连新服务器的目录都还没建 —— 建目录在阶段二,硬约束 1)。
    void CloudSavePage::StartRestorePrepare(const std::string& id, const std::string& targetServer,
                                            bool targetIsNewServer)
    {
        // 结果走 shared_ptr:worker 线程只写这一份局部对象,UI 线程在 done 里收
        // (成员变量绝不跨线程写 —— 那是本仓反复踩过的坑)。
        auto pv = std::make_shared<ccgsl::cloud::RestorePreview>();
        runCloudTask(
            ccgsl::trs(L"正在检查备份…"), true,
            [id, targetServer, targetIsNewServer, pv](std::string& err,
                                                      const ccgsl::cloud::CloudProgress& progress,
                                                      const std::atomic<bool>* cancel) {
                const bool ok = ccgsl::cloud::prepareRestore(id, targetServer, targetIsNewServer,
                                                             progress, cancel, *pv, err);
                if (!ok) {
                    ccgsl::cloud::discardPreparedRestore(*pv);
                    *pv = ccgsl::cloud::RestorePreview{};
                }
                return ok;
            },
            [this, pv](bool ok, const std::string& err) {
                if (!ok) {
                    SetStatus(ccgsl::trs(L"恢复准备失败: ") + ccgsl::utf8ToWide(err));
                    ShowMessage(ccgsl::trs(L"恢复准备失败"), ccgsl::utf8ToWide(err));
                    return;
                }
                m_pendingRestore = *pv;
                ShowRestoreConfirmDialog();
            });
    }

    // §B12.3 步骤 4/5:把阶段一算出来的"将要恢复什么"给用户看,并把**第 2 层的启动前
    // 清单做成可确认/可改写的界面**(P4 的硬要求;以前只以恢复流程消息呈现)。
    void CloudSavePage::ShowRestoreConfirmDialog()
    {
        if (!m_pendingRestore.ok) {
            SetStatus(ccgsl::trs(L"尚未准备好恢复，请重新选择备份。"));
            return;
        }
        const ccgsl::cloud::RestorePreview pv = m_pendingRestore;

        ContentDialog dlg;
        ccgsl::ui::applyDialogTheme(dlg);
        dlg.Title(box_value(ccgsl::tr(L"选择恢复方式")));
        dlg.XamlRoot(XamlRoot());
        ccgsl::ui::applyCloudDialogLayout(dlg);
        const auto controls = ccgsl::ui::makeRestoreConfirmControls(pv,
            cloudFmtBytes(pv.entriesBytes),
            ccgsl::utf8ToWide(pv.targetDirectory),
            pv.smartRestoreAvailable);
        ccgsl::ui::attachRestoreConfirmControls(dlg, controls);
        ccgsl::ui::applyDialogTheme(dlg);

        const auto weak = get_weak();
        dlg.PrimaryButtonClick([weak, pv, controls](ContentDialog const&,
                                                     ContentDialogButtonClickEventArgs const& args) {
            if (!pv.smartRestoreAvailable || (controls.identityCheck && !winrt::unbox_value_or<bool>(
                    controls.identityCheck.IsChecked(), false))) {
                args.Cancel(true);
                return;
            }
            const auto decided = ccgsl::ui::restoreConfirmDecisions(pv.checklist, controls);
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                strong->StartRestoreApply(decided, ccgsl::cloud::RestoreEnvironmentMode::Smart);
            }
        });
        dlg.SecondaryButtonClick([weak, pv, controls](ContentDialog const&,
                                                       ContentDialogButtonClickEventArgs const& args) {
            if (controls.identityCheck && !winrt::unbox_value_or<bool>(
                    controls.identityCheck.IsChecked(), false)) {
                args.Cancel(true);
                return;
            }
            const auto decided = ccgsl::ui::restoreConfirmDecisions(pv.checklist, controls);
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                strong->StartRestoreApply(decided, ccgsl::cloud::RestoreEnvironmentMode::Manual);
            }
        });
        // 取消 ⇒ 不应用 + 清临时物(§B12.3 步骤 5 的"可取消")。
        dlg.Closed([weak](ContentDialog const&, ContentDialogClosedEventArgs const&) {
            const auto strong = weak.get();
            if (!strong) {
                return;
            }
            // A chosen restore mode hands pending to stage two; Cancel only discards it.
            // 用 ok 标志判断"还没开始应用"。
            if (strong->m_pendingRestore.ok) {
                ccgsl::cloud::discardPreparedRestore(strong->m_pendingRestore);
                strong->m_pendingRestore = ccgsl::cloud::RestorePreview{};
            }
        });
        ccgsl::ui::showDialogTotal(dlg);
    }

    void CloudSavePage::StartRestoreApply(const ccgsl::cloud::RestoreChecklist& decided,
                                          ccgsl::cloud::RestoreEnvironmentMode environmentMode)
    {
        ccgsl::cloud::RestorePreview pv = m_pendingRestore;
        // 从这一刻起,pending 不再代表"未应用的下载物"(sessionDir 由阶段二负责删)。
        m_pendingRestore = ccgsl::cloud::RestorePreview{};
        if (!pv.ok) {
            SetStatus(ccgsl::trs(L"恢复预览已过期，请重新选择备份。"));
            return;
        }
        auto outcome = std::make_shared<ccgsl::cloud::RestoreOutcome>();
        runCloudTask(
            ccgsl::trs(L"正在恢复…"), true,
            [pv, decided, environmentMode, outcome](std::string& err, const ccgsl::cloud::CloudProgress& progress,
                                   const std::atomic<bool>* cancel) {
                return ccgsl::cloud::applyPreparedRestore(pv, decided, environmentMode, progress, cancel, *outcome,
                                                          err);
            },
            [this, outcome](bool ok, const std::string& err) {
                if (!ok) {
                    if (outcome->environmentMode == ccgsl::cloud::RestoreEnvironmentMode::Smart
                        && outcome->filesApplied && outcome->configApplied
                        && outcome->cloudInit.present) {
                        const auto reason = outcome->environmentSummary.empty()
                            ? err : outcome->environmentSummary;
                        if (outcome->environmentSummary.empty()) outcome->environmentSummary = reason;
                        SetStatus(ccgsl::trs(L"数据已恢复，环境未完成：") + ccgsl::utf8ToWide(reason));
                        RenderBackups();
                        RefreshServerCards();
                        ShowHandoffEntry(*outcome);
                        ShowCoreFileHandoffDialog(*outcome, /*includeCompletionRecord=*/true);
                        return;
                    }
                    // 失败/取消:**已恢复的文件仍在**(不回滚)。把硬约束判定也带出来。
                    SetStatus(ccgsl::trs(L"恢复失败: ") + ccgsl::utf8ToWide(err));
                    ShowMessage(ccgsl::trs(L"恢复未完成"),
                                ccgsl::utf8ToWide(err) + ccgsl::trs(L"\n已恢复的文件会保留。"));
                    return;
                }
                // ★ §B10.3 的三段可见记录(可读/可复制/可归档)+ 完成文案(含 RCON 提示)。
                const std::string summary = outcome->environmentSummary.empty()
                    ? "已恢复到：" + outcome->targetServerName : outcome->environmentSummary;
                SetStatusEx(ccgsl::utf8ToWide(summary), ccgsl::cloud::StatusOrigin::UserAction);
                RenderBackups();
                RefreshServerCards();
                if (outcome->environmentMode == ccgsl::cloud::RestoreEnvironmentMode::Manual) {
                    ShowHandoffEntry(*outcome);
                    ShowCoreFileHandoffDialog(*outcome, /*includeCompletionRecord=*/true);
                    return;
                }
                if (outcome->environmentReady) {
                    m_handoff.active = false;
                    RenderHandoffEntry();
                    const auto ready = ccgsl::trs(L"恢复完成，核心、Java 和启动命令已配置。");
                    SetStatusEx(ready, ccgsl::cloud::StatusOrigin::UserAction);
                    ShowMessage(ccgsl::trs(L"恢复完成"), ready
                        + ccgsl::trs(L"\n请检查设置和 EULA 后手动启动服务器。"));
                    return;
                }
                if (outcome->coreFileMissing.empty()
                    && outcome->environmentMissing.empty()
                    && (!outcome->cloudInit.present || outcome->environmentReady)) {
                    ShowMessage(ccgsl::trs(L"存档已恢复"), ccgsl::utf8ToWide(summary)
                        + L"\n" + coreFileHandoffPreStartText(*outcome)
                        + ccgsl::trs(L"\n远程管理密码需重新设置。 "));
                    return;
                }
                // ★ 缺核心文件 ⇒ **一个**对话框把"恢复完成 + 缺核心文件交接 + 启动前清单"
                //   一次给全(主按钮 = 去补齐、次按钮 = 稍后),同时把**常驻入口**摆到页面上。
                //   为什么合成一个:WinUI 同一个 XamlRoot 只允许一个 ContentDialog —— 原来
                //   连续开两个(先「恢复完成」再「缺核心游戏文件」)⇒ 第二个被平台拒绝,而
                //   原来又被 showDialogTotal 吞掉 ⇒ 承载"显式触发"入口的那个弹窗**永远不
                //   出现**(run11 缺陷)。串行化已由 ui/DialogUtils.h 统一兜住(同根排队),
                //   这里再合一:少一次点击,也让"用户显式触发"紧挨着完成文案。
                ShowHandoffEntry(*outcome);
                ShowCoreFileHandoffDialog(*outcome, /*includeCompletionRecord=*/true);
            });
    }

    // 环境未准备完成时保留重试入口;旧包缺少配方时转入手动修复。
    void CloudSavePage::ShowCoreFileHandoffDialog(const ccgsl::cloud::RestoreOutcome& outcome,
                                                  bool includeCompletionRecord)
    {
        if (!outcome.coreFileMissing.empty() || !outcome.environmentMissing.empty()
            || (outcome.cloudInit.present && !outcome.environmentReady)) {
            // 对话框只出现一次 ⇒ 同时把**常驻入口**摆上:点了「稍后」/ 关掉了也回得来。
            ShowHandoffEntry(outcome);
        }
        ContentDialog dlg;
        ccgsl::ui::applyDialogTheme(dlg);
        const bool smartMode = outcome.environmentMode == ccgsl::cloud::RestoreEnvironmentMode::Smart;
        dlg.Title(box_value(ccgsl::tr(includeCompletionRecord
            ? (smartMode ? L"数据已恢复，环境未完成" : L"存档已恢复") : L"运行环境待补齐")));
        const bool smart = outcome.environmentMode == ccgsl::cloud::RestoreEnvironmentMode::Smart
            && canPrepareCloudEnvironment(outcome.cloudInit);
        dlg.PrimaryButtonText(ccgsl::tr(smart ? L"重试补齐" : L"选择核心和 Java"));
        // 「稍后」= 取消这次交接(可见、可取消):什么都不发生,页面上那条常驻入口还在。
        dlg.CloseButtonText(ccgsl::tr(L"稍后"));
        // 写盘/触发外部流程按"不默认"处理:默认键是取消。
        dlg.DefaultButton(ContentDialogButton::Close);
        dlg.XamlRoot(XamlRoot());
        ccgsl::ui::applyCloudDialogLayout(dlg);

        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(0);
        TextBlock body;
        body.Text(hstring(coreFileHandoffBodyText(outcome, includeCompletionRecord)));
        body.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(body);
        dlg.Content(panel);
        ccgsl::ui::applyDialogTheme(dlg);

        const std::string name = outcome.targetServerName;
        const auto weak = get_weak();
        dlg.PrimaryButtonClick([weak, name](ContentDialog const&, ContentDialogButtonClickEventArgs const&) {
            // ★ 这一步就是"用户显式触发":没点这个按钮,交接动作不会发生。
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                strong->TriggerCoreFileHandoff(name);
            }
        });
        ccgsl::ui::showDialogTotal(dlg);
    }

    // -------------------------------------------------- F1:交接入口的常驻形态 ----

    // 仅使用本次已校验的配方重试,保留进度与取消;不会启动服务器。
    void CloudSavePage::TriggerCoreFileHandoff(const std::string& serverName)
    {
        if (m_handoff.active && m_handoff.outcome.targetServerName == serverName
            && m_handoff.outcome.environmentMode == ccgsl::cloud::RestoreEnvironmentMode::Manual) {
            ccgsl::AppBus::instance().setCurrentServerName(serverName);
            ccgsl::AppBus::instance().requestNav("manager");
            SetStatus(ccgsl::trs(L"请手动配置核心、Java 和启动命令。"));
            return;
        }
        const std::string memoryServer = m_handoff.active ? m_handoff.outcome.targetServerName : std::string();
        const auto memory = m_handoff.active ? m_handoff.outcome.cloudInit : ccgsl::cloud::CloudInitPlan{};
        auto choice = std::make_shared<ccgsl::cloud::CloudRetryPlanChoice>();
        auto unavailable = std::make_shared<bool>(false);
        auto result = std::make_shared<ccgsl::cloud::CloudProvisionResult>();
        runCloudTask(ccgsl::trs(L"正在补齐运行环境…"), true,
            [serverName, memoryServer, memory, choice, unavailable, result](std::string& error,
                const ccgsl::cloud::CloudProgress& progress, const std::atomic<bool>* cancel) {
                // Persisted Manual wins over any older in-memory Smart outcome.
                const auto config = ccgsl::CCGSLServerManager::instance().readServerConfig(serverName);
                if (ccgsl::cloud::cloudRestoreEnvironmentModeFromConfig(config)
                    != ccgsl::cloud::RestoreEnvironmentMode::Smart) {
                    *unavailable = true;
                    return false;
                }
                *choice = ccgsl::cloud::selectCloudRetryPlan(serverName, memoryServer, memory, false, {});
                if (!choice->available()) {
                    ccgsl::cloud::CloudInitPlan saved;
                    std::string savedError;
                    const bool loaded = ccgsl::cloud::loadCloudInitForServer(serverName, saved, savedError);
                    *choice = ccgsl::cloud::selectCloudRetryPlan(serverName, memoryServer, memory, loaded, saved);
                }
                if (cancel && cancel->load()) {
                    result->canceled = true;
                    result->summary = "已取消环境准备";
                    error = result->summary;
                    return false;
                }
                if (!choice->available()) { *unavailable = true; return false; }
                return ccgsl::cloud::provisionCloudRestore(serverName, choice->plan, progress,
                                                           cancel, *result, error);
            },
            [this, serverName, choice, unavailable, result](bool, const std::string& error) {
                if (*unavailable) {
                    ccgsl::AppBus::instance().setCurrentServerName(serverName);
                    ccgsl::AppBus::instance().requestNav("manager");
                    SetStatus(ccgsl::trs(L"请在服务器管理中选择核心和 Java。"));
                    return;
                }
                if (m_handoff.outcome.targetServerName != serverName) m_handoff.outcome = {};
                auto& outcome = m_handoff.outcome;
                outcome.targetServerName = serverName;
                outcome.environmentMode = ccgsl::cloud::RestoreEnvironmentMode::Smart;
                if (choice->available()) outcome.cloudInit = choice->plan;
                m_handoff.active = true;
                outcome.environmentAttempted = result->attempted;
                outcome.environmentReady = result->ready;
                outcome.environmentCanceled = result->canceled;
                outcome.environmentSummary = result->summary.empty()
                    ? (error.empty() ? "存档已保留，运行环境仍待补齐。" : error) : result->summary;
                outcome.environmentMissing = result->missing;
                if (result->ready) {
                    m_handoff.active = false;
                    ShowMessage(ccgsl::trs(L"运行环境已补齐"),
                        ccgsl::trs(L"存档已保留，请在服务器页检查设置和 EULA 后启动。"));
                } else {
                    ShowMessage(ccgsl::trs(L"运行环境待补齐"),
                        ccgsl::utf8ToWide(outcome.environmentSummary));
                }
                SetStatus(ccgsl::utf8ToWide(outcome.environmentSummary));
                RenderHandoffEntry();
                RefreshServerCards();
            });
    }

    void CloudSavePage::ShowHandoffEntry(const ccgsl::cloud::RestoreOutcome& outcome)
    {
        if (outcome.environmentMode != ccgsl::cloud::RestoreEnvironmentMode::Manual
            && outcome.coreFileMissing.empty() && outcome.environmentMissing.empty()
            && (!outcome.cloudInit.present || outcome.environmentReady)) return;
        m_handoff.active = true;
        m_handoff.outcome = outcome;
        RenderHandoffEntry();
    }

    void CloudSavePage::RenderHandoffEntry()
    {
        if (!uiAlive()) {
            return;
        }
        HandoffPanel().Visibility(m_handoff.active ? Visibility::Visible : Visibility::Collapsed);
        if (!m_handoff.active) {
            HandoffTitle().Text(hstring());
            HandoffBody().Text(hstring());
            HandoffPreStart().Text(hstring());
            return;
        }
        const ccgsl::cloud::RestoreOutcome& out = m_handoff.outcome;
        const bool smart = out.environmentMode == ccgsl::cloud::RestoreEnvironmentMode::Smart
            && canPrepareCloudEnvironment(out.cloudInit);
        HandoffTitle().Text(hstring(ccgsl::trs(smart ? L"运行环境待补齐：" : L"手动配置运行环境：")
                                    + ccgsl::utf8ToWide(out.targetServerName)));
        HandoffBody().Text(hstring(ccgsl::utf8ToWide(out.environmentSummary.empty()
            ? "存档已保留，请补齐核心或 Java。" : out.environmentSummary)));
        // ★ 第 9 阶段(启动前置校验)在界面上的**出口**:与「启动」按钮读同一份
        //   restorePreStartCheck 的原文(preStartMissing / preStartSummary)。
        HandoffPreStart().Text(hstring(coreFileHandoffPreStartText(out)));
        HandoffActionButton().Content(box_value(ccgsl::tr(smart ? L"重试补齐" : L"选择核心和 Java")));
    }

    void CloudSavePage::ClearHandoffEntryIfCorePresent(bool corePresent)
    {
        if (!m_handoff.active || !corePresent
            || (m_handoff.outcome.cloudInit.present && !m_handoff.outcome.environmentReady)) {
            return;
        }
        // 核心文件已经在盘上 ⇒ 这条入口自己消失(不是"永久挂着")。
        m_handoff.active = false;
        RenderHandoffEntry();
    }

    void CloudSavePage::HandoffActionButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_handoff.active) {
            return;
        }
        // 常驻入口与对话框主按钮走**同一个**实现:仍然要用户点这一次才会发生。
        TriggerCoreFileHandoff(m_handoff.outcome.targetServerName);
    }

    void CloudSavePage::HandoffRescanButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshServerCards();
        if (m_handoff.active) {
            SetStatus(ccgsl::trs(L"已重新扫描。配置好服务器核心后，待配置提示会自动关闭。"));
        }
    }

    void CloudSavePage::RestoreBackupNow(const std::string& id, const std::string& targetServer)
    {
        runCloudTask(
            ccgsl::trs(L"正在从云端恢复…"), true,
            [id, targetServer](std::string& err, const ccgsl::cloud::CloudProgress& progress,
                               const std::atomic<bool>* cancel) {
                return ccgsl::cloud::restoreBackup(id, targetServer, progress, err, cancel);
            },
            [this, targetServer](bool ok, const std::string& err) {
                if (ok) {
                    // ★ 恢复完成文案**只有一个合成点**(core/CCGSLBackupMsg.h):
                    //   它必须含 kRestoreGuidanceRcon —— §B9.3(b) 把 server.properties
                    //   的 rcon.password 剥成空之后,用户拿到的是一台**没有 RCON 密码**
                    //   的服务器(真机 run10-341:剥离形态下服务器能起来、25575 不监听;
                    //   用备份前原件对照才会监听)。不提这件事 = 静默坏结果,
                    //   core/CCGSLBackupFilter.h:225-227 把这句话本身当成判据。
                    //   状态行与弹窗正文各贴一份(弹窗会被关掉,状态行留着)。
                    SetStatusEx(ccgsl::utf8ToWide(
                                    ccgsl::cloud::restoreCompletionStatusText(targetServer)),
                                ccgsl::cloud::StatusOrigin::UserAction);
                    ShowMessage(ccgsl::trs(L"恢复完成"),
                                ccgsl::utf8ToWide(
                                    ccgsl::cloud::restoreCompletionDialogBody(targetServer)));
                } else {
                    SetStatus(ccgsl::trs(L"恢复失败: ") + ccgsl::utf8ToWide(err));
                    ShowMessage(ccgsl::trs(L"恢复失败"), ccgsl::utf8ToWide(err));
                }
            });
    }
}
