#pragma once

#include "ServerWindow.g.h"

#include "ui/ThemeUtils.h"
#include "ui/ServerDetailContext.h"

#include <atomic>
#include <string>

namespace winrt::CCGSL::implementation
{
    struct ServerWindow : ServerWindowT<ServerWindow>
    {
        ServerWindow();
        explicit ServerWindow(ccgsl::ui::ServerDetailContextPtr owner);
        ccgsl::ui::ServerDetailSnapshot OwnerSnapshot() { return m_owner->snapshot(); }
        ~ServerWindow();

        // 界面是否还可用(见 DownloadPage::uiAlive 的完整说明:对象还活着但已
        // 脱离视觉树时碰它的元素,XAML 会抛 E_UNEXPECTED 后 fail-fast)。
        //
        // 注意**不能**只写 `!m_disposed && IsLoaded()`:SetServerName 是在窗口
        // 刚建立、可能还没 Loaded 时调用的,那时 IsLoaded() 还是 false ——
        // 判死会把标题栏图标直接变成空白(懒加载/加判定的典型退化)。
        // 所以口径是:"进过一次视觉树"之后才要求 IsLoaded();
        // 一次都没进过时与改造前行为一致(当它活着)。
        bool uiAlive()
        {
            // Window **不是** FrameworkElement,没有 IsLoaded:用内容根元素判。
            // 取不到根元素(窗口刚建好)时按"还没进过树"处理,与改造前行为一致。
            bool loaded = false;
            try {
                const auto root = this->Content()
                                      .try_as<winrt::Microsoft::UI::Xaml::FrameworkElement>();
                loaded = root && root.IsLoaded();
            } catch (...) {
                loaded = false;
            }
            if (loaded) {
                m_loadedSeen.store(true);
            }
            return !m_disposed.load() && (!m_loadedSeen.load() || loaded);
        }
        std::atomic<bool> m_disposed{ false };

    private:
        std::atomic<bool> m_loadedSeen{ false };

    public:

        void SetServerName(winrt::hstring const& name);

        // App-wide theme (见 ccgsl::ui::ThemeMode)。
        void ApplyTheme(ccgsl::ui::ThemeMode mode);

        // Switch the navigation to the page whose NavigationViewItem Tag matches.
        void OpenPage(const std::string& tag);

        void NavView_SelectionChanged(
            winrt::Microsoft::UI::Xaml::Controls::NavigationView const& sender,
            winrt::Microsoft::UI::Xaml::Controls::NavigationViewSelectionChangedEventArgs const& args);

    private:
        void ApplyTag(const std::string& tag);
        // 首次激活时把窗口设为默认尺寸(宽 1555px),只执行一次。
        void EnsureDefaultSize();
        // 把窗口尺寸/位置同步为主窗口当前大小(详情窗口与主窗口一致)。
        void SyncSizeToMainWindow();
        ccgsl::ui::ServerDetailContextPtr m_owner;
        bool m_mcFeatures = true;
        std::string m_serverName;
        std::string m_currentTag;
        bool m_sizedOnce = false;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ServerWindow : ServerWindowT<ServerWindow, implementation::ServerWindow>
    {
    };
}
