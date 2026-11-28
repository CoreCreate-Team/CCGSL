/*
 * CCGSL - UI-side application bus: UI-thread dispatch helper, shared UI
 * state and service wiring. Core services run on background threads; this
 * class marshals their callbacks onto the UI dispatcher via a thread-safe
 * queue drained by a DispatcherQueueTimer (avoids cross-thread COM
 * marshaling of DispatcherQueueHandler delegates).
 */
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

#include <windows.h>   // HWND(F-372:句柄按类型传递,不存 uint64_t)

#include "ui/AppEvents.h"
#include "ui/AppTasks.h"
#include "ui/ThemeUtils.h"

namespace ccgsl {
struct ServerInstanceIdentity;
using ServerInstanceToken = std::shared_ptr<const ServerInstanceIdentity>;
namespace ui { struct ServerDetailSnapshot; }

class AppBus
{
public:
    static AppBus& instance();

    void setDispatcher(winrt::Microsoft::UI::Dispatching::DispatcherQueue const& queue);
    bool hasDispatcher() const;

    // Marshal an action to the UI thread (no-op fallback: run inline).
    void dispatch(std::function<void()> action);
    // UI 队列是否饱和(>256 待派发):高频输出事件据此丢批,控制台页
    // 打开时从服务器滚动输出缓冲回填。
    bool dispatchSaturated() const;

    // 当前 Tick 的批次身份(诊断用,见 core/CCGSLProbe.h 的 probeTrace):
    //   tickGeneration:Timer 每 Tick 一次 +1(全进程单调);
    //   batchIndex:本批第几个动作(1 起);batchSize:本批动作总数。
    // 为什么需要:一个 Tick 会把队列**一次排空**,于是同一个 Tick 里可能连发
    // 几十个解码。"同一批里的第 N 个才失败"以前无法验证——现在每个解码都能
    // 带上自己的 (tick, idx/size)。
    // 语义:三者在 UI 线程写、任意线程读;原子保证各自不撕裂,但**不**保证
    // 三者是同一时刻的快照(读到 tick=A 而 size=B 的批也是可能的)。
    unsigned long long tickGeneration() const
    {
        return m_tickGen.load(std::memory_order_relaxed);
    }
    unsigned long long batchIndex() const
    {
        return m_batchIndex.load(std::memory_order_relaxed);
    }
    unsigned long long batchSize() const
    {
        return m_batchSize.load(std::memory_order_relaxed);
    }

    // 派发动作的异常出口(主窗口注册):动作失败时展示原因。
    // 实现见 ui/ActionGuard(单一异常分类/记录实现)。
    //
    // 注意:目前**没有任何调用方**触发这个 sink —— 原先唯一的入口
    // notifyFailure() 从未被调用过(F-368),已删除。这里的注册保留是为了
    // 将来接线时不必再改主窗口;接线前它不会弹任何东西。
    void setFailureSink(std::function<void(std::wstring const&)> sink)
    {
        m_failureSink = std::move(sink);
    }

    // Run a background task on a detached thread that never terminates the
    // app: any exception is caught and logged. Use for all fire-and-forget
    // worker bodies (an uncaught throw in a detached thread = std::terminate).
    void runWorker(std::function<void()> fn);

    // Shared UI state.
    void setCurrentServerName(const std::string& name) { m_currentServerName = name; }
    const std::string& currentServerName() const { return m_currentServerName; }

    // Main window HWND (for pickers / dialogs in the unpackaged app).
    // F-372:句柄就是 HWND,不再存成 uint64_t —— 以前写入侧
    // reinterpret_cast<uint64_t>、16 个取用点再 reinterpret_cast<void*>/<HWND>,
    // 类型信息每跨界一次就丢一次。
    void setMainWindowHandle(HWND hwnd) { m_mainWindowHwnd = hwnd; }
    HWND mainWindowHandle() const { return m_mainWindowHwnd; }

    // Cross-page navigation request (main window).
    using NavRequest = std::function<void(const std::string& tag)>;
    void setNavRequest(NavRequest cb) { m_navRequest = std::move(cb); }
    void requestNav(const std::string& tag);

    // 主窗口前台请求(如服务器窗口「错误分析」页跳转 AI 开服页时唤起主窗口)。
    using ShowMainWindow = std::function<void()>;
    void setShowMainWindow(ShowMainWindow cb) { m_showMainWindow = std::move(cb); }
    void showMainWindow();

    // 退出应用请求(自更新完成后调用):主窗口设置 m_closeApproved 后
    // 正常关闭,走完整退出链(终止服务器、移除托盘图标、退出进程)。
    using QuitRequest = std::function<void()>;
    void setQuitRequest(QuitRequest cb) { m_quitRequest = std::move(cb); }
    void requestQuit();

    // 待应用的更新脚本路径:退出前由主窗口启动 apply.bat。
    void setPendingUpdateBat(const std::string& path) { m_pendingUpdateBat = path; }
    std::string takePendingUpdateBat()
    {
        std::string p = m_pendingUpdateBat;
        m_pendingUpdateBat.clear();
        return p;
    }

    // Event fan-out (wired from App once; pages subscribe/unsubscribe).
    using OutputListener = AppEvents::OutputListener;
    using ErrorListener = AppEvents::ErrorListener;
    using StateListener = AppEvents::StateListener;
    using CrashListener = AppEvents::CrashListener;
    using VoidListener = AppEvents::VoidListener;

    uint64_t addOutputListener(OutputListener cb);
    void removeOutputListener(uint64_t token);
    uint64_t addErrorListener(ErrorListener cb);
    void removeErrorListener(uint64_t token);
    uint64_t addStateListener(StateListener cb);
    void removeStateListener(uint64_t token);
    uint64_t addCrashListener(CrashListener cb);
    void removeCrashListener(uint64_t token);
    uint64_t addServersChangedListener(VoidListener cb);
    void removeServersChangedListener(uint64_t token);

    // Internal: called by core callbacks (already off the UI thread).
    void fireServerOutput(const std::string& name, const std::wstring& text);
    void fireServerError(const std::string& name, const std::wstring& text);
    void fireServerState(const std::string& name, bool running);
    void fireServerCrash(const std::string& name, const std::string& detail);
    void fireServersChanged();

    // Server window creation request.
    // (F-373:原来这里还有一套"由外部接管开窗"的扩展点 OpenServerWindow /
    //  setOpenServerWindow / m_openServerWindow —— 全仓零调用点、零读取点,
    //  真正的入口 openServerWindow 自己 winrt::make 建窗口,从不看这个回调。
    //  已删除,免得读者以为开窗策略可注入。)
    //
    // Owner-bound windows are cached per server entity, preserving another
    // server's unsaved page. Slot creation/retirement/Closed cleanup is UI-only
    // in AppBus.cpp; callers cannot manually reset another owner's window.
    void openServerWindow(const std::string& name);

    // Open/reuse the server window and switch it to the given page tag.
    void openServerWindowPage(const std::string& name, const std::string& tag,
                              const ServerInstanceToken& expectedInstance = {});
    // UI-thread completion of a successful same-instance manager rename.
    bool commitServerDetailRename(const ui::ServerDetailSnapshot& previous,
                                  const std::string& newName);

    // App-wide theme (见 ccgsl::ui::ThemeMode):applies to the main window
    // root and any open server window.
    using ThemeApplier = std::function<void(ccgsl::ui::ThemeMode mode)>;
    void setThemeApplier(ThemeApplier cb) { m_themeApplier = std::move(cb); }
    void applyTheme(ccgsl::ui::ThemeMode mode);

    // 全局结果对话框:由主窗口提供 XamlRoot,发起页已销毁时仍可弹提示。
    using GlobalDialog = std::function<void(const std::wstring& title, const std::wstring& msg)>;
    void setGlobalDialog(GlobalDialog cb) { m_globalDialog = std::move(cb); }
    void showGlobalDialog(const std::wstring& title, const std::wstring& msg);

    // 新手模式流程:引导页「新手模式」→ 下载页;核心下载完成后自动
    // 跳转简易模式并预填核心(UI 线程读写,无需加锁)。
    void setPendingSimple() { m_pendingSimple = true; }
    bool pendingSimple() const { return m_pendingSimple; }
    void consumePendingSimple() { m_pendingSimple = false; }
    void setPendingCore(const std::string& path) { m_pendingCore = path; }
    std::string takePendingCore()
    {
        std::string p = m_pendingCore;
        m_pendingCore.clear();
        return p;
    }

    // 首页底部 AI 对话框跳转:待发送的输入文本(UI 线程读写,无需加锁)。
    void setPendingAiInput(const std::string& text) { m_pendingAiInput = text; }
    std::string takePendingAiInput()
    {
        std::string s = m_pendingAiInput;
        m_pendingAiInput.clear();
        return s;
    }

    // 后台任务注册表(Forge/Fabric 安装、Steam 部署):管理框右侧红点
    // 实时显示活动任务数;管理页显示哪些服务器正在后台部署。
    using BackgroundTask = AppTasks::BackgroundTask;
    std::string beginTask(const std::string& kind, const std::string& title,
                          const std::string& serverName = "");
    void endTask(const std::string& id);
    int taskCount() const;
    std::vector<BackgroundTask> taskSnapshot() const;
    uint64_t addTasksChangedListener(VoidListener cb);
    void removeTasksChangedListener(uint64_t token);
    void fireTasksChanged();

    // AI 开服任务状态(全局):后台执行的方案进度与结果跨页面保留,
    // 页面销毁/切走后重建仍能恢复显示;AI 开服导航项红点随之更新。
    // 所有写操作在 UI 线程(AppBus::dispatch)完成,字段无锁。
    void setAiTaskRunning(bool running, const std::wstring& step);
    bool aiTaskRunning() const { return m_aiTaskRunning; }
    std::wstring aiTaskStep() const { return m_aiTaskStep; }
    void setAiTaskResult(const std::wstring& summary, bool error);
    bool takeAiTaskResult(std::wstring& summary, bool& error);
    uint64_t addAiTaskChangedListener(VoidListener cb);
    void removeAiTaskChangedListener(uint64_t token);
    void fireAiTaskChanged();

private:
    AppBus() = default;

    winrt::Microsoft::UI::Dispatching::DispatcherQueue m_queue{ nullptr };
    winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_timer{ nullptr };
    mutable std::mutex m_mutex;
    std::queue<std::function<void()>> m_pending;
    // 批次身份(见 tickGeneration/batchIndex/batchSize 的注释)。
    std::atomic<unsigned long long> m_tickGen{ 0 };
    std::atomic<unsigned long long> m_batchIndex{ 0 };
    std::atomic<unsigned long long> m_batchSize{ 0 };
    HWND m_mainWindowHwnd = nullptr;
    std::string m_currentServerName;
    NavRequest m_navRequest;
    ShowMainWindow m_showMainWindow;
    QuitRequest m_quitRequest;
    ThemeApplier m_themeApplier;
    GlobalDialog m_globalDialog;
    std::function<void(std::wstring const&)> m_failureSink;
    bool m_pendingSimple = false;
    std::string m_pendingCore;
    std::string m_pendingAiInput;
    std::string m_pendingUpdateBat;

    bool m_aiTaskRunning = false;
    std::wstring m_aiTaskStep;
    std::wstring m_aiTaskSummary;
    bool m_aiTaskError = false;
    bool m_aiTaskHasResult = false;
    struct AiTaskListener { uint64_t token; VoidListener cb; };
    std::vector<AiTaskListener> m_aiTaskListeners;
    uint64_t m_aiTaskToken = 1;
};

} // namespace ccgsl
