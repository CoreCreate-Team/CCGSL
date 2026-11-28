/*
 * CCGSL - CoreCreateGameServerLauncher
 * 主题感知画刷:创建时按当前有效主题解析主题资源,主题切换时统一刷新,
 * 保证动态创建的卡片/文本等颜色跟随浅色/深色模式。
 */
#pragma once

#include <string>
#include <unordered_map>
#include <utility>

#include <winrt/Microsoft.UI.Xaml.Media.h>

#include "ui/ThemeUtils.h"

namespace ccgsl::ui {

// WinUI3 官方主题调色板(浅色/深色),按资源键查询。
// 单一来源:resolveColor() 与下面的回退色常量都从这里取值 ——
// 以前同一颜色在"调色板"和"回退常量"里各写一份,改一处漏一处(F-628)。
// { 浅色, 深色 }
using ThemePaletteEntry = std::pair<uint32_t, uint32_t>;

// 调色板本体(浅色/深色)。Application.RequestedTheme 在运行时不可写
// (0x80131515),ThemeDictionaries 在解包应用中为空,因此按 key 直接映射
// 官方设计色;未知 key 深色时回退深灰卡面避免白卡。
inline const std::unordered_map<std::wstring, ThemePaletteEntry>& themePalette()
{
    static const std::unordered_map<std::wstring, ThemePaletteEntry> kPalette = {
        {L"CardBackgroundFillColorDefaultBrush", {0xFCFCFC, 0x1C1C1C}},
        {L"CardBackgroundFillColorSecondaryBrush", {0xF6F6F6, 0x272727}},
        {L"CardStrokeColorDefaultBrush", {0xE6E6E6, 0x2E2E2E}},
        {L"TextFillColorPrimaryBrush", {0x1A1A1A, 0xFFFFFF}},
        {L"TextFillColorSecondaryBrush", {0x666666, 0xC5C5C5}},
        {L"TextFillColorTertiaryBrush", {0x8A8A8A, 0x8A8A8A}},
        {L"ControlFillColorDefaultBrush", {0xF9F9F9, 0x2B2B2B}},
        {L"ControlStrokeColorDefaultBrush", {0xE0E0E0, 0x3B3B3B}},
        {L"SubtleFillColorSecondaryBrush", {0xE6E6E6, 0x2B2B2B}},
        {L"AccentTextFillColorPrimaryBrush", {0x005FB8, 0x99EBFF}},
        {L"AccentFillColorTertiaryBrush", {0x99EBFF, 0x005FB8}},
        // Markdown 渲染(AI 回复代码块/引用/错误)使用的键,官方设计色。
        {L"LayerFillColorDefaultBrush", {0xFFFFFF, 0x2B2B2B}},
        {L"TextOnAccentFillColorPrimaryBrush", {0xFFFFFF, 0x000000}},
        {L"SystemFillColorCriticalBrush", {0xC42B1C, 0xFF99A4}},
        {L"AccentFillColorDefaultBrush", {0x005FB8, 0x99EBFF}},
    };
    return kPalette;
}

// 调色板里某键的浅色值;键不存在时返回 0(调用方只应传表内确实有的键)。
inline uint32_t paletteLightFor(const wchar_t* key)
{
    const auto& palette = themePalette();
    const auto it = palette.find(std::wstring(key));
    return it == palette.end() ? 0u : it->second.first;
}

// 主题画刷回退色(资源缺失时的品牌色)。取值 = 调色板同键的浅色值,
// 不再各写一份 0xRRGGBB。
//
// 注意这几个常量今天其实**读不到**:所有 themeBrush() 调用点的 key 都在
// 调色板内,而 resolveColor() 命中调色板时会忽略传入的 fallback。正因如此
// 它们必须与调色板同源 —— 一旦新增/删除调色板键,它们立刻生效。
inline const uint32_t kFallbackCardBg = paletteLightFor(L"CardBackgroundFillColorDefaultBrush");
inline const uint32_t kFallbackCardBgAlt = paletteLightFor(L"CardBackgroundFillColorSecondaryBrush");
inline const uint32_t kFallbackCardStroke = paletteLightFor(L"CardStrokeColorDefaultBrush");
inline const uint32_t kFallbackTextPrimary = paletteLightFor(L"TextFillColorPrimaryBrush");
inline const uint32_t kFallbackTextSecondary = paletteLightFor(L"TextFillColorSecondaryBrush");
// 骨架屏灰在调色板里没有对应键(这是 CCGSL 自己的骨架色),保持独立取值。
constexpr uint32_t kFallbackSkeleton = 0xE6E8EC;

// 创建主题感知画刷(自动注册,主题切换时由 refreshThemeBrushes 统一刷新)。
// key:ThemeDictionaries 中的资源键(如 CardBackgroundFillColorDefaultBrush);
// fallbackRgb:资源缺失时的 0xRRGGBB 回退色。
winrt::Microsoft::UI::Xaml::Media::SolidColorBrush themeBrush(
    const wchar_t* key, uint32_t fallbackRgb);

// 主题切换后刷新全部已注册画刷(dark = 有效主题是否为深色)。
void refreshThemeBrushes(bool dark);

// 计算有效主题是否深色:0=浅色 / 1=深色 / 其他=跟随系统(读系统注册表)。
bool effectiveDarkTheme(ThemeMode mode);

} // namespace ccgsl::ui
