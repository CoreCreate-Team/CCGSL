#include "pch.h"
#include "ServerCommandPage.xaml.h"
#if __has_include("ServerCommandPage.g.cpp")
#include "ServerCommandPage.g.cpp"
#endif


#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "ui/AppBus.h"
#include "ui/DialogUtils.h"
#include "ui/Pages/ConsoleLineSplit.h"   // F-533:控制台切行单一来源(文件作用域,理由同上)

#include <winrt/Microsoft.UI.Xaml.Documents.h>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Documents;
using namespace Microsoft::UI::Xaml::Input;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "ServerCommandPageDetail.h"

    void ServerCommandPage::QueueAppend(const std::wstring& text)
    {
        m_flushPending += text;
        // Cap the pending buffer so a sustained flood cannot grow unbounded.
        if (m_flushPending.size() > 128 * 1024) {
            m_flushPending.erase(0, m_flushPending.size() - 128 * 1024);
        }
    }

    void ServerCommandPage::FlushPending()
    {
        if (m_flushPending.empty()) {
            return;
        }
        const std::wstring text = std::move(m_flushPending);
        m_flushPending.clear();
        AppendText(text);
    }

    void ServerCommandPage::AppendText(const std::wstring& text)
    {
        // Raw buffer for the error-analysis handoff (bounded).
        m_buffer += text;
        if (m_buffer.size() > 200 * 1024) {
            m_buffer.erase(0, m_buffer.size() - 200 * 1024);
        }

        // Feed complete lines to the rich console; keep any trailing partial line.
        // 切行 + 回车(覆盖)规则走单一实现:与 ColorModeToggle 的重放路径同一条规则。
        // 注意用**成员**汇编器(不是一次性的 forEachConsoleLine):'\r' 之后
        // 光标要停在行首等下一笔覆盖,而 '\r' 完全可能落在两次 flush 之间。
        m_lineAsm.feed(text, [this](const std::wstring& line) { AppendColoredLine(line); });
        ScrollToEnd();
    }

    void ServerCommandPage::AppendColoredLine(const std::wstring& line)
    {
        // F-532:闸门是本页成员,不再是函数内 static(进程级共享会让其余页面
        // 在这一页打满 200 行后静默停止记录诊断日志)。
        if (m_logGate.beforeLine()) {
            CCGSL_LOG_INFO("console: line " + std::to_string(m_logGate.lines)
                           + " len=" + std::to_string(line.size()));
        }
        m_logGate.noteLineAdvanced();
        auto blocks = ConsoleOutput().Blocks();
        if (blocks.Size() >= 2000) {
            blocks.RemoveAt(0);
        }

        Paragraph paragraph;
        Run run;
        // #3 终端显示风格:原始文本模式不翻译、不着色(ANSI 已在解码层剥离);
        // CCGSL 模式保留翻译与日志级别着色。
        run.Text(hstring(m_colorMode ? translateLine(line) : line));

        if (m_colorMode) {
            switch (ccgsl::logLevelForLine(line)) {
                case ccgsl::LogLevel::Info: run.Foreground(levelBrush(kConsoleInfoRgb)); break;
                case ccgsl::LogLevel::Warn: run.Foreground(levelBrush(kConsoleWarnRgb)); break;
                case ccgsl::LogLevel::Error: run.Foreground(levelBrush(kConsoleErrorRgb)); break;
                case ccgsl::LogLevel::Debug: run.Foreground(levelBrush(kConsoleDebugRgb)); break;
                default: break;
            }
        }

        paragraph.Inlines().Append(run);
        blocks.Append(paragraph);
        if (m_logGate.afterLine()) {
            CCGSL_LOG_INFO("console: appended " + std::to_string(m_logGate.lines - 1));
        }
    }

    void ServerCommandPage::ColorModeToggle_Changed(IInspectable const& sender,
                                                    RoutedEventArgs const&)
    {
        // 切换显示风格后重放缓冲区,整屏立即按新风格渲染。
        const bool checked = ColorModeToggle().IsChecked().GetBoolean();
        if (checked == m_colorMode) {
            return;
        }
        m_colorMode = checked;
        ConsoleOutput().Blocks().Clear();
        // 与 AppendText 同一份切行 + 回车规则;重放是**一次性**的(整段缓冲区
        // 从头喂一遍),不需要跨调用保留光标。m_buffer 里已经含未成行的尾部
        // (AppendText 先 += text 再切行)⇒ 不再额外拼一次尾部(旧代码拼了
        // m_pendingLine,重放时尾部那半行会多出现一次)。
        ccgsl::ui::forEachConsoleLine(m_buffer,
                                      [this](const std::wstring& line) {
                                          AppendColoredLine(line);
                                      });
        ScrollToEnd();
    }

    void ServerCommandPage::ScrollToEnd()
    {
        const auto scroller = ConsoleScroller();
        if (scroller) {
            scroller.UpdateLayout();
            scroller.ScrollToVerticalOffset(scroller.ScrollableHeight());
        }
    }

}

