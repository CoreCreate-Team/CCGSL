#include "pch.h"
#include "TaskCenterPage.xaml.h"
#if __has_include("TaskCenterPage.g.cpp")
#include "TaskCenterPage.g.cpp"
#endif

#include "core/CCGSLAiTaskStore.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLScheduler.h"
#include "core/CCGSLServerManager.h"
#include "ui/AiTaskRunner.h"
#include "ui/AppBus.h"
#include "ui/AppTasks.h"
#include "ui/CardUtils.h"
#include "ui/Pages/TaskFormat.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <utility>
#include <vector>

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
        return ccgsl::ui::themeBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBgAlt);
    }

    std::string actionTextFor(const json& task)
    {
        const std::string action = ccgsl::jget(task, "action", std::string());
        if (action == "command") {
            return ccgsl::wideToUtf8(ccgsl::trs(L"发送指令 ")) + ccgsl::jget(task, "value", std::string());
        }
        if (action == "save") return ccgsl::wideToUtf8(ccgsl::trs(L"保存存档"));
        if (action == "stop") return ccgsl::wideToUtf8(ccgsl::trs(L"关闭服务器"));
        if (action == "start") return ccgsl::wideToUtf8(ccgsl::trs(L"开启服务器"));
        return action;
    }

    struct PendingScheduleSnapshot {
        std::string name;
        ccgsl::ServerInstanceToken token;
        json tasks;
    };

    bool collectPendingScheduleSnapshots(std::vector<PendingScheduleSnapshot>& output)
    {
        auto& manager = ccgsl::CCGSLServerManager::instance();
        const auto servers = manager.serverList();
        if (!servers.is_array()) return false;
        std::vector<PendingScheduleSnapshot> next;
        for (const auto& server : servers) {
            const auto name = ccgsl::jget(server, "name", std::string());
            if (name.empty()) continue;
            const auto token = manager.serverInstanceToken(name);
            auto lease = manager.acquireServerInstance(name, token);
            if (!lease) return false; // Keep the currently rendered cards on busy/failure.
            const auto tasks = ccgsl::CCGSLScheduler::instance().tasks(name);
            if (!tasks.is_array()) return false;
            next.push_back({name, token, tasks});
        }
        std::sort(next.begin(), next.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
        output = std::move(next);
        return true;
    }

    Border makeCard()
    {
        Border card;
        card.Background(cardBg());
        card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        card.Padding(ThicknessHelper::FromLengths(14, 10, 14, 10));
        ccgsl::ui::styleCardFlat(card);
        return card;
    }

    // AI 开服任务:状态串(落盘的是稳定英文键,显示走 trs)。
    std::wstring aiStatusText(const std::string& status)
    {
        if (status == ccgsl::CCGSLAiTaskStore::kQueued) return ccgsl::trs(L"排队中");
        if (status == ccgsl::CCGSLAiTaskStore::kRunning) return ccgsl::trs(L"进行中");
        if (status == ccgsl::CCGSLAiTaskStore::kCancelling) return ccgsl::trs(L"取消中");
        if (status == ccgsl::CCGSLAiTaskStore::kSucceeded) return ccgsl::trs(L"成功");
        if (status == ccgsl::CCGSLAiTaskStore::kFailed) return ccgsl::trs(L"失败");
        if (status == ccgsl::CCGSLAiTaskStore::kCancelled) return ccgsl::trs(L"已取消");
        return ccgsl::utf8ToWide(status);
    }

    // 记录是否已结束(结束的才允许重跑/清除)。
    bool aiTaskFinished(const std::string& status)
    {
        return status == ccgsl::CCGSLAiTaskStore::kSucceeded
            || status == ccgsl::CCGSLAiTaskStore::kFailed
            || status == ccgsl::CCGSLAiTaskStore::kCancelled;
    }

    std::wstring formatEpoch(int64_t secs)
    {
        if (secs <= 0) {
            return std::wstring();
        }
        const std::time_t tt = static_cast<std::time_t>(secs);
        std::tm tm{};
        localtime_s(&tm, &tt);
        wchar_t buf[32];
        buf[0] = L'\0';
        wcsftime(buf, sizeof(buf) / sizeof(wchar_t), L"%Y-%m-%d %H:%M:%S", &tm);
        return std::wstring(buf);
    }

    // 探针锚点:任务中心是真 GUI 判据的唯一入口,靠文本猜元素在卡片一多就错
    // (台账第十四轮 ④-1 的教训)。这里把"某条任务的卡片/状态/步骤/按钮"显式
    // 打上 AutomationId(带记录 id 后缀),判据就能一条一条对上。
    void setAid(const winrt::Microsoft::UI::Xaml::UIElement& e, const std::wstring& aid)
    {
        namespace autoM = winrt::Microsoft::UI::Xaml::Automation;
        autoM::AutomationProperties::SetAutomationId(e, winrt::hstring(aid));
    }

    void addEmpty(const StackPanel& panel, const std::wstring& text)
    {
        TextBlock empty;
        empty.Text(hstring(text));
        empty.Opacity(0.7);
        empty.Margin(ThicknessHelper::FromLengths(0, 4, 0, 4));
        panel.Children().Append(empty);
    }
    } // namespace

    TaskCenterPage::TaskCenterPage()
    {
        InitializeComponent();
        Refresh();
        const auto weak = get_weak();
        m_tasksToken = ccgsl::AppBus::instance().addTasksChangedListener([weak]() {
            if (const auto strong = weak.get()) {
                strong.get()->Refresh();
            }
        });
        m_serversToken = ccgsl::AppBus::instance().addServersChangedListener([weak]() {
            if (const auto strong = weak.get()) {
                strong.get()->Refresh();
            }
        });
        // 1s 刷新:计划任务「下次执行/剩余延时」倒计时与后台任务进度。
        m_timer = DispatcherQueue().CreateTimer();
        m_timer.Interval(std::chrono::seconds(1));
        m_timer.IsRepeating(true);
        m_timer.Tick([weak](Microsoft::UI::Dispatching::DispatcherQueueTimer const&,
                            IInspectable const&) {
            if (const auto strong = weak.get()) {
                strong.get()->Refresh();
            }
        });
        m_timer.Start();
    }

    TaskCenterPage::~TaskCenterPage()
    {
        if (m_timer) {
            m_timer.Stop();
        }
        ccgsl::AppBus::instance().removeTasksChangedListener(m_tasksToken);
        ccgsl::AppBus::instance().removeServersChangedListener(m_serversToken);
    }

    void TaskCenterPage::Refresh()
    {
        // F-621:原是 171 NET 的单函数,按源码里已有的 3 个 `{}` 块拆成 3 个
        // 面板渲染函数(块体逐字节搬运,调用顺序 = 原块顺序)。
        RenderActivePanel();
        RenderAiPanel();      // AI 开服任务(与既有三段并列,风格一致)
        RenderDonePanel();
        RenderPendingPanel();
    }

    void TaskCenterPage::RenderActivePanel()
    {
        ActivePanel().Children().Clear();
        {
            const auto tasks = ccgsl::AppTasks::instance().taskSnapshot();
            std::vector<ccgsl::AppTasks::BackgroundTask> actives;
            for (const auto& t : tasks) {
                if (t.active) {
                    actives.push_back(t);
                }
            }
            if (actives.empty()) {
                addEmpty(ActivePanel(), ccgsl::trs(L"当前没有运行中的后台任务。"));
            }
            for (const auto& t : actives) {
                Border card = makeCard();
                StackPanel row;
                row.Spacing(4);
                TextBlock title;
                title.Text(hstring(ccgsl::utf8ToWide(t.title
                                                     + (t.serverName.empty() ? "" : "(" + t.serverName + ")"))));
                title.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
                row.Children().Append(title);
                ProgressBar bar;
                bar.Minimum(0);
                bar.Maximum(100);
                if (t.progress < 0) {
                    bar.IsIndeterminate(true);
                } else {
                    bar.Value(t.progress);
                }
                row.Children().Append(bar);
                if (!t.status.empty()) {
                    TextBlock status;
                    status.Text(hstring(t.status));
                    status.FontSize(11);
                    status.Opacity(0.7);
                    status.TextTrimming(TextTrimming::CharacterEllipsis);
                    row.Children().Append(status);
                }
                if (t.cancel) {
                    Button cancelBtn;
                    cancelBtn.Content(box_value(ccgsl::tr(L"取消任务")));
                    cancelBtn.HorizontalAlignment(HorizontalAlignment::Left);
                    cancelBtn.Click([fn = t.cancel](IInspectable const&, RoutedEventArgs const&) {
                        if (fn) {
                            fn();
                        }
                    });
                    row.Children().Append(cancelBtn);
                }
                card.Child(row);
                ActivePanel().Children().Append(card);
            }
        }
    }

    void TaskCenterPage::RenderAiPanel()
    {
        AiPanel().Children().Clear();
        {
            // 记录里出现过的服务器 ∪ 当前服务器列表:服务器被改名/删除后,
            // 历史任务记录不会从任务中心凭空消失。
            std::vector<std::string> servers;
            for (const auto& v : ccgsl::CCGSLServerManager::instance().serverList()) {
                if (v.is_object() && !ccgsl::jget(v, "name", std::string()).empty()) {
                    servers.push_back(ccgsl::jget(v, "name", std::string()));
                }
            }
            const json records = ccgsl::CCGSLAiTaskStore::instance().listAll(servers);
            if (!records.is_array() || records.empty()) {
                addEmpty(AiPanel(),
                         ccgsl::trs(L"还没有 AI 开服任务。在「AI 开服」页让 AI 规划并执行后,"
                                    L"每一步的进度都会显示在这里。"));
                return;
            }
            for (const auto& rec : records) {
                if (!rec.is_object()) {
                    continue;
                }
                const std::string id = ccgsl::jget(rec, "id", std::string());
                // 记录里的 server 就是它的归属桶(空 = 未绑定服务器的操作卡)。
                const std::string server = ccgsl::jget(rec, "server", std::string());
                const std::string status = ccgsl::jget(rec, "status", std::string());
                const std::string step = ccgsl::jget(rec, "step", std::string());
                const int stepIndex = ccgsl::jget(rec, "step_index", 0);
                const int stepTotal = ccgsl::jget(rec, "step_total", 0);
                const std::string error = ccgsl::jget(rec, "error", std::string());
                const std::string summary = ccgsl::jget(rec, "summary", std::string());
                const bool finished = aiTaskFinished(status);

                // ⚠ 锚点必须挂在**有 UIA 元素**的控件上:Border 在 WinUI 里没有
                //   automation peer,挂在它身上的 AutomationId 在 UIA 树里根本查不到
                //   (实测:探针按 :card 找恒为 0 张)。所以用标题 TextBlock 当卡片锚点。
                const std::wstring aidBase = L"AiTask:" + ccgsl::utf8ToWide(id);
                Border card = makeCard();
                Grid grid;
                ColumnDefinition c0;
                c0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
                grid.ColumnDefinitions().Append(c0);
                ColumnDefinition c1;
                c1.Width(GridLengthHelper::Auto());
                grid.ColumnDefinitions().Append(c1);

                StackPanel info;
                info.Spacing(2);
                TextBlock title;
                title.Text(hstring(ccgsl::utf8ToWide(
                    ccgsl::jget(rec, "title", std::string()) + " · "
                    + (server.empty() ? ccgsl::wideToUtf8(ccgsl::trs(L"(未绑定服务器)")) : server))));
                title.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
                title.TextWrapping(TextWrapping::Wrap);
                setAid(title, aidBase + L":title");
                info.Children().Append(title);

                TextBlock desc;
                std::wstring descText = ccgsl::trs(L"发起:AI") + L"  |  "
                                      + aiStatusText(status);
                if (!finished) {
                    descText += L"  " + std::to_wstring(stepIndex) + L"/"
                              + std::to_wstring(stepTotal);
                }
                descText += L"  |  " + ccgsl::trs(L"开始 ")
                          + formatEpoch(ccgsl::jget(rec, "started_at", 0LL));
                if (ccgsl::jget(rec, "finished_at", 0LL) > 0) {
                    descText += L"  |  " + ccgsl::trs(L"结束 ")
                              + formatEpoch(ccgsl::jget(rec, "finished_at", 0LL));
                }
                desc.Text(hstring(descText));
                desc.FontSize(12);
                desc.Opacity(0.7);
                desc.TextWrapping(TextWrapping::Wrap);
                // 状态行整句给探针:状态 + 步号/总步数 + 起止时间都在里面。
                setAid(desc, aidBase + L":status");
                info.Children().Append(desc);

                if (!step.empty()) {
                    TextBlock stepTb;
                    stepTb.Text(hstring(ccgsl::utf8ToWide(step)));
                    stepTb.FontSize(12);
                    stepTb.Opacity(0.9);
                    stepTb.TextTrimming(TextTrimming::CharacterEllipsis);
                    setAid(stepTb, aidBase + L":step");
                    info.Children().Append(stepTb);
                }
                if (!finished) {
                    ProgressBar bar;
                    bar.Minimum(0);
                    bar.Maximum(100);
                    if (stepTotal > 0 && stepIndex > 0) {
                        bar.Value(100.0 * stepIndex / stepTotal);
                    } else {
                        bar.IsIndeterminate(true);
                    }
                    info.Children().Append(bar);
                }
                if (!error.empty()) {
                    TextBlock errTb;
                    errTb.Text(hstring(ccgsl::trs(L"失败原因:") + ccgsl::utf8ToWide(error)));
                    errTb.FontSize(12);
                    errTb.TextWrapping(TextWrapping::Wrap);
                    errTb.Foreground(ccgsl::ui::themeBrush(L"SystemFillColorCriticalBrush",
                                                           ccgsl::ui::kFallbackCardStroke));
                    info.Children().Append(errTb);
                } else if (finished && !summary.empty()) {
                    TextBlock sumTb;
                    sumTb.Text(hstring(ccgsl::utf8ToWide(summary)));
                    sumTb.FontSize(12);
                    sumTb.Opacity(0.7);
                    sumTb.TextWrapping(TextWrapping::Wrap);
                    info.Children().Append(sumTb);
                }
                grid.Children().Append(info);
                Grid::SetColumn(info, 0);

                StackPanel actions;
                actions.Orientation(Orientation::Horizontal);
                actions.Spacing(6);
                if (!finished) {
                    Button cancelBtn;
                    cancelBtn.Content(box_value(ccgsl::tr(L"取消")));
                    setAid(cancelBtn, aidBase + L":cancel");
                    cancelBtn.Click([server, id](IInspectable const&, RoutedEventArgs const&) {
                        ccgsl::CCGSLAiTaskStore::instance().requestCancel(id, server);
                    });
                    actions.Children().Append(cancelBtn);
                } else {
                    // 重跑 = **整体重跑**该方案/操作(不是从失败步续跑)。
                    Button retryBtn;
                    retryBtn.Content(box_value(ccgsl::tr(L"重跑(整体)")));
                    setAid(retryBtn, aidBase + L":retry");
                    retryBtn.Click([server, id](IInspectable const&, RoutedEventArgs const&) {
                        ccgsl::ui::retryAiTask(server, id);
                    });
                    actions.Children().Append(retryBtn);

                    Button clearBtn;
                    clearBtn.Content(box_value(ccgsl::tr(L"清除记录")));
                    setAid(clearBtn, aidBase + L":clear");
                    clearBtn.Click([server, id](IInspectable const&, RoutedEventArgs const&) {
                        ccgsl::CCGSLAiTaskStore::instance().remove(server, id);
                    });
                    actions.Children().Append(clearBtn);
                }
                grid.Children().Append(actions);
                Grid::SetColumn(actions, 1);
                card.Child(grid);
                AiPanel().Children().Append(card);
            }
        }
    }

    void TaskCenterPage::RenderDonePanel()
    {
        DonePanel().Children().Clear();
        {
            const auto tasks = ccgsl::AppTasks::instance().taskSnapshot();
            std::vector<ccgsl::AppTasks::BackgroundTask> done;
            for (const auto& t : tasks) {
                if (!t.active) {
                    done.push_back(t);
                }
            }
            if (done.empty()) {
                addEmpty(DonePanel(), ccgsl::trs(L"暂无已执行记录。"));
            }
            for (const auto& t : done) {
                Border card = makeCard();
                Grid grid;
                ColumnDefinition c0;
                c0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
                grid.ColumnDefinitions().Append(c0);
                ColumnDefinition c1;
                c1.Width(GridLengthHelper::Auto());
                grid.ColumnDefinitions().Append(c1);
                TextBlock title;
                title.Text(hstring(ccgsl::utf8ToWide(t.title)));
                title.VerticalAlignment(VerticalAlignment::Center);
                grid.Children().Append(title);
                Grid::SetColumn(title, 0);
                Button clearBtn;
                clearBtn.Content(box_value(ccgsl::tr(L"清除记录")));
                clearBtn.Click([id = t.id](IInspectable const&, RoutedEventArgs const&) {
                    ccgsl::AppTasks::instance().removeTask(id);
                });
                grid.Children().Append(clearBtn);
                Grid::SetColumn(clearBtn, 1);
                card.Child(grid);
                DonePanel().Children().Append(card);
            }
        }
    }

    void TaskCenterPage::RenderPendingPanel()
    {
        std::vector<PendingScheduleSnapshot> snapshots;
        if (!collectPendingScheduleSnapshots(snapshots)) return;
        PendingPanel().Children().Clear();
        {
            bool any = false;
            for (const auto& snapshot : snapshots) {
                const auto& serverName = snapshot.name;
                const auto token = snapshot.token;
                const auto& tasks = snapshot.tasks;
                for (const auto& task : tasks) {
                    if (!task.is_object()) {
                        continue;
                    }
                    const bool enabled = ccgsl::jget(task, "enabled", true);
                    const json extra = ccgsl::jget(task, "extra_data", json::object());
                    const bool executed = ccgsl::jget(task, "type", std::string()) == "once"
                                          && ccgsl::jget(extra, "executed", false);
                    if (!enabled && !executed) {
                        continue; // 手动禁用的任务不展示
                    }
                    any = true;
                    const int64_t id = ccgsl::jget(task, "id", 0LL);
                    Border card = makeCard();
                    Grid grid;
                    ColumnDefinition c0;
                    c0.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
                    grid.ColumnDefinitions().Append(c0);
                    ColumnDefinition c1;
                    c1.Width(GridLengthHelper::Auto());
                    grid.ColumnDefinitions().Append(c1);
                    StackPanel info;
                    info.Spacing(2);
                    TextBlock title;
                    title.Text(H(ccgsl::jget(task, "name", std::string()) + " · " + serverName));
                    title.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
                    info.Children().Append(title);
                    TextBlock desc;
                    std::wstring descText =
                        ccgsl::utf8ToWide(ccgsl::ui::schedulerTriggerText(task) + "  →  " + actionTextFor(task));
                    if (executed) {
                        descText += ccgsl::trs(L"  |  执行于 ")
                                  + ccgsl::utf8ToWide(ccgsl::CCGSLScheduler::instance().nextRun(task));
                    } else {
                        const std::string next = ccgsl::CCGSLScheduler::instance().nextRun(task);
                        descText += next.empty()
                                        ? L""
                                        : ccgsl::trs(L"  |  下次执行: ") + ccgsl::utf8ToWide(next);
                    }
                    desc.Text(hstring(descText));
                    desc.FontSize(12);
                    desc.Opacity(0.7);
                    desc.TextWrapping(TextWrapping::Wrap);
                    info.Children().Append(desc);
                    grid.Children().Append(info);
                    Grid::SetColumn(info, 0);

                    StackPanel actions;
                    actions.Orientation(Orientation::Horizontal);
                    actions.Spacing(6);
                    if (!executed) {
                        // 修改:跳到该服务器的计划任务页。
                        Button editBtn;
                        editBtn.Content(box_value(ccgsl::tr(L"修改")));
                        editBtn.Click([serverName, token](IInspectable const&, RoutedEventArgs const&) {
                            auto lease = ccgsl::CCGSLServerManager::instance().acquireServerInstance(serverName, token);
                            if (!lease) {
                                ccgsl::AppBus::instance().showGlobalDialog(ccgsl::trs(L"提示"),
                                    ccgsl::trs(L"服务器正忙或已失效，请刷新后重试。"));
                                return;
                            }
                            lease = {}; // The queued window request carries the original token.
                            ccgsl::AppBus::instance().openServerWindowPage(serverName, "scheduler", token);
                        });
                        actions.Children().Append(editBtn);
                    }
                    Button deleteBtn;
                    deleteBtn.Content(box_value(ccgsl::tr(L"删除")));
                    deleteBtn.Click([serverName, id, token](IInspectable const&, RoutedEventArgs const&) {
                        auto lease = ccgsl::CCGSLServerManager::instance().acquireServerInstance(serverName, token);
                        if (!lease) {
                            ccgsl::AppBus::instance().showGlobalDialog(ccgsl::trs(L"提示"),
                                ccgsl::trs(L"服务器正忙或已失效，请刷新后重试。"));
                            return;
                        }
                        json list = ccgsl::CCGSLScheduler::instance().tasks(serverName);
                        if (!list.is_array()) {
                            ccgsl::AppBus::instance().showGlobalDialog(ccgsl::trs(L"提示"),
                                ccgsl::trs(L"无法读取任务，请刷新后重试。"));
                            return;
                        }
                        bool found = false;
                        for (size_t i = 0; i < list.size(); ++i) {
                            if (list[i].is_object()
                                && ccgsl::jget(list[i], "id", 0LL) == id) {
                                list.erase(i);
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            ccgsl::AppBus::instance().showGlobalDialog(ccgsl::trs(L"提示"),
                                ccgsl::trs(L"任务已变化，请刷新后重试。"));
                            return;
                        }
                        const auto error = ccgsl::CCGSLScheduler::instance().saveTasks(serverName, list);
                        if (!error.empty()) ccgsl::AppBus::instance().showGlobalDialog(ccgsl::trs(L"提示"),
                            ccgsl::trs(L"未能保存任务，请重试。"));
                    });
                    actions.Children().Append(deleteBtn);
                    grid.Children().Append(actions);
                    Grid::SetColumn(actions, 1);
                    card.Child(grid);
                    PendingPanel().Children().Append(card);
                }
            }
            if (!any) {
                addEmpty(PendingPanel(),
                         ccgsl::trs(L"所有服务器都没有计划任务。可在服务器详情 → 计划任务中创建。"));
            }
        }
    }
}
