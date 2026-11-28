/*
 * CCGSL - CoreCreateGameServerLauncher
 * 后台任务注册表(Forge/Fabric 安装、Steam 部署):从 AppBus 拆出的独立
 * 职责——管理框右侧红点实时显示活动任务数;管理页显示哪些服务器正在
 * 后台部署。任务变化通知经 AppBus::dispatch 派发到 UI 线程。
 */
#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace ccgsl {

class AppTasks
{
public:
    static AppTasks& instance();

    struct BackgroundTask {
        std::string id;
        std::string kind;       // forge | fabric | steam | backup | convert ...
        std::string title;
        std::string serverName; // steam: 目标服务器名(管理页状态显示)
        bool active = true;
        double progress = -1;        // -1 = 不定进度;0-100 = 确定进度
        std::wstring status;         // 当前状态文本(文件/阶段说明)
        std::function<void()> cancel; // 可选取消回调(任务中心「取消」按钮)
    };

    std::string beginTask(const std::string& kind, const std::string& title,
                          const std::string& serverName = "");
    void endTask(const std::string& id);
    void removeTask(const std::string& id); // 从注册表删除(任务中心「清除记录」)
    void updateTask(const std::string& id, double progress, const std::wstring& status);
    void setTaskCancel(const std::string& id, std::function<void()> cancel);
    int taskCount() const;
    std::vector<BackgroundTask> taskSnapshot() const;

    using VoidListener = std::function<void()>;
    uint64_t addListener(VoidListener cb);
    void removeListener(uint64_t token);
    void fireChanged();

private:
    AppTasks() = default;

    mutable std::mutex m_mutex;
    std::map<std::string, BackgroundTask> m_tasks;
    struct Entry { uint64_t token; VoidListener cb; };
    std::vector<Entry> m_listeners;
    uint64_t m_token = 1;
    uint64_t m_seq = 1;
};

} // namespace ccgsl
