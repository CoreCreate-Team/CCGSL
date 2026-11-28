#include "pch.h"
#include "MdRenderer.h"

#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>

#include <regex>
#include <sstream>
#include <vector>

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Text;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Documents;

namespace ccgsl::ui {

namespace {

Media::Brush lookup(const wchar_t* key)
{
    // 主题感知画刷:由 ThemeBrush 调色板按当前主题解析。
    return ccgsl::ui::themeBrush(key, 0x666666);
}

// 行内解析:粗体/斜体/行内代码/链接。
void renderInline(const RichTextBlock& rtb, const std::string& text, BubbleKind kind)
{
    Paragraph para;
    para.TextIndent(0);
    static const std::regex kToken(
        R"((\*\*[^*\n]+\*\*|__[^_\n]+__|~~[^~\n]+~~|`[^`\n]+`|\*[^*\s\n][^*\n]*\*|\[[^\]\n]+\]\([^)\n]+\)))");
    const auto appendRun = [&para, kind](const std::string& s, bool bold, bool italic,
                                                bool code) {
        Run run;
        run.Text(hstring(utf8ToWide(s)));
        if (bold) {
            run.FontWeight(FontWeights::SemiBold());
        }
        if (italic) {
            run.FontStyle(winrt::Windows::UI::Text::FontStyle::Italic);
        }
        if (code) {
            run.FontFamily(Media::FontFamily(L"Consolas"));
            if (const auto b = lookup(kind == BubbleKind::User ? L"TextOnAccentFillColorPrimaryBrush"
                                           : L"TextFillColorSecondaryBrush")) {
                run.Foreground(b);
            }
        }
        if (kind == BubbleKind::Error) {
            run.Foreground(lookup(L"SystemFillColorCriticalBrush"));
        }
        para.Inlines().Append(run);
    };
    const auto appendInlineCode = [&para, kind](const std::string& s) {
        Border box;
        box.CornerRadius(CornerRadiusHelper::FromUniformRadius(4));
        box.Padding(ThicknessHelper::FromLengths(5, 1, 5, 1));
        box.Background(lookup(L"LayerFillColorDefaultBrush"));
        box.BorderBrush(lookup(L"ControlStrokeColorDefaultBrush"));
        box.BorderThickness(ThicknessHelper::FromUniformLength(1));
        TextBlock tb;
        tb.Text(hstring(utf8ToWide(s)));
        tb.FontFamily(Media::FontFamily(L"Consolas"));
        tb.FontSize(12.5);
        tb.Foreground(lookup(kind == BubbleKind::User ? L"TextOnAccentFillColorPrimaryBrush"
                                  : L"TextFillColorSecondaryBrush"));
        box.Child(tb);
        InlineUIContainer c;
        c.Child(box);
        para.Inlines().Append(c);
    };
    const auto appendLink = [&para, kind](const std::string& label, const std::string& url) {
        Hyperlink link;
        Run run;
        run.Text(hstring(utf8ToWide(label)));
        if (const auto b = lookup(kind == BubbleKind::User ? L"TextOnAccentFillColorPrimaryBrush"
                                       : L"AccentTextFillColorPrimaryBrush")) {
            run.Foreground(b);
        }
        link.Inlines().Append(run);
        const std::string target = url;
        link.Click([target](Hyperlink const&, HyperlinkClickEventArgs const&) {
            openWebUrl(target);
        });
        para.Inlines().Append(link);
    };

    size_t pos = 0;
    for (std::sregex_iterator it(text.begin(), text.end(), kToken), end; it != end; ++it) {
        const auto& m = *it;
        if (m.position() > pos) {
            appendRun(text.substr(pos, m.position() - pos), false, false, false);
        }
        const std::string tok = m.str();
        if (tok.size() >= 4 && tok.substr(0, 2) == "**" && tok.substr(tok.size() - 2) == "**") {
            appendRun(tok.substr(2, tok.size() - 4), true, false, false);
        } else if (tok.size() >= 4 && tok.substr(0, 2) == "__"
                   && tok.substr(tok.size() - 2) == "__") {
            appendRun(tok.substr(2, tok.size() - 4), true, false, false);
        } else if (tok.size() >= 4 && tok.substr(0, 2) == "~~"
                   && tok.substr(tok.size() - 2) == "~~") {
            appendRun(tok.substr(2, tok.size() - 4), false, false, false); // 删除线简化
        } else if (tok.size() >= 2 && tok.front() == '`' && tok.back() == '`') {
            appendInlineCode(tok.substr(1, tok.size() - 2));
        } else if (tok.size() >= 2 && tok.front() == '*') {
            appendRun(tok.substr(1, tok.size() - 2), false, true, false);
        } else if (tok.front() == '[') {
            const size_t sp = tok.find("](");
            appendLink(tok.substr(1, sp - 1), tok.substr(sp + 2, tok.size() - sp - 3));
        } else {
            appendRun(tok, false, false, false);
        }
        pos = m.position() + m.length();
    }
    if (pos < text.size()) {
        appendRun(text.substr(pos), false, false, false);
    }
    rtb.Blocks().Append(para);
}

void styleText(const FrameworkElement& el, BubbleKind kind)
{
    if (const auto tb = el.try_as<TextBlock>()) {
        if (kind == BubbleKind::Error) {
            tb.Foreground(lookup(L"SystemFillColorCriticalBrush"));
        } else if (kind == BubbleKind::User) {
            tb.Foreground(lookup(L"TextOnAccentFillColorPrimaryBrush"));
        }
    }
    if (const auto rtb = el.try_as<RichTextBlock>()) {
        if (kind == BubbleKind::Error) {
            rtb.Foreground(lookup(L"SystemFillColorCriticalBrush"));
        } else if (kind == BubbleKind::User) {
            rtb.Foreground(lookup(L"TextOnAccentFillColorPrimaryBrush"));
        }
    }
}

RichTextBlock makeRich(const std::string& text, BubbleKind kind)
{
    RichTextBlock rtb;
    rtb.TextWrapping(TextWrapping::Wrap);
    rtb.IsTextSelectionEnabled(true);
    renderInline(rtb, text, kind);
    styleText(rtb, kind);
    return rtb;
}

// Markdown 块级正则(renderMarkdown 与块渲染 helper 共用)。
static const std::regex kFence(R"(^\s*```(.*)$)");
static const std::regex kHeading(R"(^\s*(#{1,4})\s+(.*)$)");
static const std::regex kBullet(R"(^\s*[-*]\s+(.*)$)");
static const std::regex kOrdered(R"(^\s*\d+[.)]\s+(.*)$)");
static const std::regex kOrderedNum(R"(^\s*(\d+)[.)])");
static const std::regex kQuote(R"(^\s*>\s?(.*)$)");
static const std::regex kTableRow(R"(^\s*\|.*\|\s*$)");
static const std::regex kTableSep(R"(^\s*\|[\s:\-|]+\|\s*$)");

// 代码块渲染(flushCode 提取)。
void appendCodeBlock(StackPanel& root, std::string& codeBuf, BubbleKind kind)
{
    if (codeBuf.empty()) {
        return;
    }
    Border box;
    box.CornerRadius(CornerRadiusHelper::FromUniformRadius(6));
    box.Padding(ThicknessHelper::FromLengths(10, 8, 10, 8));
    box.Background(lookup(L"LayerFillColorDefaultBrush"));
    box.BorderBrush(lookup(L"ControlStrokeColorDefaultBrush"));
    box.BorderThickness(ThicknessHelper::FromUniformLength(1));
    TextBlock tb;
    tb.Text(hstring(utf8ToWide(codeBuf)));
    tb.FontFamily(Media::FontFamily(L"Consolas"));
    tb.FontSize(12.5);
    tb.TextWrapping(TextWrapping::Wrap);
    tb.IsTextSelectionEnabled(true);
    if (kind == BubbleKind::User) {
        tb.Foreground(lookup(L"TextOnAccentFillColorPrimaryBrush"));
    }
    box.Child(tb);
    root.Children().Append(box);
    codeBuf.clear();
}

// 表格块渲染(flushTable 提取):首行表头、分隔行跳过。
void appendTableBlock(StackPanel& root, std::vector<std::string>& tableBuf,
                      BubbleKind kind)
{
    if (tableBuf.empty()) {
        return;
    }
    try {
        std::vector<std::vector<std::string>> rows;
        for (const auto& raw : tableBuf) {
            std::smatch sm;
            if (std::regex_match(raw, sm, kTableSep)) {
                continue; // | --- | 分隔行跳过。
            }
            std::vector<std::string> cells;
            std::string cell;
            for (size_t i = 0; i < raw.size(); ++i) {
                if (raw[i] == '|') {
                    cells.push_back(cell);
                    cell.clear();
                } else {
                    cell += raw[i];
                }
            }
            cells.push_back(cell);
            if (!cells.empty() && trim(cells.front()).empty()) {
                cells.erase(cells.begin());
            }
            if (!cells.empty() && trim(cells.back()).empty()) {
                cells.pop_back();
            }
            if (!cells.empty()) {
                rows.push_back(cells);
            }
        }
        if (rows.empty()) {
            tableBuf.clear();
            return;
        }
        size_t cols = 0;
        for (const auto& r : rows) {
            cols = std::max(cols, r.size());
        }
        Border frame;
        frame.CornerRadius(CornerRadiusHelper::FromUniformRadius(6));
        frame.BorderThickness(ThicknessHelper::FromUniformLength(1));
        frame.BorderBrush(lookup(L"ControlStrokeColorDefaultBrush"));
        Grid grid;
        for (size_t i = 0; i < rows.size(); ++i) {
            RowDefinition rd;
            grid.RowDefinitions().Append(rd);
        }
        for (size_t c = 0; c < cols; ++c) {
            ColumnDefinition cd;
            cd.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            grid.ColumnDefinitions().Append(cd);
        }
        for (size_t r = 0; r < rows.size(); ++r) {
            for (size_t c = 0; c < cols; ++c) {
                Border cellBox;
                cellBox.BorderThickness(ThicknessHelper::FromLengths(0, 0, 1, 1));
                cellBox.BorderBrush(lookup(L"ControlStrokeColorDefaultBrush"));
                cellBox.Padding(ThicknessHelper::FromLengths(8, 5, 8, 5));
                if (r == 0) {
                    cellBox.Background(lookup(L"LayerFillColorDefaultBrush"));
                }
                TextBlock ctb;
                const std::string cellText = c < rows[r].size() ? trim(rows[r][c])
                                                               : std::string();
                ctb.Text(hstring(utf8ToWide(cellText)));
                ctb.TextWrapping(TextWrapping::Wrap);
                ctb.IsTextSelectionEnabled(true);
                if (r == 0) {
                    ctb.FontWeight(FontWeights::SemiBold());
                }
                styleText(ctb, kind);
                cellBox.Child(ctb);
                grid.Children().Append(cellBox);
                Grid::SetRow(cellBox, static_cast<int>(r));
                Grid::SetColumn(cellBox, static_cast<int>(c));
            }
        }
        frame.Child(grid);
        root.Children().Append(frame);
    } catch (...) {
    }
    tableBuf.clear();
}

} // namespace

UIElement renderMarkdown(const std::string& md, BubbleKind kind)
{
    StackPanel root;
    root.Spacing(6);
    try {
        Automation::AutomationProperties::SetName(root, hstring(utf8ToWide(md)));
    } catch (...) {
    }


    std::istringstream ss(md);
    std::string line;
    std::string codeBuf;
    bool inCode = false;
    std::vector<std::string> tableBuf;


    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::smatch m;
        if (std::regex_match(line, m, kFence)) {
            if (inCode) {
                appendCodeBlock(root, codeBuf, kind);
                inCode = false;
            } else {
                appendCodeBlock(root, codeBuf, kind);
                inCode = true;
            }
            continue;
        }
        if (inCode) {
            codeBuf += line + "\n";
            if (codeBuf.size() > 32 * 1024) {
                codeBuf = codeBuf.substr(0, 32 * 1024);
            }
            continue;
        }
        // 表格行:连续收集,遇到非表格行时整块渲染。
        if (std::regex_match(line, m, kTableRow)) {
            tableBuf.push_back(line);
            continue;
        }
        appendTableBlock(root, tableBuf, kind);
        if (std::regex_match(line, m, kHeading)) {
            TextBlock tb;
            const std::string level = m[1].str();
            tb.Text(hstring(utf8ToWide(m[2].str())));
            tb.TextWrapping(TextWrapping::Wrap);
            tb.IsTextSelectionEnabled(true);
            tb.FontWeight(FontWeights::SemiBold());
            tb.FontSize(level.size() == 1 ? 17.0 : level.size() == 2 ? 15.5
                        : level.size() == 3 ? 14.5 : 13.5);
            styleText(tb, kind);
            root.Children().Append(tb);
            continue;
        }
        if (std::regex_match(line, m, kBullet) || std::regex_match(line, m, kOrdered)) {
            std::smatch nm;
            const bool ordered = std::regex_search(line, nm, kOrderedNum);
            Grid row;
            ColumnDefinition c0;
            c0.Width(GridLengthHelper::Auto());
            row.ColumnDefinitions().Append(c0);
            ColumnDefinition c1;
            c1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
            row.ColumnDefinitions().Append(c1);
            TextBlock marker;
            marker.Text(hstring(ordered ? utf8ToWide(nm[1].str()) + L". " : L"•  "));
            marker.Margin(ThicknessHelper::FromLengths(2, 0, 8, 0));
            styleText(marker, kind);
            row.Children().Append(marker);
            Grid::SetColumn(marker, 0);
            const auto rtb = makeRich(m[1].str(), kind);
            row.Children().Append(rtb);
            Grid::SetColumn(rtb, 1);
            root.Children().Append(row);
            continue;
        }
        if (std::regex_match(line, m, kQuote)) {
            Border box;
            box.BorderThickness(ThicknessHelper::FromLengths(3, 0, 0, 0));
            box.BorderBrush(lookup(L"AccentFillColorDefaultBrush"));
            box.Padding(ThicknessHelper::FromLengths(10, 0, 0, 0));
            box.Opacity(0.9);
            const auto rtb = makeRich(m[1].str(), kind);
            box.Child(rtb);
            root.Children().Append(box);
            continue;
        }
        if (trim(line).empty()) {
            continue;
        }
        root.Children().Append(makeRich(line, kind));
    }
    appendTableBlock(root, tableBuf, kind);
    appendCodeBlock(root, codeBuf, kind);
    return root;
}

} // namespace ccgsl::ui
