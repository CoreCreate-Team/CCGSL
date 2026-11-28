#pragma once

// Free helpers shared by SteamPage's split translation units.
// This header MUST be included inside `namespace winrt::CCGSL::implementation`
// (after pch.h and the global `using namespace` declarations), because the
// helpers below rely on those usings (hstring, box_value, Application, Brush,
// SolidColorBrush, Windows::UI::Color).

    namespace {

    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    hstring W(const std::wstring& s)
    {
        // 文本按当前语言翻译(en_US 查表;无词条回退原文)。
        return ccgsl::tr(s.c_str());
    }

    

    } // namespace
