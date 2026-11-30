#pragma once
// NOTE: this header deliberately contains NO #include lines.
// It must be #included INSIDE `namespace winrt::CCGSL::implementation`,
// AFTER `#include "pch.h"` and the global using-directives
// (using namespace winrt; using namespace Microsoft::UI::Xaml;
//  using namespace Microsoft::UI::Xaml::Controls;
//  using namespace Microsoft::UI::Xaml::Media;), because its code relies on
// those names being in scope.

    namespace {

    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    hstring W(const std::wstring& s)
    {
        // 文本按当前语言翻译(en_US 查表;无词条回退原文)。
        return ccgsl::tr(s.c_str());
    }

    

    Grid makeRow(const wchar_t* label, FrameworkElement control)
    {
        Grid g;
        ColumnDefinition c0;
        c0.Width(GridLengthHelper::FromPixels(220));
        g.ColumnDefinitions().Append(c0);
        ColumnDefinition c1;
        c1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
        g.ColumnDefinitions().Append(c1);

        TextBlock lb;
        lb.Text(ccgsl::tr(label));
        lb.TextWrapping(TextWrapping::Wrap);
        lb.Margin(ThicknessHelper::FromLengths(0, 0, 12, 0));
        lb.VerticalAlignment(VerticalAlignment::Center);
        lb.Opacity(0.8);
        g.Children().Append(lb);
        Grid::SetColumn(lb, 0);

        control.VerticalAlignment(VerticalAlignment::Center);
        g.Children().Append(control);
        Grid::SetColumn(control, 1);
        return g;
    }

    // receiver 非空时套用扁平卡片样式(styleCardFlat)。原第二个形参 hoverLift
    // 从未参与样式 —— 10 个调用点全写 `false` 却毫无作用(F-607),已删除;
    // 注意这**不是**在复活 styleCard 的悬停上浮/阴影链(那条链默认关闭的依据
    // 见 ui/CardUtils.cpp,不得触碰)。
    Border makeCard(const Microsoft::UI::Xaml::FrameworkElement& receiver = nullptr)
    {
        Border card;
        card.BorderThickness(ThicknessHelper::FromUniformLength(1));
        card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        card.Padding(ThicknessHelper::FromLengths(16, 14, 16, 14));
        card.Background(lookupBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackCardBg));
        card.BorderBrush(lookupBrush(L"CardStrokeColorDefaultBrush", ccgsl::ui::kFallbackCardStroke));
        if (receiver) {
            ccgsl::ui::styleCardFlat(card);
        }
        StackPanel rows;
        rows.Spacing(12);
        card.Child(rows);
        return card;
    }

    StackPanel cardRows(const Border& card)
    {
        return card.Child().as<StackPanel>();
    }

    ToggleSwitch makeToggle(const std::string& group, const std::string& key, bool def)
    {
        ToggleSwitch ts;
        ts.OnContent(box_value(ccgsl::tr(L"开")));
        ts.OffContent(box_value(ccgsl::tr(L"关")));
        ts.IsOn(ccgsl::CCGSLConfigManager::instance().boolValue(group, key, def));
        ts.HorizontalAlignment(HorizontalAlignment::Left);
        ts.Toggled([ts, group, key](auto&&, auto&&) {
            ccgsl::CCGSLConfigManager::instance().setBool(group, key, ts.IsOn());
        });
        return ts;
    }

    // 下拉框规格(标签/取值/配置组/键/默认值)。
    struct ComboSpec {
        std::vector<std::wstring> labels;
        std::vector<std::string> values;
        std::string group;
        std::string key;
        std::string def;
    };

    ComboBox makeCombo(const ComboSpec& s)
    {
        ComboBox cb;
        cb.MinWidth(220);
        int sel = -1;
        const std::string current = ccgsl::CCGSLConfigManager::instance().value(s.group, s.key, s.def);
        for (size_t i = 0; i < s.labels.size(); ++i) {
            cb.Items().Append(box_value(ccgsl::tr(s.labels[i].c_str())));
            if (i < s.values.size() && s.values[i] == current) {
                sel = static_cast<int>(i);
            }
        }
        cb.SelectedIndex(sel < 0 ? 0 : sel);
        cb.SelectionChanged([cb, values = s.values, group = s.group, key = s.key](auto&&, auto&&) {
            const int i = cb.SelectedIndex();
            if (i >= 0 && static_cast<size_t>(i) < values.size()) {
                ccgsl::CCGSLConfigManager::instance().setString(group, key, values[i]);
            }
        });
        return cb;
    }

    } // namespace
