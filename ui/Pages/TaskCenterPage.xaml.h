#pragma once

#include "TaskCenterPage.g.h"

#include <cstdint>

namespace winrt::CCGSL::implementation
{
    struct TaskCenterPage : TaskCenterPageT<TaskCenterPage>
    {
        TaskCenterPage();
        ~TaskCenterPage();

    private:
        void Refresh();
        // F-621:Refresh 原为 171 NET 的单函数;按源码里已有的 3 个 `{}` 块拆开,
        // 块体逐字节搬运,调用顺序 = 原块顺序。
        void RenderActivePanel();
        // AI 开服任务(AI 方案 / AI 操作卡):可见、可取消、可清理(可重跑)。
        void RenderAiPanel();
        void RenderDonePanel();
        void RenderPendingPanel();

        uint64_t m_tasksToken = 0;
        uint64_t m_serversToken = 0;
        winrt::Microsoft::UI::Dispatching::DispatcherQueueTimer m_timer{ nullptr };
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct TaskCenterPage : TaskCenterPageT<TaskCenterPage, implementation::TaskCenterPage>
    {
    };
}
