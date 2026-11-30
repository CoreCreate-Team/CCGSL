// CloudSavePageServerCards.cpp - 云存档页的「每台服务器一张卡片」+ 两个入口共用的
// 「按该服务器真实目录自定义备份内容」编辑器(SPEC P5 卡片 UI / P7 目录树勾选)。
//
// 从 CloudSavePage.xaml.cpp 按**变更轴**拆出(与 CloudSavePageCards.cpp 同一做法:
// 那边的轴是"备份列表行 + 行内三个动作",这边的轴是"服务器卡片 + 备份内容编辑器")。
//
// 六条硬约束(与页文件一致,后四条是本文件专属的):
//   1. 只调用冻结接口 + P2 的适配层(core/CCGSLBackupContentStore.h)。**落盘只有
//      saveBackupContentForServer 一个入口**(读 → 改 → 写;那一层已经保证只碰
//      extra_data.backup_content);这里绝不自己拼 json 去写用户的配置文件。
//   2. **文件系统绝不碰 UI 线程**:serverDir / is_directory / 目录递归列举 / 每服务器
//      配置解析全部在 AppBus::runWorker 上做(仓库实测:基岩版数千小文件的全量递归
//      列举曾阻塞 UI 线程导致卡死,生产反馈 #1/#15,见 ui/Pages/ServerFilesPage.xaml.cpp:34-38)。
//   3. 判定只有一份:卡片状态由 core/CCGSLBackupTree.h 的 deriveServerCardState()
//      派生、树的三态由 nodeCheckState() 给、勾选变内容由 contentToggledNode*() 算。
//      本文件只摆控件与转发事件 —— 一个判断都不许在这里写第二遍。
//   4. 弹窗**只**用 ui::showDialogTotal(ui/DialogUtils.h);取值一律发生在
//      PrimaryButtonClick 里(弹窗关闭后其内容会被撕掉;本仓踩过的坑见
//      CloudSavePageCards.cpp:10-13)。**保存前先比 backupContentChanged()**:
//      用户只是打开看了一眼就点保存,不许把"这台服务器还没有意见"写成"两个空清单"。
//   5. 编辑器是**唯一实现**(ui/Pages/BackupContentEditor.h):云存档页的卡片与设置页的
//      自动备份列表都调 ccgsl::ui::showBackupContentEditor() ⇒ 两个入口编辑的必然是
//      同一份 backup_content(用户的原话:「在备份前可以选择/或者在设置自动备份前选择」)。
//   6. 勾选树是**代码构建**的扁平列表(不是 XAML TreeView):每行一个复选框 + 一个
//      展开按钮,缩进表示层级。键盘可完全操作(空格勾选 / 上下键在行间移动 / 左右键
//      展开收起)、焦点用框架自带的可视焦点、状态既有字形也有文字(不许只靠颜色)。

#include "pch.h"
#include "CloudSavePage.xaml.h"
#if __has_include("CloudSavePage.g.cpp")
#include "CloudSavePage.g.cpp"
#endif

#include "core/CCGSLBackupContentStore.h"
#include "core/CCGSLBackupMsg.h"
#include "core/CCGSLRestoreFlow.h" // P8:改名归属判定(纯逻辑,单一来源)
#include "core/CCGSLBackupTree.h"
#include "core/CCGSLBackupTreeScan.h"
#include "core/CCGSLCloudBackupStore.h"
#include "core/CCGSLCloudParts.h"
#include "core/CCGSLCloudRetryPlan.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLEncoding.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "ui/ActionGuard.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/Pages/BackupCardChrome.h"
#include "ui/Pages/BackupContentEditor.h"
#include "ui/Pages/CloudUploadModeDialog.h"
#include "core/CCGSLCloudUploadTarget.h"

#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Input;
using namespace Microsoft::UI::Xaml::Media;

// H()/lookupBrush() 的单一来源(ui/Pages/PageHelpers.h)。**在文件作用域**包含:
// 本 TU 里有两处使用者(下面 ccgsl::ui 的编辑器 + winrt::CCGSL::implementation 的卡片),
// 放到文件作用域的匿名命名空间里两边都找得到(非限定查找会走到全局名字空间)。
namespace {
#include "PageHelpers.h"
}

// ============================================================================
// 备份内容编辑器(唯一实现;两个入口共用)
// ============================================================================

namespace ccgsl::ui {

// 为什么这里要补一条 using-directive(而不是照抄页面侧):
//   本 TU 的小工具**刻意放在文件作用域**(编辑器与页面两侧共用),而页面侧的
//   Detail.h 是**在 `namespace winrt::CCGSL::implementation` 内部**被包含的
//   (见 ui/Pages/CloudSavePageDetail.h 的 1-6 行约定)—— 那个作用域里
//   `IInspectable` 能通过 winrt 名字空间解析,而 `ccgsl::ui` 这个作用域**不能**:
//   全局只有 `using namespace winrt;`,而 `IInspectable` 实际住在
//   `winrt::Windows::Foundation` 里,不在 `winrt` 本身。
//   不补它的后果(MSVC 实测):`[...](IInspectable const&, RoutedEventArgs const&)`
//   里 `IInspectable` 不是类型 ⇒ C2187「此处出现意外的 IInspectable」+ C3878/C2059/
//   C3329 连锁,一个 TU 报 106 条,而且报错位置全是 lambda —— 看不出真因。
using namespace winrt::Windows::Foundation;

namespace {

// 一次弹窗会话的全部可变状态。用 shared_ptr 的原因:每个节点的勾选/展开都是
// "用户动作 ⇒ 纯逻辑改 working ⇒ 全量重算界面",而**模型只有一份**(working)。
// 取值发生在 PrimaryButtonClick,但取的是 working —— 不去回读控件的三态
// (回读要替"部分勾选(null)"猜一个意思,那种猜法就是两套真相的开端)。
struct TreeRowUI {
    const ccgsl::cloud::BackupTreeNode* node = nullptr;
    int depth = 0;
    std::string path;
    Grid container{ nullptr };
    CheckBox box{ nullptr };   // 不可勾选的节点:同样有框,但 IsEnabled(false)
    Button toggle{ nullptr };  // 展开/收起(只有含子项才有,否则 nullptr)
    TextBlock state{ nullptr };// 「已勾选 / 部分勾选(勾了一半) / 未勾选 / 不可勾选:<规则原文>」
};

struct TreeEditor {
    std::string serverName;
    bool readOnly = false;
    bool previewOnly = false;
    ccgsl::cloud::BackupContent working;
    ccgsl::cloud::BackupContent initial;  // 打开那一刻的内容(判断"到底改没改")
    ccgsl::cloud::MigrationInputs migrationInputs; // 首次实际编辑时保留隐式默认选择
    std::shared_ptr<ccgsl::cloud::BackupTree> tree;
    std::vector<std::shared_ptr<TreeRowUI>> rows;  // DFS 显示顺序
    std::vector<std::string> expanded;             // 展开的目录路径
    TextBlock summary{ nullptr };
    TextBlock status{ nullptr };
    TextBox extraBox{ nullptr };
    StackPanel includePanel{ nullptr };
    StackPanel excludePanel{ nullptr };
};

bool isExpanded(const TreeEditor& ed, const std::string& path)
{
    return std::find(ed.expanded.begin(), ed.expanded.end(), path) != ed.expanded.end();
}

void setExpanded(const std::shared_ptr<TreeEditor>& ed, const std::string& path, bool open)
{
    if (!ed) {
        return;
    }
    const auto it = std::find(ed->expanded.begin(), ed->expanded.end(), path);
    if (open && it == ed->expanded.end()) {
        ed->expanded.push_back(path);
    } else if (!open && it != ed->expanded.end()) {
        ed->expanded.erase(it);
    }
}

// 行可见性:DFS 顺序下,某行可见 ⟺ 它在路径栈里的每个祖先都处于展开态。
void relayoutTreeEditor(const std::shared_ptr<TreeEditor>& ed)
{
    if (!ed) {
        return;
    }
    std::vector<std::string> ancestors;
    for (const auto& row : ed->rows) {
        if (static_cast<int>(ancestors.size()) > row->depth) {
            ancestors.resize(static_cast<size_t>(row->depth));
        }
        bool visible = true;
        for (const std::string& a : ancestors) {
            if (!isExpanded(*ed, a)) {
                visible = false;
                break;
            }
        }
        row->container.Visibility(visible ? Visibility::Visible : Visibility::Collapsed);
        ancestors.push_back(row->path);
    }
}

// 行的三态/文案全量重算(模型是 working,**不读控件** ⇒ 不存在"控件与模型不同步")。
void refreshTreeEditor(const std::shared_ptr<TreeEditor>& ed)
{
    if (!ed || !ed->tree) {
        return;
    }
    const ccgsl::cloud::BackupSelection sel =
        ccgsl::cloud::selectionFromBackupContent(ed->working);
    for (const auto& row : ed->rows) {
        if (!row->node) {
            continue;
        }
        const ccgsl::cloud::NodeCheck st = ccgsl::cloud::nodeCheckState(*row->node, sel);
        std::wstring text;
        if (!row->node->checkable) {
            // 不可勾选:写出**原因原文**(§C-7 要求给出原因;原因串来自过滤器的规则表,
            // 不在这里另编一句)。
            text = ccgsl::trs(L"已排除");
            ToolTipService::SetToolTip(row->state,
                box_value(hstring(ccgsl::utf8ToWide(row->node->reason))));
        } else {
            text = ccgsl::utf8ToWide(ccgsl::cloud::nodeCheckText(st));
            if (st == ccgsl::cloud::NodeCheck::Partial) {
                text += ccgsl::trs(L"（仅选中部分子项）");
            }
        }
        row->state.Text(hstring(text));
        if (row->box) {
            // 三态写法必须走 IsChecked 的**公开转换**:bool 与 nullptr 各自有公开构造
            // (Windows.Foundation.1.h 的 IReference<T>:nullptr_t / T const&);
            // 不能用 box_value()(它返回 IInspectable,转到 IReference<bool> 只有**私有**构造,
            // MSVC 报 C2248 并连带把后面整段 lambda 解析带崩)。
            try {
                if (st == ccgsl::cloud::NodeCheck::Checked) {
                    row->box.IsChecked(true);
                } else if (st == ccgsl::cloud::NodeCheck::Unchecked) {
                    row->box.IsChecked(false);
                } else {
                    row->box.IsChecked(nullptr); // 半勾:三态里的"不确定"
                }
            } catch (...) {
            }
            // 可访问性:屏幕阅读器要能听到"名字 + 状态"(状态不许只靠颜色/字形)。
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                row->box, hstring(ccgsl::utf8ToWide(row->node->name) + L" " + text));
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetHelpText(
                row->box,
                hstring(row->node->checkable
                            ? ccgsl::trs(L"空格键选择或取消选择，上下方向键切换项目，左右方向键展开或收起。")
                            : text));
        }
    }
    if (ed->summary) {
        const ccgsl::cloud::TreeStats stats = ccgsl::cloud::treeStats(ed->tree->root, sel);
        std::wstring line = ccgsl::trs(L"已选 ") + std::to_wstring(stats.checked) + L" / "
                            + std::to_wstring(stats.checkable) + ccgsl::trs(L" 项，自动排除日志和缓存。");
        ed->summary.Text(hstring(line));
    }
}

// 额外清单(用户自己敲的相对路径)重建:每项一行 + 一个「移除」。
void rebuildExtraLists(const std::shared_ptr<TreeEditor>& ed)
{
    if (!ed) {
        return;
    }
    const auto fill = [&ed](const StackPanel& panel, const std::vector<std::string>& list,
                            bool isInclude) {
        if (!panel) {
            return;
        }
        panel.Children().Clear();
        if (list.empty()) {
            TextBlock none;
            none.Text(ccgsl::tr(isInclude ? L"(没有额外包含项)" : L"(没有额外排除项)"));
            none.Opacity(0.6);
            none.FontSize(12);
            panel.Children().Append(none);
            return;
        }
        for (const std::string& item : list) {
            Grid row;
            ColumnDefinition c0;
            c0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            row.ColumnDefinitions().Append(c0);
            ColumnDefinition c1;
            c1.Width(GridLengthHelper::Auto());
            row.ColumnDefinitions().Append(c1);
            TextBlock label;
            label.Text(hstring(ccgsl::utf8ToWide(item)));
            label.FontSize(12);
            label.TextWrapping(TextWrapping::Wrap);
            label.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(label, 0);
            row.Children().Append(label);
            Button remove;
            remove.Content(box_value(ccgsl::tr(L"移除")));
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                remove, hstring(ccgsl::trs(L"移除清单项 ") + ccgsl::utf8ToWide(item)));
            const std::string path = item;
            const bool include = isInclude;
            remove.Click([ed, path, include](IInspectable const&, RoutedEventArgs const&) {
                if (!ed) {
                    return;
                }
                if (ccgsl::cloud::contentRemoveListEntry(
                        include ? ed->working.include : ed->working.exclude, path)) {
                    if (ed->status) {
                        ed->status.Text(hstring(ccgsl::trs(L"已从路径列表移除。")));
                    }
                    refreshTreeEditor(ed);
                    rebuildExtraLists(ed);
                }
            });
            Grid::SetColumn(remove, 1);
            row.Children().Append(remove);
            panel.Children().Append(row);
        }
    };
    fill(ed->includePanel, ed->working.include, true);
    fill(ed->excludePanel, ed->working.exclude, false);
}

// UI 线程那一步:摆控件 + 交互 + 保存。tree/scanError 都是后台线程的成果。
void buildEditorDialog(const std::shared_ptr<TreeEditor>& ed, const BackupEditorHooks& hooks,
                       const winrt::Microsoft::UI::Xaml::XamlRoot& root,
                       const std::string& scanError, const std::string& buildError,
                       const std::string& cardDetail)
{
    ContentDialog dlg;
    ccgsl::ui::applyDialogTheme(dlg);
    dlg.Title(box_value(ccgsl::trs(L"备份内容:") + ccgsl::utf8ToWide(ed->serverName)));
    dlg.PrimaryButtonText(ccgsl::tr(L"保存"));
    dlg.CloseButtonText(ccgsl::tr(L"取消"));
    dlg.DefaultButton(ContentDialogButton::Close); // 写盘的动作不当默认键
    dlg.XamlRoot(root);
    ccgsl::ui::applyCloudDialogLayout(dlg);
    Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(dlg, L"BackupContentEditorDialog");
    const auto accepted = std::make_shared<bool>(false);
    dlg.Closed([hooks, accepted](ContentDialog const&, ContentDialogClosedEventArgs const&) {
        if (!*accepted && hooks.onCancelled) {
            hooks.onCancelled();
        }
    });
    dlg.PrimaryButtonClick([ed, hooks, accepted](ContentDialog const&,
                                       ContentDialogButtonClickEventArgs const& args) {
        try {
            if (ed->readOnly) {
                args.Cancel(true);
                if (hooks.status) {
                    hooks.status(ccgsl::trs(L"配置只读，无法保存。"));
                }
                return;
            }
            // **用户只是打开看了一眼就点保存** ⇒ 一个字节都不写。
            // 这不只是省一次 IO:present=false(这台服务器还没有自己的意见)时写下去
            // 会变成"有意见且全不选",与 §B11 判据 8④ 正面冲突
            // (core/CCGSLBackupTree.h 的 backupContentChanged() 就是为这条存在的)。
            if (!ccgsl::cloud::backupContentChanged(ed->initial, ed->working)) {
                if (hooks.status) {
                    hooks.status(ccgsl::trs(L"目录设置没有更改。"));
                }
                *accepted = true;
                if (hooks.onAccepted) hooks.onAccepted(ed->serverName, ed->working);
                return;
            }
            std::string error;
            if (!ed->previewOnly
                && !ccgsl::cloud::saveBackupContentForServer(ed->serverName, ed->working, error)) {
                args.Cancel(true);
                if (hooks.status) {
                    hooks.status(ccgsl::trs(L"保存备份内容失败: ") + ccgsl::utf8ToWide(error)
                                 + ccgsl::trs(L"（服务器配置保持不变）"));
                }
                return;
            }
            if (!ed->previewOnly) {
                ccgsl::CCGSLLogger::instance().info("cloudsave: backup content saved name-len="
                                                    + std::to_string(ed->serverName.size()));
            }
            if (hooks.status) {
                hooks.status(ed->previewOnly ? ccgsl::trs(L"已确认目录预览，未写入文件。")
                    : ccgsl::trs(L"已保存「") + ccgsl::utf8ToWide(ed->serverName)
                        + ccgsl::trs(L"」的目录设置。"));
            }
            if (!ed->previewOnly && hooks.onSaved) {
                hooks.onSaved(ed->serverName);
            }
            *accepted = true;
            if (hooks.onAccepted) hooks.onAccepted(ed->serverName, ed->working);
        } catch (...) {
        }
    });

    StackPanel panel;
    panel.Spacing(8);
    panel.MinWidth(0);
    panel.HorizontalAlignment(HorizontalAlignment::Stretch);

    ed->summary = TextBlock();
    ed->summary.FontSize(12);
    ed->summary.Opacity(0.8);
    ed->summary.TextWrapping(TextWrapping::Wrap);
    panel.Children().Append(ed->summary);

    // 只读/异常原因必须**响亮**(§B8.6:配置读不出来时只读、不许静默回退成默认值)。
    if (ed->readOnly || !cardDetail.empty() || !scanError.empty() || !buildError.empty()) {
        std::wstring note;
        if (ed->readOnly) {
            note += ccgsl::trs(L"无法读取此服务器的备份设置，或设置格式有误。为保留原有选择，当前仅供查看。");
        }
        if (!cardDetail.empty()) {
            note += (note.empty() ? L"" : L"\n");
            note += ccgsl::utf8ToWide(cardDetail);
        }
        if (!scanError.empty()) {
            note += (note.empty() ? L"" : L"\n");
            note += ccgsl::trs(L"目录扫描:") + ccgsl::utf8ToWide(scanError);
        }
        if (!buildError.empty()) {
            note += (note.empty() ? L"" : L"\n");
            note += ccgsl::trs(L"目录树:") + ccgsl::utf8ToWide(buildError);
        }
        TextBlock warn;
        warn.Text(hstring(note));
        warn.TextWrapping(TextWrapping::Wrap);
        warn.FontSize(12);
        warn.Opacity(0.9);
        panel.Children().Append(warn);
    }

    // ---- 批量动作 ------------------------------------------------------------
    {
        StackPanel bar;
        bar.Orientation(Orientation::Horizontal);
        bar.Spacing(8);
        const auto addAction = [&bar, ed](const wchar_t* label, auto fn) {
            Button b;
            b.Content(box_value(ccgsl::tr(label)));
            b.Click([ed, fn](IInspectable const&, RoutedEventArgs const&) {
                if (ed->readOnly) {
                    return;
                }
                fn(ed);
                refreshTreeEditor(ed);
                rebuildExtraLists(ed);
            });
            bar.Children().Append(b);
        };
        addAction(L"全选", [](const std::shared_ptr<TreeEditor>& e) {
            e->working = ccgsl::cloud::contentSelectAll(e->working, e->tree->root);
        });
        addAction(L"取消全选", [](const std::shared_ptr<TreeEditor>& e) {
            e->working = ccgsl::cloud::contentSelectNone(e->working, e->tree->root);
        });
        addAction(L"全部展开", [](const std::shared_ptr<TreeEditor>& e) {
            for (const auto& row : e->rows) {
                if (row->toggle) {
                    setExpanded(e, row->path, true);
                    row->toggle.Content(box_value(ccgsl::tr(L"-")));
                }
            }
            relayoutTreeEditor(e);
        });
        addAction(L"全部收起", [](const std::shared_ptr<TreeEditor>& e) {
            e->expanded.clear();
            for (const auto& row : e->rows) {
                if (row->toggle) {
                    row->toggle.Content(box_value(ccgsl::tr(L"+")));
                }
            }
            relayoutTreeEditor(e);
        });
        panel.Children().Append(bar);
    }

    // ---- 勾选树(代码构建的扁平列表:缩进 + 复选框 + 展开按钮)------------------
    StackPanel treePanel;
    treePanel.Spacing(2);

    const auto addRow = [&](const std::shared_ptr<TreeEditor>& e,
                            const ccgsl::cloud::BackupTreeNode& n, int depth) {
        auto row = std::make_shared<TreeRowUI>();
        row->node = &n;
        row->depth = depth;
        row->path = n.path;

        Grid g;
        g.Margin(ThicknessHelper::FromLengths(static_cast<double>(depth) * 16.0, 1, 0, 1));
        ColumnDefinition c0;
        c0.Width(GridLengthHelper::FromPixels(28));
        g.ColumnDefinitions().Append(c0);
        ColumnDefinition c1;
        c1.Width(GridLengthHelper::FromPixels(24));
        g.ColumnDefinitions().Append(c1);
        ColumnDefinition c2;
        c2.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
        g.ColumnDefinitions().Append(c2);
        ColumnDefinition c3;
        c3.Width(GridLengthHelper::Auto());
        g.ColumnDefinitions().Append(c3);

        if (!n.children.empty()) {
            Button toggle;
            toggle.Content(box_value(ccgsl::tr(L"+")));
            toggle.FontSize(12);
            toggle.Padding(ThicknessHelper::FromLengths(4, 0, 4, 0));
            toggle.Width(26);
            toggle.HorizontalAlignment(HorizontalAlignment::Left);
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                toggle, hstring(ccgsl::trs(L"展开/收起 ") + ccgsl::utf8ToWide(n.name)));
            toggle.Click([e, row](IInspectable const& sender, RoutedEventArgs const&) {
                const bool open = !isExpanded(*e, row->path);
                setExpanded(e, row->path, open);
                if (const auto btn = sender.try_as<Button>()) {
                    btn.Content(box_value(ccgsl::tr(open ? L"-" : L"+")));
                }
                relayoutTreeEditor(e);
            });
            row->toggle = toggle;
            Grid::SetColumn(toggle, 0);
            g.Children().Append(toggle);
        }

        CheckBox box;
        box.IsThreeState(true);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(
            box, hstring(L"BackupContentNode:" + ccgsl::utf8ToWide(n.path)));
        box.IsEnabled(n.checkable && !e->readOnly);
        box.MinWidth(0);
        if (!n.checkable) {
            // 不可勾选(内置排除/链接):框留着(表示"这一项不参与"),点不动,
            // 原因写在右边。**不是**把它藏起来 —— 藏起来用户就不知道包里少了什么。
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetHelpText(
                box, hstring(ccgsl::utf8ToWide(n.reason)));
        }
        // 勾选请求:不读控件的三态(见文件头第 6 条),按**模型当前状态**决定意图 ——
        // 已勾选的点击 = 取消整棵子树;其余情况 = 勾上(部分勾选点一下就全勾)。
        const std::string path = n.path;
        box.Click([e, path](IInspectable const&, RoutedEventArgs const&) {
            if (e->readOnly) {
                return;
            }
            std::function<const ccgsl::cloud::BackupTreeNode*(const ccgsl::cloud::BackupTreeNode&)>
                find = [&](const ccgsl::cloud::BackupTreeNode& cur)
                -> const ccgsl::cloud::BackupTreeNode* {
                if (cur.path == path) {
                    return &cur;
                }
                for (const auto& child : cur.children) {
                    if (const auto* hit = find(child)) {
                        return hit;
                    }
                }
                return nullptr;
            };
            const ccgsl::cloud::BackupTreeNode* node = find(e->tree->root);
            if (node == nullptr) {
                return;
            }
            const ccgsl::cloud::BackupSelection sel =
                ccgsl::cloud::selectionFromBackupContent(e->working);
            const bool nowChecked =
                ccgsl::cloud::nodeCheckState(*node, sel) == ccgsl::cloud::NodeCheck::Checked;
            const auto candidate = ccgsl::cloud::materializeDefaultsForEditor(
                e->working, e->migrationInputs);
            e->working = ccgsl::cloud::contentToggledNodeInTree(candidate, e->tree->root, *node,
                                                                !nowChecked);
            refreshTreeEditor(e);
            rebuildExtraLists(e);
        });
        row->box = box;
        Grid::SetColumn(box, 1);
        g.Children().Append(box);

        TextBlock label;
        label.Text(hstring(ccgsl::utf8ToWide(n.name + (n.isDir ? "/" : ""))));
        label.VerticalAlignment(VerticalAlignment::Center);
        label.TextTrimming(TextTrimming::CharacterEllipsis);
        Grid::SetColumn(label, 2);
        g.Children().Append(label);

        TextBlock state;
        state.FontSize(12);
        state.Opacity(0.75);
        state.TextWrapping(TextWrapping::Wrap);
        state.VerticalAlignment(VerticalAlignment::Center);
        state.MaxWidth(260);
        row->state = state;
        Grid::SetColumn(state, 3);
        g.Children().Append(state);

        row->container = g;
        treePanel.Children().Append(g);
        e->rows.push_back(row);
    };

    std::function<void(const ccgsl::cloud::BackupTreeNode&, int)> walk =
        [&](const ccgsl::cloud::BackupTreeNode& n, int depth) {
            // 根自己不是一行(它不是一个可勾选项)。
            for (const auto& child : n.children) {
                addRow(ed, child, depth);
                walk(child, depth + 1);
            }
        };
    walk(ed->tree->root, 0);

    ScrollViewer scroller;
    scroller.Content(treePanel);
    scroller.MaxHeight(360);
    scroller.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    scroller.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
    scroller.HorizontalScrollMode(ScrollMode::Disabled);
    panel.Children().Append(scroller);

    // 默认**全部收起**(用户要求:打开勾选树时顶层条目可见、所有文件夹处于收起状态,
    // 按需展开)。ed->expanded 从空开始 ⇒ 这里**故意什么都不做**(以前这处是"顶层默认展开",
    // 已按新要求去掉)。
    //
    // 收起状态**不能**让用户看不出"底下已经勾了什么":每一行的状态文本由
    // refreshTreeEditor() 用 nodeCheckState() 从**模型**算三态(与展开与否无关)——
    // 子孙被勾而自己没全勾 ⇒ 父行显示「部分勾选(勾了一半)」。这条不是这里实现的
    // (实现只有一份,在 core/CCGSLBackupTree.h),本文件只负责摆控件。
    // 展开状态**不持久化**:每次打开都是可预期的收起态,也不新造设置存储。

    // ---- 键盘可完全操作(空格勾选 / 上下移动 / 左右展开收起)--------------------
    for (size_t i = 0; i < ed->rows.size(); ++i) {
        const auto& row = ed->rows[i];
        if (!row->box) {
            continue;
        }
        const auto focusRow = [ed](size_t from, int step) {
            for (int j = static_cast<int>(from) + step;
                 j >= 0 && j < static_cast<int>(ed->rows.size()); j += step) {
                const auto& cand = ed->rows[static_cast<size_t>(j)];
                if (cand->container.Visibility() != Visibility::Visible) {
                    continue;
                }
                if (cand->box && cand->box.IsEnabled()) {
                    cand->box.Focus(FocusState::Keyboard);
                    return;
                }
                if (cand->toggle) {
                    cand->toggle.Focus(FocusState::Keyboard);
                    return;
                }
            }
        };
        row->box.KeyDown([ed, i, focusRow, row](IInspectable const&, KeyRoutedEventArgs const& e) {
            if (e.Key() == Windows::System::VirtualKey::Up) {
                focusRow(i, -1);
                e.Handled(true);
                return;
            }
            if (e.Key() == Windows::System::VirtualKey::Down) {
                focusRow(i, +1);
                e.Handled(true);
                return;
            }
            if (e.Key() == Windows::System::VirtualKey::Right && row->toggle) {
                setExpanded(ed, row->path, true);
                row->toggle.Content(box_value(ccgsl::tr(L"-")));
                relayoutTreeEditor(ed);
                e.Handled(true);
                return;
            }
            if (e.Key() == Windows::System::VirtualKey::Left && row->toggle) {
                setExpanded(ed, row->path, false);
                row->toggle.Content(box_value(ccgsl::tr(L"+")));
                relayoutTreeEditor(ed);
                e.Handled(true);
            }
        });
    }

    // ---- 额外包含 / 额外排除(§C-7 的双向判据里的另一半,必须仍然可用)---------
    {
        Expander advanced;
        advanced.Header(box_value(ccgsl::tr(L"高级选项")));
        advanced.IsExpanded(false);
        advanced.HorizontalAlignment(HorizontalAlignment::Stretch);
        advanced.HorizontalContentAlignment(HorizontalAlignment::Stretch);
        StackPanel advancedPanel;
        advancedPanel.Spacing(8);
        TextBox input;
        input.MinWidth(0);
        input.HorizontalAlignment(HorizontalAlignment::Stretch);
        input.PlaceholderText(ccgsl::tr(L"相对路径，例如 config/custom.yml"));
        ed->extraBox = input;
        advancedPanel.Children().Append(input);
        Grid actions;
        actions.ColumnSpacing(8);
        for (int i = 0; i < 2; ++i) {
            ColumnDefinition column;
            column.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            actions.ColumnDefinitions().Append(column);
        }
        const auto addBtn = [&actions, ed](const wchar_t* label, bool include, int column) {
            Button b;
            b.Content(box_value(ccgsl::tr(label)));
            b.HorizontalAlignment(HorizontalAlignment::Stretch);
            b.Click([ed, include](IInspectable const&, RoutedEventArgs const&) {
                if (ed->readOnly || !ed->extraBox) {
                    return;
                }
                const std::string raw = winrt::to_string(ed->extraBox.Text());
                std::string error;
                auto candidate = ccgsl::cloud::materializeDefaultsForEditor(
                    ed->working, ed->migrationInputs);
                const bool ok =
                    include ? ccgsl::cloud::contentAddExtraInclude(candidate, raw, error)
                            : ccgsl::cloud::contentAddExtraExclude(candidate, raw, error);
                if (ed->status) {
                    // 拒绝也要**响亮**(安静收下才危险:用户以为加上了,包里其实没有)。
                    ed->status.Text(
                        hstring(ok ? ccgsl::trs(L"已加入清单。")
                                   : ccgsl::trs(L"没有加入:") + ccgsl::utf8ToWide(error)));
                }
                if (ok) {
                    ed->working = candidate;
                    ed->extraBox.Text(L"");
                    refreshTreeEditor(ed);
                    rebuildExtraLists(ed);
                }
            });
            Grid::SetColumn(b, column);
            actions.Children().Append(b);
        };
        addBtn(L"包含", true, 0);
        addBtn(L"排除", false, 1);
        advancedPanel.Children().Append(actions);
        ed->status = TextBlock();
        ed->status.FontSize(12);
        ed->status.Opacity(0.85);
        ed->status.TextWrapping(TextWrapping::Wrap);
        advancedPanel.Children().Append(ed->status);

        ed->includePanel = StackPanel();
        ed->includePanel.Spacing(2);
        ed->excludePanel = StackPanel();
        ed->excludePanel.Spacing(2);
        TextBlock includeTitle;
        includeTitle.Text(ccgsl::tr(L"包含路径"));
        includeTitle.FontSize(12);
        advancedPanel.Children().Append(includeTitle);
        advancedPanel.Children().Append(ed->includePanel);
        TextBlock excludeTitle;
        excludeTitle.Text(ccgsl::tr(L"排除路径"));
        excludeTitle.FontSize(12);
        advancedPanel.Children().Append(excludeTitle);
        advancedPanel.Children().Append(ed->excludePanel);
        advanced.Content(advancedPanel);
        panel.Children().Append(advanced);
    }

    dlg.Content(panel);
    ccgsl::ui::applyDialogTheme(dlg);

    refreshTreeEditor(ed);
    rebuildExtraLists(ed);
    relayoutTreeEditor(ed);
    ccgsl::ui::showDialogTotal(dlg);
}

} // namespace

bool showBackupContentEditorPreview(const winrt::Microsoft::UI::Xaml::XamlRoot& root,
                                    const std::vector<ccgsl::cloud::TreeInputEntry>& entries,
                                    const ccgsl::cloud::BackupContent& content,
                                    const BackupEditorHooks& hooks)
{
    if (!root) return false;
    auto ed = std::make_shared<TreeEditor>();
    ed->serverName = "目录选择预览";
    ed->previewOnly = true;
    ed->working = content;
    ed->initial = content;
    ed->tree = std::make_shared<ccgsl::cloud::BackupTree>();
    std::string error;
    if (!ccgsl::cloud::buildBackupTree(entries, ccgsl::cloud::TreeLimits(),
            ccgsl::cloud::selectionFromBackupContent(content), *ed->tree, error)) return false;
    buildEditorDialog(ed, hooks, root, {}, {}, {});
    return true;
}

bool showBackupContentEditor(const winrt::Microsoft::UI::Xaml::XamlRoot& root,
                             const std::string& serverName, const BackupEditorHooks& hooks)
{
    if (serverName.empty() || !root) {
        return false;
    }
    ccgsl::AppBus::instance().runWorker([serverName, hooks, root]() {
        // ---- 后台线程:解析权威选择(含一次性迁移)+ 目录扫描 + 建树 ----
        ccgsl::CCGSLServerManager& manager = ccgsl::CCGSLServerManager::instance();
        const std::string dir = manager.serverDir(serverName);
        ccgsl::cloud::SelectionResolution r;
        std::string resolveError;
        const std::vector<std::string> worlds = ccgsl::cloud::worldDirsForServer(dir);
        const bool resolved =
            ccgsl::cloud::resolveBackupSelectionForServer(serverName, worlds, r, resolveError);
        const ccgsl::cloud::TreeScanResult scan = ccgsl::cloud::scanServerDirForBackupTree(dir);
        auto tree = std::make_shared<ccgsl::cloud::BackupTree>();
        std::string buildError;
        ccgsl::cloud::buildBackupTree(scan.entries, ccgsl::cloud::TreeLimits(), r.sel, *tree,
                                      buildError);

        ccgsl::AppBus::instance().dispatch([serverName, hooks, root, r, resolved, resolveError,
                                            scan, buildError, tree, worlds]() {
            try {
                auto ed = std::make_shared<TreeEditor>();
                ed->serverName = serverName;
                ed->readOnly = !resolved || r.contentCorrupt;
                ed->working = r.content;
                ed->migrationInputs.worldDirs = worlds;
                ed->tree = tree;
                ed->initial = ed->working;
                // 读不出配置时:树下显示的是**默认规则**(拿不到用户的真实打算)——
                // 必须把这一点写出来,否则用户会以为看到的就是即将打包的内容。
                const std::string detail =
                    resolved ? r.detail
                             : (resolveError
                                + ccgsl::wideToUtf8(ccgsl::trs(L"\n无法读取此服务器的设置。下方仅预览默认备份规则，现有设置保持不变。")));
                buildEditorDialog(ed, hooks, root, scan.error, buildError, detail);
            } catch (...) {
                if (hooks.status) {
                    try {
                        hooks.status(ccgsl::trs(L"无法打开备份内容设置，请重新打开此页面。"));
                    } catch (...) {
                    }
                }
            }
        });
    });
    return true;
}

} // namespace ccgsl::ui

// ============================================================================
// 云存档页:服务器卡片 / 备份前确认 / 保存后刷新
// ============================================================================

namespace winrt::CCGSL::implementation
{
#include "CloudSavePageDetail.h"

// ------------------------------------------------------------------ 卡片骨架 ----

namespace {

// 窄窗单列，宽窗等分两列；列宽使用整行可用空间，不再封顶留下大块空白。
// 316 包括卡片正文的300 DIP和左右各8 DIP边距。单张服务器也填满一行。
void applyServerCardColumns(const ItemsControl& list)
{
    using winrt::Microsoft::UI::Xaml::Controls::ItemsWrapGrid;
    constexpr double kMinSlotWidth = 316.0;
    if (!list) {
        return;
    }
    const ItemsWrapGrid panel = list.ItemsPanelRoot().try_as<ItemsWrapGrid>();
    if (!panel) {
        return; // 面板还没建出来(布局前):SizeChanged 会再来一次
    }
    const double avail = list.ActualWidth();
    if (!(avail > 0.0)) {
        return;
    }
    const bool twoColumns = list.Items().Size() > 1 && avail >= kMinSlotWidth * 2.0;
    const double width = std::floor(avail / (twoColumns ? 2.0 : 1.0));
    if (width > 0.0 && std::abs(panel.ItemWidth() - width) >= 0.5) {
        panel.ItemWidth(width);
    }
}

} // namespace

void CloudSavePage::BuildServerCardList()
{
    ServerCardList().Items().Clear();
    m_cards.clear();
    ServersLabel().Text(ccgsl::tr(
        L"勾选要备份的服务器，上传前可选择备份方式。"));
    ServersEmptyText().Text(ccgsl::tr(L"正在读取服务器列表…"));
    ServersEmptyText().Visibility(Visibility::Visible);
    ApplyPresetButton().IsEnabled(false);
    // 列宽随窗口走(ItemsPanelRoot 要布局后才有 ⇒ 挂一次 SizeChanged,并立刻试算一次)。
    if (!m_cardColumnsHooked) {
        m_cardColumnsHooked = true;
        const auto weak = get_weak();
        ServerCardList().SizeChanged([weak](IInspectable const& sender,
                                            SizeChangedEventArgs const&) {
            if (!weak.get()) {
                return;
            }
            try {
                applyServerCardColumns(sender.try_as<ItemsControl>());
            } catch (...) {
            }
        });
    }
    try {
        applyServerCardColumns(ServerCardList());
    } catch (...) {
    }
}

void CloudSavePage::RefreshServerCards()
{
    const int epoch = ++m_cardEpoch;
    m_cardScanInFlight = true;
    const std::vector<std::string> names = LocalServerNames();
    if (names.empty()) {
        ServerCardList().Items().Clear();
        m_cards.clear();
        ServersEmptyText().Text(
            ccgsl::tr(L"本机暂无服务器。请先新建或导入服务器，再进行备份。"));
        ServersEmptyText().Visibility(Visibility::Visible);
        RunBackupButton().IsEnabled(false);
        ApplyPresetButton().IsEnabled(false);
        m_cardScanInFlight = false;
        ApplyPendingUploadTarget();
        return;
    }
    const auto weak = get_weak();
    ccgsl::AppBus::instance().runWorker([weak, names, epoch]() {
        std::vector<ServerCardVM> cards;
        for (const std::string& name : names) {
            try {
                ServerCardVM vm;
                vm.name = name;
                ccgsl::CCGSLServerManager& manager = ccgsl::CCGSLServerManager::instance();
                vm.dir = manager.serverDir(name);
                vm.external = manager.isExternalServer(name);
                std::error_code ec;
                vm.dirMissing = !std::filesystem::is_directory(ccgsl::fsPath(vm.dir), ec);
                try {
                    vm.running = ccgsl::CCGSLServerProcess::instance().isRunning(name);
                } catch (...) {
                }
                const ccgsl::json cfg = manager.readServerConfig(name);
                vm.core = ccgsl::jget(cfg, "core_file_name", std::string());
                vm.type = ccgsl::jget(cfg, "server_type", std::string());
                // F1:核心文件在不在盘上(常驻交接入口的收起判定读它 —— 事实只有一处)。
                if (!vm.core.empty()) {
                    std::error_code coreEc;
                    vm.coreFileExists = std::filesystem::is_regular_file(
                        ccgsl::fsPath(vm.dir + "/" + vm.core), coreEc);
                }
                if (vm.type.empty() && !vm.core.empty()) {
                    vm.type = ccgsl::detectCoreTypeByName(vm.core);
                }
                // ★ 权威解析(含**一次性**迁移):§B8.6 第一/二行。
                //   worldDirs 用这台服务器自己的 level-name(与收集阶段同源)。
                ccgsl::cloud::SelectionResolution r;
                std::string resolveError;
                const std::vector<std::string> worlds = ccgsl::cloud::worldDirsForServer(vm.dir);
                const bool resolved =
                    ccgsl::cloud::resolveBackupSelectionForServer(name, worlds, r, resolveError);
                vm.content = r.content;
                vm.sel = r.sel;
                // ★ 缺口修复(真机实测):磁盘上那份配置**读不出来**时,读路径会回退到
                //   全局列表里的同一份拷贝 ⇒ 以前卡片正常显示、**没有只读提示**,
                //   "只读:配置读不出来"这条实际不可达。现在:
                //     ① 回退**保留**(卡片照常显示,应用不会因配置损坏而不可用);
                //     ② 只读 + 把响亮文案原样显示(这份是回退拷贝 + 不会写回磁盘)。
                vm.configReadable = resolved && !r.configFileUnreadable;
                vm.configError = !resolved ? resolveError
                    : (r.configFileUnreadable
                           ? (r.configFileDetail.empty() ? r.detail : r.configFileDetail)
                           : r.detail);
                vm.migrated = r.content.present && r.content.hasSwitches
                              && r.content.migratedFrom
                                     == ccgsl::cloud::kBackupContentMigratedFromAutoSel;
                vm.custom = r.content.present
                            && (!r.content.include.empty() || !r.content.exclude.empty());
                std::string lastAt;
                long long lastBytes = 0;
                std::string lastState;
                int partCount = 0;
                int partsReady = 0;
                // ★ P8(SPEC §B12.6 第 3 条 / §B11 判据 9a-9d):改名后归属。
                //   卡片身份**不能只按当前名过滤** —— 服务器改名后,云端那些旧备份的
                //   server 字段仍是**旧名**(服务端只接受 name,我们刻意不改云端),
                //   按当前名过滤会让用户看到"备份凭空消失了"。
                //   归属 = 当前名 ∪ extra_data.server_names[](曾用名表,随备份上云);
                //   两者都没命中的备份名单独列进「未归属的备份」,**绝不静默消失**。
                vm.formerNames = ccgsl::cloud::readFormerServerNames(cfg);
                try {
                    std::vector<ccgsl::cloud::CloudBackupRecord> recs;
                    std::vector<std::string> allServers;
                    for (const ccgsl::cloud::CloudBackupRecord& r :
                         ccgsl::cloud::CloudBackupStore::instance().list()) {
                        allServers.push_back(r.server);
                        if (ccgsl::cloud::backupRecordBelongsToServer(r.server, name,
                                                                      vm.formerNames)) {
                            recs.push_back(r);
                        }
                    }
                    vm.unassignedNames = ccgsl::cloud::unassignedBackupNames(allServers, name,
                                                                            vm.formerNames);
                    vm.backupCount = static_cast<int>(recs.size());
                    if (!recs.empty()) {
                        vm.hasBackup = true;
                        lastAt = recs.front().createdAt;
                        lastBytes = recs.front().sizeBytes;
                        lastState = recs.front().state;
                        partCount = recs.front().partCount;
                        partsReady = recs.front().partsReady;
                    }
                } catch (...) {
                }
                if (vm.hasBackup) {
                    vm.lastText = ccgsl::wideToUtf8(cloudFormatTime(lastAt)) + " · "
                                  + ccgsl::wideToUtf8(cloudFmtBytes(lastBytes)) + " · "
                                  + ccgsl::wideToUtf8(cloudStateText(lastState));
                    if (partCount > 1) {
                        vm.lastText += " · "
                                       + ccgsl::wideToUtf8(cloudPartsText(partCount, partsReady));
                    }
                }
                        // ★ P8:未归属的备份(在别的设备改过名 / 本机别名表丢了)单独列出来
                //   + 一键归位入口(§B11 判据 9c/9d)。**不许静默消失**。
                if (!vm.unassignedNames.empty()) {
                    std::string extra = ccgsl::wideToUtf8(ccgsl::trs(L"尚未关联到本机服务器的备份："));
                    for (std::size_t ui = 0; ui < vm.unassignedNames.size(); ++ui) {
                        extra += (ui == 0 ? "" : "、") + vm.unassignedNames[ui];
                    }
                    extra += ccgsl::wideToUtf8(ccgsl::trs(L"。选择「关联到此服务器」可将这些备份添加到此服务器的备份列表。"));
                    if (vm.detail.empty()) {
                        vm.detail = extra;
                    } else {
                        vm.detail += " " + extra;
                    }
                }
        // 卡片状态派生(**纯逻辑**;本文件不自己判只读/缺目录/迁移)。
                ccgsl::cloud::CardFacts facts;
                facts.name = name;
                facts.dir = vm.dir;
                facts.dirExists = !vm.dirMissing;
                facts.dirReadable = vm.dirReadable;
                facts.external = vm.external;
                facts.running = vm.running;
                facts.hasBackup = vm.hasBackup;
                facts.lastAt = lastAt;
                facts.lastBytes = lastBytes;
                facts.lastState = lastState;
                facts.lastText = vm.lastText;
                facts.partsReady = partsReady;
                facts.partCount = partCount;
                facts.configReadable = vm.configReadable;
                facts.configError = vm.configError;
                facts.summary = vm.content.present ? cloudSelectionSummary(vm.sel) : "上传时选择方式";
                facts.source = r.source;
                facts.migrated = vm.migrated;
                facts.corrupt = r.contentCorrupt;
                facts.legacyUnreadable = r.legacyUnreadable;
                facts.custom = vm.custom;
                const ccgsl::cloud::CardState st = ccgsl::cloud::deriveServerCardState(facts);
                vm.badges = st.badges;
                vm.detail = st.detail;
                vm.writable = st.writable;
                vm.canBackup = st.canBackup;
                vm.canEditContent = st.canEditContent;
                vm.summaryLine = st.summaryLine;
                // Recover the existing handoff after page recreation/restart.
                // This worker only reads validated protected metadata and file
                // facts; provisioning remains an explicit button action.
                if (vm.writable && vm.configReadable && !vm.dirMissing && !vm.running
                    && ccgsl::cloud::cloudRestoreEnvironmentModeFromConfig(cfg)
                        == ccgsl::cloud::RestoreEnvironmentMode::Smart) {
                    ccgsl::cloud::CloudInitPlan saved;
                    std::string savedError;
                    const bool loaded = ccgsl::cloud::loadCloudInitForServer(name, saved, savedError);
                    const auto choice = ccgsl::cloud::selectCloudRetryPlan(name, {}, {}, loaded, saved);
                    if (choice.available()) {
                        vm.environmentIncomplete = ccgsl::cloud::cloudProvisionEnvironmentFilesMissing(name, choice.plan);
                        ccgsl::cloud::CloudRetryOfferFacts retryFacts;
                        retryFacts.configWritable = vm.writable && vm.configReadable;
                        retryFacts.targetDirectoryExists = !vm.dirMissing;
                        retryFacts.running = vm.running;
                        retryFacts.environmentIncomplete = vm.environmentIncomplete;
                        if (ccgsl::cloud::shouldOfferSavedCloudRetry(name, retryFacts, loaded, saved))
                            vm.savedRetryPlan = choice.plan;
                    }
                }
                cards.push_back(std::move(vm));
            } catch (...) {
                // 单台服务器出问题不许让整页空掉:记一句,继续下一台。
                ccgsl::CCGSLLogger::instance().warning(
                    "cloudsave: server card build threw name-len=" + std::to_string(name.size()));
            }
        }
        ccgsl::AppBus::instance().dispatch([weak, epoch, cards]() {
            const auto strong = weak.get();
            if (!strong || !strong->uiAlive() || strong->m_cardEpoch != epoch) {
                return; // 页面已撕 / 已有更新的一次扫描
            }
            try {
                strong->RenderServerCards(cards);
            } catch (...) {
            }
        });
    });
}

void CloudSavePage::RenderServerCards(std::vector<ServerCardVM> cards)
{
    m_cardScanInFlight = false;
    m_cards = std::move(cards);
    ServerCardList().Items().Clear();
    ServersEmptyText().Visibility(m_cards.empty() ? Visibility::Visible : Visibility::Collapsed);
    for (size_t i = 0; i < m_cards.size(); ++i) {
        ServerCardList().Items().Append(BuildServerCard(i));
    }
    applyServerCardColumns(ServerCardList());
    RunBackupButton().IsEnabled(!m_cards.empty() && !m_busy.load());
    ApplyPresetButton().IsEnabled(!m_cards.empty());
    ApplyPendingUploadTarget();
    // F1:交接入口的收起判定 —— 目标服务器的核心文件已经在盘上 ⇒ 那条入口自己消失
    // (不是"永久挂着";判据用与启动前置校验同一份"核心文件在不在"的事实)。
    if (m_handoff.active) {
        const std::string target = m_handoff.outcome.targetServerName;
        for (const ServerCardVM& vm : m_cards) {
            if (vm.name == target) {
                ClearHandoffEntryIfCorePresent(vm.coreFileExists);
                break;
            }
        }
    }
    if (!m_handoff.active) {
        for (const ServerCardVM& vm : m_cards) {
            if (!vm.environmentIncomplete || !vm.savedRetryPlan.present) continue;
            ccgsl::cloud::RestoreOutcome outcome;
            outcome.targetServerName = vm.name;
            outcome.environmentMode = ccgsl::cloud::RestoreEnvironmentMode::Smart;
            outcome.cloudInit = vm.savedRetryPlan;
            ShowHandoffEntry(outcome);
            break; // Reuse the single existing handoff panel and its named target.
        }
    }
}

void CloudSavePage::ApplyPendingUploadTarget()
{
    const auto requestedServer = ccgsl::ui::pendingCloudUploadTarget();
    std::vector<std::string> names;
    for (const auto& card : m_cards) names.push_back(card.name);
    const auto decision = ccgsl::cloud::decideCloudUploadTarget(
        requestedServer, m_cardScanInFlight, names);
    if (decision == ccgsl::cloud::CloudUploadTargetDecision::None) return;
    if (decision == ccgsl::cloud::CloudUploadTargetDecision::WaitForScan) {
        RunBackupButton().IsEnabled(false);
        return; // Do not consume the request or upload old checked cards.
    }
    const bool found = decision == ccgsl::cloud::CloudUploadTargetDecision::SelectOnlyTarget;
    for (auto& card : m_cards) {
        if (card.box) card.box.IsChecked(found && card.name == requestedServer);
    }
    ccgsl::ui::takeServerForCloudUpload();
    RunBackupButton().IsEnabled(!m_cards.empty() && !m_busy.load());
    if (!found) SetStatus(ccgsl::trs(L"未找到目标服务器，请重新选择。"));
}

winrt::Microsoft::UI::Xaml::FrameworkElement CloudSavePage::BuildServerCard(size_t index)
{
    ServerCardVM& vm = m_cards[index];
    const auto fgSecondary =
        lookupBrush(L"TextFillColorSecondaryBrush", ccgsl::ui::kFallbackTextSecondary);

    Border card = ccgsl::ui::makeBackupCardShell();
    card.MinWidth(0);
    card.HorizontalAlignment(HorizontalAlignment::Stretch);
    Grid grid;
    ccgsl::ui::appendBackupCardRows(grid);

    // ---- 第 0 行:勾选(参与本次上传)+ 名字 + 徽标 -----------------------------
    Grid header;
    ccgsl::ui::appendBackupCardHeaderColumns(header);
    CheckBox box;
    box.IsChecked(vm.canBackup); // 缺省全选;不能备份的默认不勾(用户仍可手动勾)
    box.VerticalAlignment(VerticalAlignment::Top);
    Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
        box, hstring(ccgsl::utf8ToWide(vm.name) + ccgsl::trs(L" 参与本次上传")));
    Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(
        box, hstring(L"CloudLayoutServer-" + std::to_wstring(index)));
    vm.box = box;
    Grid::SetColumn(box, 0);
    header.Children().Append(box);

    TextBlock title;
    title.Text(hstring(ccgsl::utf8ToWide(vm.name)));
    title.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
    title.TextTrimming(TextTrimming::CharacterEllipsis);
    title.VerticalAlignment(VerticalAlignment::Center);
    Grid::SetColumn(title, 1);
    header.Children().Append(title);

    {
        std::wstring tags;
        for (const std::string& token : vm.badges) {
            const char* text = ccgsl::cloud::cardBadgeText(token);
            if (text == nullptr || text[0] == '\0') {
                continue;
            }
            if (!tags.empty()) {
                tags += L" · ";
            }
            tags += ccgsl::utf8ToWide(text);
        }
        TextBlock badge;
        badge.Text(tags.empty() ? ccgsl::tr(L"就绪") : hstring(tags));
        badge.Opacity(0.75);
        badge.FontSize(12);
        badge.TextWrapping(TextWrapping::Wrap);
        badge.VerticalAlignment(VerticalAlignment::Center);
        badge.HorizontalAlignment(HorizontalAlignment::Right);
        Grid::SetColumn(badge, 2);
        header.Children().Append(badge);
    }
    grid.Children().Append(header);
    Grid::SetRow(header, 0);

    // ---- 第 1 行:核心 / 类型 / 是否外部目录 -----------------------------------
    {
        std::wstring line =
            ccgsl::utf8ToWide(vm.core.empty() ? std::string("(核心未设置)") : vm.core);
        if (!vm.type.empty()) {
            line += L" · " + ccgsl::utf8ToWide(vm.type);
        }
        if (vm.external) {
            line += ccgsl::trs(L" · 外部目录");
        }
        TextBlock tb;
        tb.Text(hstring(line));
        tb.FontSize(12);
        tb.Opacity(0.7);
        tb.TextWrapping(TextWrapping::Wrap);
        Grid::SetRow(tb, 1);
        grid.Children().Append(tb);
    }

    // ---- 第 2 行:这台服务器的备份内容概要 + 上次备份 --------------------------
    {
        TextBlock tb;
        tb.Text(hstring(ccgsl::utf8ToWide(vm.summaryLine)));
        tb.FontSize(12);
        tb.Opacity(0.7);
        tb.TextWrapping(TextWrapping::Wrap);
        tb.MaxLines(2);
        tb.TextTrimming(TextTrimming::CharacterEllipsis);
        grid.Children().Append(tb);
        Grid::SetRow(tb, 2);
    }

    // ---- 第 3 行:动作 + **必须显示的原因**(只读/缺目录/树读不出来) ------------
    {
        Grid bottom;
        ColumnDefinition c0;
        c0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
        bottom.ColumnDefinitions().Append(c0);
        ColumnDefinition c1;
        c1.Width(GridLengthHelper::Auto());
        bottom.ColumnDefinitions().Append(c1);

        TextBlock detail;
        detail.Text(hstring(ccgsl::utf8ToWide(vm.detail)));
        detail.FontSize(11);
        detail.Opacity(0.85);
        detail.TextWrapping(TextWrapping::Wrap);
        detail.VerticalAlignment(VerticalAlignment::Center);
        detail.Foreground(fgSecondary);
        Grid::SetColumn(detail, 0);
        bottom.Children().Append(detail);

        StackPanel actions;
        actions.Orientation(Orientation::Horizontal);
        actions.Spacing(6);
        Button contentBtn;
        contentBtn.Content(box_value(ccgsl::tr(L"备份内容…")));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            contentBtn, hstring(ccgsl::utf8ToWide(vm.name) + ccgsl::trs(L" 备份内容")));
        Button openDir;
        openDir.Content(box_value(ccgsl::tr(L"打开目录")));
        const std::string dirForOpen = vm.dir;
        openDir.Click([dirForOpen](IInspectable const&, RoutedEventArgs const&) {
            try {
                ccgsl::openLocalFile(dirForOpen);
            } catch (...) {
            }
        });
        const size_t idx = index;
        const auto weak = get_weak();
        contentBtn.Click([weak, idx](IInspectable const&, RoutedEventArgs const&) {
            const auto strong = weak.get();
            if (strong && strong->uiAlive()) {
                ccgsl::ui::runUiAction("CloudSavePage", "OpenBackupContent", [strong, idx] {
                    strong->OpenBackupContentDialog(idx);
                });
            }
        });
        actions.Children().Append(contentBtn);
        // ★ P8 一键归位(§B11 判据 9d):把旧名 append 进这台服务器的
        //   extra_data.server_names[] ⇒ 那些备份立刻归到这张卡片上。
        //   只在真有未归属备份时出现(平时不占地方)。
        if (!vm.unassignedNames.empty()) {
            Button claimBtn;
            claimBtn.Content(box_value(ccgsl::tr(L"关联到此服务器")));
            Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
                claimBtn, hstring(ccgsl::utf8ToWide(vm.name) + ccgsl::trs(L" 关联到此服务器")));
            const std::string claimName = vm.name;
            const std::vector<std::string> claimList = vm.unassignedNames;
            const auto weakClaim = get_weak();
            claimBtn.Click([weakClaim, claimName, claimList](IInspectable const&,
                                                            RoutedEventArgs const&) {
                ccgsl::ui::runUiAction("CloudSavePage", "ClaimBackups", [weakClaim, claimName,
                                                                        claimList] {
                    ccgsl::CCGSLServerManager& mgr = ccgsl::CCGSLServerManager::instance();
                    ccgsl::json cfg = mgr.readServerConfig(claimName);
                    if (!cfg.is_object()) {
                        return;
                    }
                    bool any = false;
                    for (const std::string& old : claimList) {
                        // 纯逻辑层记账(幂等 + 不记当前名);写盘走唯一入口。
                        if (ccgsl::cloud::appendFormerServerName(cfg, old)) {
                            any = true;
                        }
                    }
                    if (any && mgr.writeServerConfig(claimName, cfg)) {
                        ccgsl::CCGSLLogger::instance().info(
                            "cloud backup claim former names: " + claimName);
                    }
                    const auto strong = weakClaim.get();
                    if (strong && strong->uiAlive()) {
                        strong->RefreshServerCards();
                    }
                });
            });
            actions.Children().Append(claimBtn);
        }
        actions.Children().Append(openDir);
        Grid::SetColumn(actions, 1);
        bottom.Children().Append(actions);

        grid.Children().Append(bottom);
        Grid::SetRow(bottom, 3);
    }

    card.Child(grid);
    return card;
}

// --------------------------------------------------- 编辑器入口(唯一实现) ----

void CloudSavePage::OpenBackupContentDialog(size_t index)
{
    if (index >= m_cards.size()) {
        return;
    }
    const std::string name = m_cards[index].name;
    const auto weak = get_weak();
    ccgsl::ui::BackupEditorHooks hooks;
    hooks.status = [weak](const std::wstring& text) {
        if (const auto strong = weak.get(); strong && strong->uiAlive()) {
            strong->SetStatusEx(text, ccgsl::cloud::StatusOrigin::UserAction);
        }
    };
    hooks.onSaved = [weak](const std::string& saved) {
        // 存完立刻重扫一次:卡片上显示的选择必须与落盘的那一份逐条一致(不另算一份)。
        if (const auto strong = weak.get(); strong && strong->uiAlive()) {
            strong->RefreshServerCards();
        }
        (void)saved;
    };
    ccgsl::ui::showBackupContentEditor(XamlRoot(), name, hooks);
}

// ------------------------------------------------- 入口①:备份前的确认 ----

void CloudSavePage::ShowBackupPreflight(std::vector<std::string> servers)
{
    ContentDialog dlg;
    ccgsl::ui::applyDialogTheme(dlg);
    dlg.Title(box_value(ccgsl::tr(L"选择上传方式")));
    dlg.PrimaryButtonText(ccgsl::tr(L"继续"));
    dlg.CloseButtonText(ccgsl::tr(L"取消"));
    dlg.DefaultButton(ContentDialogButton::Primary);
    dlg.XamlRoot(XamlRoot());
    ccgsl::ui::applyCloudDialogLayout(dlg);
    const auto controls = ccgsl::ui::makeCloudUploadModeControls();
    const auto mode = controls.selector;
    dlg.Content(controls.panel);
    const auto continued = std::make_shared<bool>(false);
    const auto weak = get_weak();
    dlg.Closed([weak, continued](ContentDialog const&, ContentDialogClosedEventArgs const&) {
        if (!*continued) {
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                strong->m_uploadChoosing = false;
            }
        }
    });
    dlg.PrimaryButtonClick([weak, servers, mode, continued](ContentDialog const&,
                                                         ContentDialogButtonClickEventArgs const&) {
        if (const auto strong = weak.get(); strong && strong->uiAlive()) {
            *continued = true;
            const auto selected = mode.SelectedIndex();
            if (selected == 2) {
                strong->EditCustomUpload(servers, 0, {});
            } else {
                strong->PrepareModeUpload(servers, selected == 1
                    ? ccgsl::cloud::CloudUploadMode::Full : ccgsl::cloud::CloudUploadMode::Smart);
            }
        }
    });
    ccgsl::ui::showDialogTotal(dlg);
}

void CloudSavePage::PrepareModeUpload(std::vector<std::string> servers,
                                     ccgsl::cloud::CloudUploadMode mode)
{
    const auto weak = get_weak();
    ccgsl::AppBus::instance().runWorker([weak, servers, mode]() {
        std::vector<UploadSelectionSnapshot> snapshots;
        std::string error;
        try {
            for (const auto& name : servers) {
                if (mode == ccgsl::cloud::CloudUploadMode::Smart
                    && !ccgsl::cloud::cloudSmartModeSupportsServer(
                        ccgsl::CCGSLServerManager::instance().readServerConfig(name))) {
                    error = name + "：请为此服务器选择全量或自定义上传。";
                    break;
                }
                const auto dir = ccgsl::CCGSLServerManager::instance().serverDir(name);
                UploadSelectionSnapshot item;
                item.server = name;
                item.selection = ccgsl::cloud::selectionForUploadMode(mode, {},
                    ccgsl::cloud::worldDirsForServer(dir));
                snapshots.push_back(item);
            }
        } catch (const std::exception& ex) {
            error = ex.what();
        } catch (...) {
            error = "无法读取服务器目录";
        }
        ccgsl::AppBus::instance().dispatch([weak, snapshots, error]() {
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                if (!error.empty()) {
                    strong->m_uploadChoosing = false;
                    strong->SetStatus(ccgsl::trs(L"无法准备上传：") + ccgsl::utf8ToWide(error));
                    return;
                }
                strong->StartBackupNow(snapshots);
            }
        });
    });
}

void CloudSavePage::EditCustomUpload(std::vector<std::string> servers, size_t index,
                                    std::vector<UploadSelectionSnapshot> snapshots)
{
    if (index >= servers.size()) {
        StartBackupNow(snapshots);
        return;
    }
    const auto weak = get_weak();
    ccgsl::ui::BackupEditorHooks hooks;
    hooks.status = [weak](const std::wstring& text) {
        if (const auto strong = weak.get(); strong && strong->uiAlive()) strong->SetStatus(text);
    };
    hooks.onSaved = [weak](const std::string&) {
        if (const auto strong = weak.get(); strong && strong->uiAlive()) strong->RefreshServerCards();
    };
    hooks.onCancelled = [weak]() {
        if (const auto strong = weak.get(); strong && strong->uiAlive()) {
            strong->m_uploadChoosing = false;
            strong->SetStatus(ccgsl::trs(L"已取消上传。"));
        }
    };
    hooks.onAccepted = [weak, servers, index, snapshots](const std::string& name,
                                    const ccgsl::cloud::BackupContent& content) mutable {
        UploadSelectionSnapshot item;
        item.server = name;
        item.selection = ccgsl::cloud::selectionForUploadMode(ccgsl::cloud::CloudUploadMode::Custom,
            ccgsl::cloud::selectionFromBackupContent(content), {});
        snapshots.push_back(item);
        ccgsl::AppBus::instance().dispatch([weak, servers, index, snapshots]() {
            if (const auto strong = weak.get(); strong && strong->uiAlive()) {
                strong->EditCustomUpload(servers, index + 1, snapshots);
            }
        });
    };
    if (!ccgsl::ui::showBackupContentEditor(XamlRoot(), servers[index], hooks)) {
        m_uploadChoosing = false;
        SetStatus(ccgsl::trs(L"无法打开目录设置。"));
    }
}

// --------------------------------------------------- 8 开关预设套用(C-1(a)) ----

void CloudSavePage::ApplyPresetToSelected()
{
    const std::vector<std::string> servers = SelectedServers();
    if (servers.empty()) {
        SetStatusEx(ccgsl::trs(L"请先勾选要使用这些默认目录的服务器。"),
                    ccgsl::cloud::StatusOrigin::UserAction);
        return;
    }
    const ccgsl::cloud::BackupSelection preset = CurrentSelection();
    int okCount = 0;
    std::string lastError;
    for (const std::string& name : servers) {
        const std::string dir = ccgsl::CCGSLServerManager::instance().serverDir(name);
        ccgsl::cloud::MigrationInputs in;
        in.worldDirs = ccgsl::cloud::worldDirsForServer(dir);
        const ccgsl::json cfg = ccgsl::CCGSLServerManager::instance().readServerConfig(name);
        in.coreJarName = ccgsl::jget(cfg, "core_file_name", std::string());
        // 预设按钮**带 switches**(P2 的备份内容允许它):8 个开关原样带走,等价性
        // 构造性成立(§B8.3 的迁移产物同款)。
        const ccgsl::cloud::BackupContent content =
            ccgsl::cloud::backupContentFromSelection(preset, in);
        std::string error;
        if (ccgsl::cloud::saveBackupContentForServer(name, content, error)) {
            ++okCount;
        } else {
            lastError = name + ": " + error;
        }
    }
    std::wstring msg = ccgsl::trs(L"预设已套用到 ") + std::to_wstring(okCount) + L" / "
                       + std::to_wstring(servers.size()) + ccgsl::trs(L" 台服务器。");
    if (!lastError.empty()) {
        msg += ccgsl::trs(L"最近一次失败: ") + ccgsl::utf8ToWide(lastError);
    }
    SetStatusEx(msg, ccgsl::cloud::StatusOrigin::UserAction);
    if (okCount > 0) {
        RefreshServerCards();
    }
}

} // namespace winrt::CCGSL::implementation
