#include "pch.h"
#include "AppBus.h"
#include "ActionGuard.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLLogger.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

#include "ui/ServerWindow.xaml.h"

namespace ccgsl {

namespace {
// One owner-bound window per entity name. A stale/deleted instance remains
// read-only with its draft visible; reopening the same name creates a NEW owner.
struct ServerWindowSlot
{
    winrt::CCGSL::ServerWindow window{ nullptr };
    ui::ServerDetailContextPtr owner;
};
std::map<std::string, ServerWindowSlot>& serverWindowSlots()
{
    static std::map<std::string, ServerWindowSlot> slots;
    return slots;
}
std::vector<ServerWindowSlot>& retiredServerWindows()
{
    static std::vector<ServerWindowSlot> slots;
    return slots;
}
void removeServerWindow(const ui::ServerDetailContextPtr& owner)
{
    owner->invalidate();
    auto& slots = serverWindowSlots();
    for (auto it = slots.begin(); it != slots.end();) {
        if (it->second.owner == owner) it = slots.erase(it);
        else ++it;
    }
    auto& retired = retiredServerWindows();
    retired.erase(std::remove_if(retired.begin(), retired.end(),
        [&owner](const ServerWindowSlot& slot) { return slot.owner == owner; }), retired.end());
}
winrt::CCGSL::ServerWindow ensureServerWindow(
    const std::string& name, const ServerInstanceToken& expectedInstance = {})
{
    auto& slots = serverWindowSlots();
    if (const auto it = slots.find(name); it != slots.end()) {
        const auto existing = it->second.owner->snapshot();
        if (expectedInstance && existing.token != expectedInstance)
            throw std::runtime_error("服务器已删除或被替换，请重新打开详情。");
        if (existing.current()) return it->second.window;
        it->second.owner->invalidate();
        retiredServerWindows().push_back(it->second);
        slots.erase(it);
    }
    const auto owner = expectedInstance
        ? std::make_shared<ui::ServerDetailContext>(name, expectedInstance)
        : ui::makeServerDetailContext(name);
    if (!owner->snapshot().current()) throw std::runtime_error("服务器已删除或被替换，请重新打开详情。");
    const auto window = winrt::make<winrt::CCGSL::implementation::ServerWindow>(owner);
    window.Closed([owner](auto&&, auto&&) { removeServerWindow(owner); });
    slots.emplace(name, ServerWindowSlot{window, owner});
    return window;
}

// 栈帧地址经 veh_modules.log + 符号解析。
void logWorkerStack()
{
    void* frames[16] = {};
    const USHORT n = CaptureStackBackTrace(0, 16, frames, nullptr);
    std::string out = "worker stack:";
    char buf[32];
    for (USHORT i = 0; i < n; ++i) {
        snprintf(buf, sizeof(buf), " %p", frames[i]);
        out += buf;
    }
    CCGSLLogger::instance().error(out);
}

// 纯 C 记录:__except 块内不得出现需析构的 C++ 临时对象。
void logBusSeh(unsigned long code)
{
    char buf[160];
    // 0xE06D7363(C++ 异常)/0x8001010D(RPC_E_WRONG_THREAD)都被归一成 E 段码。
    snprintf(buf, sizeof(buf),
             "bus: SEH 层捕获原生异常 0x%08X,该 UI 动作已跳过(页面/列表可能未完成刷新)",
             0xE0000000u | code);
    CCGSLLogger::instance().error(buf);
    // stderr 兜底:进程随后被终结时,日志文件可能没机会落盘。
    std::fputs(buf, stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

void runBusActionSafe(const std::function<void()>& action)
{
    __try {
        action();
    } __except ((GetExceptionCode() == 0x8001010D || GetExceptionCode() == 0xE06D7363)
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        logBusSeh(GetExceptionCode());
    }
}

} // namespace

AppBus& AppBus::instance()
{
    static AppBus bus;
    return bus;
}

void AppBus::setDispatcher(winrt::Microsoft::UI::Dispatching::DispatcherQueue const& queue)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_queue = queue;
    if (queue) {
        // Create the drain timer on the caller's (UI) thread.
        m_timer = queue.CreateTimer();
        m_timer.Interval(std::chrono::milliseconds(16));
        m_timer.IsRepeating(true);
        m_timer.Tick([this](auto&&, auto&&) {
            std::vector<std::function<void()>> batch;
            {
                std::lock_guard<std::mutex> inner(m_mutex);
                while (!m_pending.empty()) {
                    batch.push_back(std::move(m_pending.front()));
                    m_pending.pop();
                }
            }
            // 批次身份:本 Tick 的代号 + 本批动作总数(诊断用;见 AppBus.h)。
            m_tickGen.fetch_add(1, std::memory_order_relaxed);
            m_batchIndex.store(0, std::memory_order_relaxed);
            m_batchSize.store(batch.size(), std::memory_order_relaxed);
            for (auto& action : batch) {
                m_batchIndex.fetch_add(1, std::memory_order_relaxed);
                if (action) {
                    // 双层隔离:runBusActionSafe 吞掉 SEH/WinRT 原生异常,
                    // runUiAction 分类记录 C++ 异常并把原因交给错误出口
                    // (主窗口 InfoBar)。绝不让异常逃出 Tick 回调。
                    ccgsl::ui::runUiAction("AppBus", "dispatch", [&action]() {
                        runBusActionSafe(action);
                    });
                }
            }
        });
        m_timer.Start();
    } else {
        m_timer = nullptr;
    }
}

bool AppBus::hasDispatcher() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_queue != nullptr;
}

void AppBus::dispatch(std::function<void()> action)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_queue) {
            m_pending.push(std::move(action));
            return;
        }
    }
    // No dispatcher yet (very early startup): run inline.
    // 启动早期路径(窗口未创建)同样隔离:构造期异常不得冒泡到
    // OnLaunched 之外——那会直接终结进程。
    try {
        action();
    } catch (...) {
        CCGSL_LOG_ERROR("bus: inline dispatch 异常 " +
                        ccgsl::wideToUtf8(ccgsl::ui::describeCurrentException()));
    }
}

bool AppBus::dispatchSaturated() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_queue && m_pending.size() > 256;
}

void AppBus::runWorker(std::function<void()> fn)
{
    std::thread([fn = std::move(fn)]() {
        try {
            fn();
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("worker: hresult_error 0x"
                            + ccgsl::hresultHex(static_cast<unsigned>(e.code())) + " "
                            + winrt::to_string(e.message()));
            logWorkerStack();
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("worker: exception " + std::string(e.what()));
            logWorkerStack();
        } catch (...) {
            CCGSL_LOG_ERROR("worker: unknown exception");
            logWorkerStack();
        }
    }).detach();
}

void AppBus::requestNav(const std::string& tag)
{
    dispatch([this, tag]() {
        if (m_navRequest) {
            m_navRequest(tag);
        }
    });
}

void AppBus::showMainWindow()
{
    dispatch([this]() {
        if (m_showMainWindow) {
            m_showMainWindow();
        }
    });
}

void AppBus::requestQuit()
{
    dispatch([this]() {
        if (m_quitRequest) {
            m_quitRequest();
        }
    });
}

void AppBus::openServerWindow(const std::string& name)
{
    dispatch([this, name]() {
        try {
            const auto win = ensureServerWindow(name);
            win.SetServerName(winrt::to_hstring(name));
            win.Activate();
        } catch (...) {
        }
    });
}

void AppBus::openServerWindowPage(const std::string& name, const std::string& tag,
                                  const ServerInstanceToken& expectedInstance)
{
    dispatch([this, name, tag, expectedInstance]() {
        std::string step = "begin";
        try {
            const auto win = ensureServerWindow(name, expectedInstance);
            step = "setname";
            win.SetServerName(winrt::to_hstring(name));
            // 先激活窗口再切换页面:窗口刚构造时 NavigationView 尚未加载,
            // 立即设置 SelectedItem 会抛 E_ILLEGAL_METHOD_CALL,导致窗口
            // 永远无法显示(编辑配置按钮失灵)。激活后延迟一拍再选页。
            step = "activate";
            win.Activate();
            step = "openpage";
            const auto request = winrt::get_self<winrt::CCGSL::implementation::ServerWindow>(win)
                                     ->OwnerSnapshot();
            dispatch([win, tag, request]() {
                if (!request.current()) return;
                try {
                    auto* impl =
                        winrt::get_self<winrt::CCGSL::implementation::ServerWindow>(win);
                    impl->OpenPage(tag);
                } catch (const winrt::hresult_error& e) {
                    CCGSL_LOG_ERROR("openServerWindowPage deferred OpenPage failed (hr=0x"
                                    + ccgsl::hresultHex(static_cast<unsigned>(e.code()))
                                    + "): " + winrt::to_string(e.message()));
                } catch (const std::exception& e) {
                    CCGSL_LOG_ERROR("openServerWindowPage deferred OpenPage failed: "
                                    + std::string(e.what()));
                } catch (...) {
                    CCGSL_LOG_ERROR("openServerWindowPage deferred OpenPage failed: unknown");
                }
            });
        } catch (const winrt::hresult_error& e) {
            CCGSL_LOG_ERROR("openServerWindowPage failed at '" + step + "' (hr=0x"
                            + ccgsl::hresultHex(static_cast<unsigned>(e.code()))
                            + ") name=" + name + " tag=" + tag + ": "
                            + winrt::to_string(e.message()));
        } catch (const std::exception& e) {
            CCGSL_LOG_ERROR("openServerWindowPage failed at '" + step + "' name=" + name
                            + " tag=" + tag + ": " + std::string(e.what()));
        } catch (...) {
            CCGSL_LOG_ERROR("openServerWindowPage failed at '" + step + "' name=" + name
                            + " tag=" + tag + ": unknown");
        }
    });
}

bool AppBus::commitServerDetailRename(const ui::ServerDetailSnapshot& previous,
                                      const std::string& newName)
{
    const auto owner = previous.owner.lock();
    if (!owner || !owner->matches(previous)) return false;
    auto& slots = serverWindowSlots();
    const auto old = slots.find(previous.name);
    if (old == slots.end() || old->second.owner != owner) return false;
    if (newName == previous.name) return previous.current();
    if (!owner->commitRename(previous, newName)) return false;
    ServerWindowSlot moving = old->second;
    slots.erase(old);
    // A window opened during the rename completion gap keeps its draft, but
    // cannot become a second writable owner for the same entity.
    if (const auto conflict = slots.find(newName); conflict != slots.end()) {
        conflict->second.owner->invalidate();
        retiredServerWindows().push_back(conflict->second);
        slots.erase(conflict);
    }
    slots.emplace(newName, moving);
    moving.window.SetServerName(winrt::to_hstring(newName));
    return true;
}

void AppBus::applyTheme(ccgsl::ui::ThemeMode mode)
{
    dispatch([this, mode]() {
        if (m_themeApplier) {
            m_themeApplier(mode);
        }
        for (const auto& entry : serverWindowSlots()) {
            winrt::get_self<winrt::CCGSL::implementation::ServerWindow>(entry.second.window)
                ->ApplyTheme(mode);
        }
        for (const auto& entry : retiredServerWindows()) {
            winrt::get_self<winrt::CCGSL::implementation::ServerWindow>(entry.window)
                ->ApplyTheme(mode);
        }
    });
}

void AppBus::showGlobalDialog(const std::wstring& title, const std::wstring& msg)
{
    dispatch([this, title, msg]() {
        if (m_globalDialog) {
            try {
                m_globalDialog(title, msg);
            } catch (const std::exception& e) {
                CCGSL_LOG_ERROR("global dialog: " + std::string(e.what()));
            } catch (...) {
            }
        } else {
            CCGSL_LOG_INFO("global dialog unavailable: " + winrt::to_string(title));
        }
    });
}

} // namespace ccgsl
