#include "pch.h"
#include "ServerSchedulerPage.xaml.h"
#if __has_include("ServerSchedulerPage.g.cpp")
#include "ServerSchedulerPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLCron.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLScheduler.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/Pages/TaskFormat.h"

#include <ctime>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
    namespace {
    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    Brush cardBg()
    {
        // 主题感知画刷:主题切换时由 ccgsl::ui::refreshThemeBrushes 统一刷新。
        return ccgsl::ui::themeBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBgAlt);
    }
    } // namespace

    ServerSchedulerPage::ServerSchedulerPage()
        : ServerSchedulerPage(ccgsl::ui::makeServerDetailContext(
              ccgsl::AppBus::instance().currentServerName())) {}

    ServerSchedulerPage::ServerSchedulerPage(ccgsl::ui::ServerDetailContextPtr owner)
        : m_owner(std::move(owner))
    {
        InitializeComponent();
        // Header/PlaceholderText 不走遍历替换,按语言设置。
        TaskNameBox().Header(box_value(ccgsl::tr(L"任务名称")));
        TaskNameBox().PlaceholderText(ccgsl::tr(L"例如: 每日备份"));
        TriggerTypeBox().Header(box_value(ccgsl::tr(L"触发方式")));
        PatternBox().Header(box_value(ccgsl::tr(L"匹配正则 / Cron 表达式")));
        ActionBox().Header(box_value(ccgsl::tr(L"执行动作")));
        CommandBox().Header(box_value(ccgsl::tr(L"指令内容 (仅发送指令)")));
        CommandBox().PlaceholderText(ccgsl::tr(L"例如: say 大家好"));
        RefreshTasks();
    }

    void ServerSchedulerPage::RefreshTasks()
    {
        const auto request = m_owner->snapshot();
        auto lease = request.acquireLease();
        if (!lease) return;
        const std::string name = request.name;
        m_tasks = ccgsl::CCGSLScheduler::instance().tasks(name);
        if (!m_tasks.is_array()) {
            m_tasks = json::array();
        }
        RenderTasks();
    }

    void ServerSchedulerPage::RenderTasks()
    {
        TaskList().Children().Clear();
        for (const auto& task : m_tasks) {
            if (!task.is_object()) {
                continue;
            }
            const int64_t id = ccgsl::jget(task, "id", static_cast<long long>(0));
            const std::string name = ccgsl::jget(task, "name", std::string());
            const std::string type = ccgsl::jget(task, "type", std::string("cron"));
            const std::string action = ccgsl::jget(task, "action", std::string());
            const bool enabled = ccgsl::jget(task, "enabled", true);
            // 触发方式描述(与任务中心共用单一实现)。
            const std::string triggerText = ccgsl::ui::schedulerTriggerText(task);

            const std::string next = ccgsl::CCGSLScheduler::instance().nextRun(task);

            Border card;
            card.Background(cardBg());
            card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
            card.Padding(ThicknessHelper::FromLengths(12, 10, 12, 10));
            ccgsl::ui::styleCardFlat(card);

            Grid grid;
            ColumnDefinition col0;
            col0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            grid.ColumnDefinitions().Append(col0);
            ColumnDefinition col1;
            col1.Width(GridLengthHelper::Auto());
            grid.ColumnDefinitions().Append(col1);

            StackPanel info;
            info.Spacing(2);
            TextBlock nameTb;
            nameTb.Text(H(name));
            nameTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
            info.Children().Append(nameTb);
            TextBlock descTb;
            std::wstring desc = ccgsl::utf8ToWide(triggerText + "  → "
                                                  + (action == "command" ? ccgsl::wideToUtf8(ccgsl::trs(L"指令 ")) + ccgsl::jget(task, "value", std::string())
                                                                       : action));
            if (!next.empty()) {
                desc += ccgsl::trs(L"  |  下次执行: ") + ccgsl::utf8ToWide(next);
            }
            descTb.Text(hstring(desc));
            descTb.FontSize(12);
            descTb.Opacity(0.7);
            descTb.TextWrapping(TextWrapping::Wrap);
            info.Children().Append(descTb);
            grid.Children().Append(info);
            Grid::SetColumn(info, 0);

            StackPanel actions;
            actions.Orientation(Orientation::Horizontal);
            actions.Spacing(4);

            ToggleSwitch enableSwitch;
            enableSwitch.IsOn(enabled);
            enableSwitch.OnContent(box_value(ccgsl::tr(L"启用")));
            enableSwitch.OffContent(box_value(ccgsl::tr(L"禁用")));
            enableSwitch.MinWidth(0);
            enableSwitch.Toggled([this, id](auto&&, auto&&) {
                const auto request = m_owner->snapshot();
                auto lease = request.acquireLease();
                if (!lease) return;
                for (auto& t : m_tasks) {
                    if (t.is_object() && ccgsl::jget(t, "id", static_cast<long long>(-1)) == id) {
                        t["enabled"] = !ccgsl::jget(t, "enabled", true);
                        ccgsl::CCGSLScheduler::instance().saveTasks(
                            request.name, m_tasks);
                        break;
                    }
                }
            });
            actions.Children().Append(enableSwitch);

            Button editBtn;
            editBtn.Content(box_value(ccgsl::tr(L"编辑")));
            editBtn.Click([this, task, id](auto&&, auto&&) { StartEdit(task, id); });
            actions.Children().Append(editBtn);

            Button deleteBtn;
            deleteBtn.Content(box_value(ccgsl::tr(L"删除")));
            deleteBtn.Click([this, id](auto&&, auto&&) {
                const auto request = m_owner->snapshot();
                auto lease = request.acquireLease();
                if (!lease) return;
                for (size_t i = 0; i < m_tasks.size(); ++i) {
                    if (m_tasks[i].is_object() && ccgsl::jget(m_tasks[i], "id", static_cast<long long>(-1)) == id) {
                        m_tasks.erase(i);
                        break;
                    }
                }
                ccgsl::CCGSLScheduler::instance().saveTasks(
                    request.name, m_tasks);
                RenderTasks();
            });
            actions.Children().Append(deleteBtn);

            grid.Children().Append(actions);
            Grid::SetColumn(actions, 1);

            card.Child(grid);
            TaskList().Children().Append(card);
        }
    }

    void ServerSchedulerPage::StartEdit(const json& task, int64_t taskId)
    {
        m_editingId = taskId;
        TaskNameBox().Text(H(ccgsl::jget(task, "name", std::string())));
        const std::string type = ccgsl::jget(task, "type", std::string("cron"));
        int typeIndex = 1; // cron
        if (type == "pattern") typeIndex = 0;
        else if (type == "interval") typeIndex = 2;
        else if (type == "once") typeIndex = 3;
        TriggerTypeBox().SelectedIndex(typeIndex);
        PatternBox().Text(H(type == "cron" ? ccgsl::jget(task, "cron", std::string())
                            : type == "pattern" ? ccgsl::jget(task, "pattern", std::string())
                                                : std::string()));
        const std::string action = ccgsl::jget(task, "action", std::string("command"));
        for (int i = 0; i < 4; ++i) {
            if (const auto item = ActionBox().Items().GetAt(i).try_as<ComboBoxItem>()) {
                if (winrt::to_string(winrt::unbox_value_or<hstring>(item.Tag(), L"")) == action) {
                    ActionBox().SelectedIndex(i);
                    break;
                }
            }
        }
        CommandBox().Text(H(ccgsl::jget(task, "value", std::string())));
        // 智能触发器面板回填(interval: 秒数拆成 数值+单位;once: 剩余时长拆成 天/时/秒)。
        BuildSmartPanel(type);
        if (type == "interval") {
            const json extra = ccgsl::jget(task, "extra_data", json::object());
            const int64_t seconds = ccgsl::jget(extra, "interval_seconds", 0LL);
            if (m_intervalValueBox && m_intervalUnitBox) {
                const int64_t unit = ccgsl::ui::intervalUnitFor(seconds);
                m_intervalValueBox.Value(seconds > 0 ? seconds / unit : 1);
                for (int i = 0; i < static_cast<int>(m_intervalUnitBox.Items().Size()); ++i) {
                    const auto item = m_intervalUnitBox.Items().GetAt(i).try_as<ComboBoxItem>();
                    if (item && winrt::to_string(winrt::unbox_value_or<hstring>(item.Tag(), L"")) == std::to_string(unit)) {
                        m_intervalUnitBox.SelectedIndex(i);
                        break;
                    }
                }
            }
        } else if (type == "once") {
            const json extra = ccgsl::jget(task, "extra_data", json::object());
            const long long at = ccgsl::jget(extra, "run_at", 0LL);
            const long long now = static_cast<long long>(std::time(nullptr));
            const long long remain = std::max(0LL, at - now);
            if (m_onceDayBox && m_onceHourBox && m_onceSecBox) {
                m_onceDayBox.Value(remain / 86400);
                m_onceHourBox.Value((remain % 86400) / 3600);
                m_onceSecBox.Value(remain % 60);
            }
        }
        const std::string next = ccgsl::CCGSLScheduler::instance().nextRun(task);
        NextRunText().Text(next.empty() ? L"" : H(ccgsl::wideToUtf8(ccgsl::trs(L"下次执行: ")) + next));
        StatusText().Text(ccgsl::tr(L""));
    }

    void ServerSchedulerPage::Save()
    {
        const auto request = m_owner->snapshot();
        auto lease = request.acquireLease();
        if (!lease) {
            StatusText().Text(ccgsl::tr(L"服务器正忙或已失效，请稍后重试或重新打开详情。"));
            return;
        }
        const std::string name = request.name;
        const std::string taskName = winrt::to_string(TaskNameBox().Text());
        const auto typeItem = TriggerTypeBox().SelectedItem().try_as<ComboBoxItem>();
        const std::string type = typeItem
            ? winrt::to_string(winrt::unbox_value_or<hstring>(typeItem.Tag(), L"cron"))
            : "cron";
        const std::string trigger = winrt::to_string(PatternBox().Text());
        const auto actionItem = ActionBox().SelectedItem().try_as<ComboBoxItem>();
        const std::string action = actionItem
            ? winrt::to_string(winrt::unbox_value_or<hstring>(actionItem.Tag(), L"command"))
            : "command";
        const std::string value = winrt::to_string(CommandBox().Text());

        json task = {
            {"name", taskName},
            {"type", type},
            {"action", action},
            {"value", value},
            {"enabled", true},
            {"last_run", 0},
        };
        if (type == "cron") {
            task["cron"] = trigger;
        } else if (type == "pattern") {
            task["pattern"] = trigger;
        } else if (type == "interval") {
            // 每 N(数值×单位)执行一次;编辑保存后重新计时(首轮一个间隔后执行)。
            int64_t unit = 1;
            if (m_intervalUnitBox) {
                const auto item = m_intervalUnitBox.SelectedItem().try_as<ComboBoxItem>();
                if (item) {
                    unit = std::stoll(winrt::to_string(winrt::unbox_value_or<hstring>(item.Tag(), L"1")));
                }
            }
            const int64_t intervalValue = m_intervalValueBox
                ? static_cast<int64_t>(m_intervalValueBox.Value()) : 0;
            const int64_t seconds = intervalValue * unit;
            if (seconds <= 0) {
                StatusText().Text(ccgsl::tr(L"间隔必须大于 0"));
                return;
            }
            task["extra_data"] = json{{"interval_seconds", seconds}, {"next_due", 0}};
        } else if (type == "once") {
            // 延时单次:X 天 X 小时 X 秒后执行一次(保存即开始计时)。
            const int64_t d = m_onceDayBox ? static_cast<int64_t>(m_onceDayBox.Value()) : 0;
            const int64_t h = m_onceHourBox ? static_cast<int64_t>(m_onceHourBox.Value()) : 0;
            const int64_t s = m_onceSecBox ? static_cast<int64_t>(m_onceSecBox.Value()) : 0;
            const int64_t delay = d * 86400 + h * 3600 + s;
            if (delay <= 0) {
                StatusText().Text(ccgsl::tr(L"延时必须大于 0 秒"));
                return;
            }
            const int64_t runAt = static_cast<int64_t>(std::time(nullptr)) + delay;
            task["extra_data"] = json{{"run_at", runAt}};
        }

        const std::string validation = ccgsl::CCGSLScheduler::instance().validateTask(task);
        if (!validation.empty()) {
            StatusText().Text(H(validation));
            return;
        }

        if (m_editingId >= 0) {
            for (auto& t : m_tasks) {
                if (t.is_object() && ccgsl::jget(t, "id", static_cast<long long>(-1)) == m_editingId) {
                    task["id"] = m_editingId;
                    task["enabled"] = ccgsl::jget(t, "enabled", true);
                    t = task;
                    break;
                }
            }
        } else {
            int64_t maxId = 0;
            for (const auto& t : m_tasks) {
                if (t.is_object()) {
                    maxId = std::max(maxId, ccgsl::jget(t, "id", static_cast<long long>(0)));
                }
            }
            task["id"] = maxId + 1;
            m_tasks.push_back(task);
        }

        const std::string err = ccgsl::CCGSLScheduler::instance().saveTasks(name, m_tasks);
        if (!err.empty()) {
            StatusText().Text(H(err));
            return;
        }
        StatusText().Text(ccgsl::tr(L"已保存"));
        m_editingId = -1;
        RenderTasks();
    }

    void ServerSchedulerPage::NewTaskButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_editingId = -1;
        TaskNameBox().Text(ccgsl::tr(L""));
        PatternBox().Text(ccgsl::tr(L""));
        CommandBox().Text(ccgsl::tr(L""));
        TriggerTypeBox().SelectedIndex(1);
        ActionBox().SelectedIndex(0);
        StatusText().Text(ccgsl::tr(L""));
        NextRunText().Text(ccgsl::tr(L""));
    }

    void ServerSchedulerPage::TriggerTypeBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        // This event can fire DURING InitializeComponent, before the sibling
        // controls (PatternBox / NextRunText) are connected …accessing a
        // not-yet-connected x:Name control dereferences null (AV). Guard.
        const auto trigger = TriggerTypeBox();
        if (!trigger) {
            return;
        }
        const auto typeItem = trigger.SelectedItem().try_as<ComboBoxItem>();
        const std::string type = typeItem
            ? winrt::to_string(winrt::unbox_value_or<hstring>(typeItem.Tag(), L"cron"))
            : "cron";
        const auto pattern = PatternBox();
        const auto nextRun = NextRunText();
        if (!pattern || !nextRun) {
            return; // XAML tree not fully connected yet
        }
        // Cron 视觉化选择器:进入 Cron 定时时构建,离开时清空并解锁输入。
        BuildCronPicker(type == "cron");
        // 智能触发器面板:间隔执行 / 延时单次。
        BuildSmartPanel(type);
        // 匹配/Cron 显示表达式输入框;间隔/单次隐藏。
        const bool showPattern = type == "pattern" || type == "cron";
        pattern.Visibility(showPattern ? Visibility::Visible : Visibility::Collapsed);
        if (type == "cron") {
            const std::string expr = winrt::to_string(pattern.Text());
            std::string err;
            if (!expr.empty() && ccgsl::CCGSLCron::validate(expr, &err)) {
nextRun.Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"下次执行: ")) + ccgsl::CCGSLScheduler::instance().cronNextRun(expr)));
            }
        } else if (type == "interval") {
            nextRun.Text(ccgsl::tr(L"间隔执行:保存后每到一个间隔自动执行(首轮一个间隔后)。"));
        } else if (type == "once") {
            nextRun.Text(ccgsl::tr(L"延时单次:保存后开始计时,到时执行一次并标记已执行。"));
        } else {
            nextRun.Text(ccgsl::tr(L""));
        }
    }

    // #8 Cron 视觉化选择器:预设频率(每分钟/每N分钟/每小时/每天固定时刻/
    // 每周固定时刻/自定义表达式),时/分/星期控件,自动生成五段表达式写入
    // PatternBox;「自定义表达式」才开放手工输入。
    void ServerSchedulerPage::BuildCronPicker(bool cronMode)
    {
        CronPickerPanel().Children().Clear();
        if (!cronMode) {
            PatternBox().IsReadOnly(false);
            return;
        }
        const std::string existing = winrt::to_string(PatternBox().Text());

        TextBlock caption;
        caption.Text(ccgsl::tr(L"快速设置(自动生成 Cron 表达式)"));
        caption.FontSize(12);
        caption.Opacity(0.7);
        CronPickerPanel().Children().Append(caption);

        ComboBox preset;
        struct PresetDef { const wchar_t* label; const wchar_t* key; };
        static const PresetDef kPresets[] = {
            { L"每分钟", L"every_minute" },
            { L"每 5 分钟", L"every_5min" },
            { L"每 10 分钟", L"every_10min" },
            { L"每 30 分钟", L"every_30min" },
            { L"每小时", L"every_hour" },
            { L"每天固定时刻", L"daily" },
            { L"每周固定时刻", L"weekly" },
            { L"自定义表达式", L"custom" },
        };
        for (const auto& p : kPresets) {
            ComboBoxItem item;
            item.Content(box_value(hstring(p.label)));
            item.Tag(box_value(hstring(p.key)));
            preset.Items().Append(item);
        }
        // 编辑已有表达式时落到「自定义」,新建时默认「每天固定时刻」。
        preset.SelectedIndex(existing.empty() ? 5 : 7);

        StackPanel timeRow;
        timeRow.Orientation(Orientation::Horizontal);
        timeRow.Spacing(8);
        NumberBox hourBox;
        hourBox.Header(box_value(ccgsl::tr(L"时 (0-23)")));
        hourBox.Minimum(0);
        hourBox.Maximum(23);
        hourBox.Value(0);
        hourBox.SpinButtonPlacementMode(NumberBoxSpinButtonPlacementMode::Compact);
        NumberBox minuteBox;
        minuteBox.Header(box_value(ccgsl::tr(L"分 (0-59)")));
        minuteBox.Minimum(0);
        minuteBox.Maximum(59);
        minuteBox.Value(0);
        minuteBox.SpinButtonPlacementMode(NumberBoxSpinButtonPlacementMode::Compact);
        timeRow.Children().Append(hourBox);
        timeRow.Children().Append(minuteBox);
        CronPickerPanel().Children().Append(timeRow);

        ComboBox dowBox;
        dowBox.Header(box_value(ccgsl::tr(L"星期")));
        struct DowDef { const wchar_t* label; const wchar_t* value; };
        static const DowDef kDows[] = {
            { L"每周日", L"0" }, { L"每周一", L"1" }, { L"每周二", L"2" },
            { L"每周三", L"3" }, { L"每周四", L"4" }, { L"每周五", L"5" },
            { L"每周六", L"6" },
        };
        for (const auto& d : kDows) {
            ComboBoxItem item;
            item.Content(box_value(hstring(d.label)));
            item.Tag(box_value(hstring(d.value)));
            dowBox.Items().Append(item);
        }
        dowBox.SelectedIndex(0);
        CronPickerPanel().Children().Append(dowBox);

        auto presetKey = std::make_shared<std::string>("daily");
        const auto syncExpr = [this, presetKey, hourBox, minuteBox, dowBox]() {
            const std::string key = *presetKey;
            std::string expr;
            if (key == "every_minute") {
                expr = "* * * * *";
            } else if (key == "every_5min") {
                expr = "*/5 * * * *";
            } else if (key == "every_10min") {
                expr = "*/10 * * * *";
            } else if (key == "every_30min") {
                expr = "*/30 * * * *";
            } else if (key == "every_hour") {
                expr = "0 * * * *";
            } else if (key == "daily" || key == "weekly") {
                const int hh = static_cast<int>(hourBox.Value());
                const int mm = static_cast<int>(minuteBox.Value());
                const std::string base = std::to_string(mm) + " " + std::to_string(hh) + " * *";
                if (key == "weekly") {
                    const auto dowItem = dowBox.SelectedItem().try_as<ComboBoxItem>();
                    const std::string dow = dowItem
                        ? winrt::to_string(winrt::unbox_value_or<hstring>(dowItem.Tag(), L"0"))
                        : "0";
                    expr = base + " " + dow;
                } else {
                    expr = base + " *";
                }
            }
            if (!expr.empty()) {
                PatternBox().Text(H(expr));
                std::string err;
                if (ccgsl::CCGSLCron::validate(expr, &err)) {
                    NextRunText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"下次执行: "))
                                         + ccgsl::CCGSLScheduler::instance().cronNextRun(expr)));
                } else {
                    NextRunText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"表达式无效: ")) + err));
                }
            }
        };
        const auto updateVisibility = [presetKey, timeRow, dowBox, this]() {
            const std::string key = *presetKey;
            const bool timeVisible = key == "daily" || key == "weekly";
            timeRow.Visibility(timeVisible ? Visibility::Visible : Visibility::Collapsed);
            dowBox.Visibility(key == "weekly" ? Visibility::Visible : Visibility::Collapsed);
            PatternBox().IsReadOnly(key != "custom");
        };
        preset.SelectionChanged([presetKey, syncExpr, updateVisibility](
                                    IInspectable const& sender, SelectionChangedEventArgs const&) {
            const auto cb = sender.try_as<ComboBox>();
            if (!cb) {
                return;
            }
            const auto item = cb.SelectedItem().try_as<ComboBoxItem>();
            *presetKey = item
                ? winrt::to_string(winrt::unbox_value_or<hstring>(item.Tag(), L"custom"))
                : "custom";
            updateVisibility();
            syncExpr();
        });
        hourBox.ValueChanged([syncExpr](NumberBox const&, NumberBoxValueChangedEventArgs const&) {
            syncExpr();
        });
        minuteBox.ValueChanged([syncExpr](NumberBox const&, NumberBoxValueChangedEventArgs const&) {
            syncExpr();
        });
        dowBox.SelectionChanged([syncExpr](IInspectable const&, SelectionChangedEventArgs const&) {
            syncExpr();
        });
        // 初始状态:按默认/已有表达式回显(默认每天 0:00)。
        *presetKey = existing.empty() ? "daily" : "custom";
        if (existing.empty()) {
            syncExpr();
        }
        updateVisibility();
    }

    // 智能触发器面板:interval=每 N(数值×秒/分/时/天)执行一次;
    // once=X 天 X 小时 X 秒后执行一次。控件代码构建,Save/StartEdit 经成员读写。
    void ServerSchedulerPage::BuildSmartPanel(const std::string& type)
    {
        SmartTriggerPanel().Children().Clear();
        m_intervalValueBox = nullptr;
        m_intervalUnitBox = nullptr;
        m_onceDayBox = nullptr;
        m_onceHourBox = nullptr;
        m_onceSecBox = nullptr;
        m_smartPreview = nullptr;
        if (type != "interval" && type != "once") {
            return;
        }
        const auto preview = []() {
            TextBlock tb;
            tb.FontSize(12);
            tb.Opacity(0.7);
            tb.TextWrapping(TextWrapping::Wrap);
            return tb;
        };
        if (type == "interval") {
            TextBlock caption;
            caption.Text(ccgsl::tr(L"间隔执行:每"));
            SmartTriggerPanel().Children().Append(caption);
            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(8);
            NumberBox valueBox;
            valueBox.Minimum(1);
            valueBox.Maximum(365 * 24);
            valueBox.Value(5);
            valueBox.SpinButtonPlacementMode(NumberBoxSpinButtonPlacementMode::Compact);
            valueBox.MinWidth(90);
            m_intervalValueBox = valueBox;
            row.Children().Append(valueBox);
            ComboBox unitBox;
            struct UnitDef { const wchar_t* label; const wchar_t* tag; };
            static const UnitDef kUnits[] = {
                { L"秒", L"1" }, { L"分钟", L"60" }, { L"小时", L"3600" }, { L"天", L"86400" },
            };
            for (const auto& u : kUnits) {
                ComboBoxItem item;
                item.Content(box_value(ccgsl::tr(u.label)));
                item.Tag(box_value(hstring(u.tag)));
                unitBox.Items().Append(item);
            }
            unitBox.SelectedIndex(1);
            m_intervalUnitBox = unitBox;
            row.Children().Append(unitBox);
            TextBlock tail;
            tail.Text(ccgsl::tr(L"执行一次"));
            tail.VerticalAlignment(VerticalAlignment::Center);
            row.Children().Append(tail);
            SmartTriggerPanel().Children().Append(row);
            m_smartPreview = preview();
            SmartTriggerPanel().Children().Append(m_smartPreview);
            const auto update = [this, valueBox, unitBox]() {
                if (!m_smartPreview) {
                    return;
                }
                std::string unitTag = "1";
                if (const auto selItem = unitBox.SelectedItem().try_as<ComboBoxItem>()) {
                    unitTag = winrt::to_string(winrt::unbox_value_or<hstring>(selItem.Tag(), L"1"));
                }
                const int64_t seconds = static_cast<int64_t>(valueBox.Value()) * std::stoll(unitTag);
                m_smartPreview.Text(hstring(
                    ccgsl::trs(L"即每 ") + ccgsl::utf8ToWide(ccgsl::ui::formatDuration(seconds)) + ccgsl::trs(L" 自动执行一次(首轮一个间隔后)。")));
            };
            valueBox.ValueChanged([update](NumberBox const&, NumberBoxValueChangedEventArgs const&) { update(); });
            unitBox.SelectionChanged([update](IInspectable const&, SelectionChangedEventArgs const&) { update(); });
            update();
        } else {
            TextBlock caption;
            caption.Text(ccgsl::tr(L"延时单次:保存后"));
            SmartTriggerPanel().Children().Append(caption);
            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(6);
            const auto addBox = [&row](const wchar_t* suffix, double maxVal) {
                NumberBox box;
                box.Minimum(0);
                box.Maximum(maxVal);
                box.Value(0);
                box.SpinButtonPlacementMode(NumberBoxSpinButtonPlacementMode::Compact);
                box.MinWidth(70);
                row.Children().Append(box);
                TextBlock unit;
                unit.Text(ccgsl::tr(suffix));
                unit.VerticalAlignment(VerticalAlignment::Center);
                row.Children().Append(unit);
                return box;
            };
            m_onceDayBox = addBox(L"天", 365);
            m_onceHourBox = addBox(L"小时", 23);
            m_onceSecBox = addBox(L"秒", 59);
            TextBlock tail;
            tail.Text(ccgsl::tr(L"后执行一次"));
            tail.VerticalAlignment(VerticalAlignment::Center);
            row.Children().Append(tail);
            SmartTriggerPanel().Children().Append(row);
            m_smartPreview = preview();
            SmartTriggerPanel().Children().Append(m_smartPreview);
            const auto update = [this]() {
                if (!m_smartPreview) {
                    return;
                }
                const int64_t d = m_onceDayBox ? static_cast<int64_t>(m_onceDayBox.Value()) : 0;
                const int64_t h = m_onceHourBox ? static_cast<int64_t>(m_onceHourBox.Value()) : 0;
                const int64_t s = m_onceSecBox ? static_cast<int64_t>(m_onceSecBox.Value()) : 0;
                const int64_t seconds = d * 86400 + h * 3600 + s;
                m_smartPreview.Text(hstring(
                    seconds > 0
                        ? (ccgsl::trs(L"即 ") + ccgsl::utf8ToWide(ccgsl::ui::formatDuration(seconds)) + ccgsl::trs(L" 后执行一次,执行后自动标记为已执行。"))
                        : ccgsl::trs(L"请设置大于 0 的延时。")));
            };
            if (m_onceDayBox) {
                m_onceDayBox.ValueChanged([update](NumberBox const&, NumberBoxValueChangedEventArgs const&) { update(); });
            }
            if (m_onceHourBox) {
                m_onceHourBox.ValueChanged([update](NumberBox const&, NumberBoxValueChangedEventArgs const&) { update(); });
            }
            if (m_onceSecBox) {
                m_onceSecBox.ValueChanged([update](NumberBox const&, NumberBoxValueChangedEventArgs const&) { update(); });
            }
            update();
        }
    }

    void ServerSchedulerPage::SaveTaskButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        Save();
    }

    void ServerSchedulerPage::CancelEditButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_editingId = -1;
        StatusText().Text(ccgsl::tr(L""));
    }

    void ServerSchedulerPage::RefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshTasks();
    }

    void ServerSchedulerPage::ImportButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const auto request = m_owner->snapshot();
        if (!request.current()) return;
        const std::wstring filter = ccgsl::trs(L"JSON 配置文件 (*.json)") + L'\0' + L"*.json" + L'\0'
            + ccgsl::trs(L"所有文件 (*.*)") + L'\0' + L"*.*" + L'\0';
        const auto title = ccgsl::trs(L"选择计划任务配置");
        std::string path;
        if (!ccgsl::pickOpenFileFiltered(
                ccgsl::AppBus::instance().mainWindowHandle(), filter.c_str(), title.c_str(), path)) {
            return;
        }
        auto lease = request.acquireLease();
        if (!lease) return;
        try {
            json imported = json::parse(ccgsl::readFile(path));
            if (!imported.is_array()) {
                imported = imported.is_object() && imported.contains("tasks") && imported["tasks"].is_array()
                               ? imported["tasks"] : json::array();
            }
            int64_t maxId = 0;
            for (const auto& t : m_tasks) {
                if (t.is_object()) {
                    maxId = std::max(maxId, ccgsl::jget(t, "id", static_cast<long long>(0)));
                }
            }
            for (auto& t : imported) {
                if (!t.is_object()) {
                    continue;
                }
                t["id"] = ++maxId;
                m_tasks.push_back(t);
            }
            const std::string err = ccgsl::CCGSLScheduler::instance().saveTasks(
                request.name, m_tasks);
            if (!err.empty()) {
                StatusText().Text(H(err));
                return;
            }
StatusText().Text(ccgsl::tr(L"已导入配置"));
            RenderTasks();
        } catch (const std::exception& e) {
            StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"导入失败: ")) + std::string(e.what())));
        }
    }

    void ServerSchedulerPage::ExportButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::string path;
        if (!ccgsl::pickSaveFile(
                ccgsl::AppBus::instance().mainWindowHandle(),
                "scheduler_config.json", path)) {
            return;
        }
        if (!ccgsl::writeFile(path, m_tasks.dump(4))) {
            StatusText().Text(ccgsl::tr(L"导出失败"));
            return;
        }
StatusText().Text(ccgsl::tr(L"已导出配置"));
    }
}

