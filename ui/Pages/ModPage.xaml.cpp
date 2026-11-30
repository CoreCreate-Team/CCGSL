#include "pch.h"
#include "ModPage.xaml.h"
#if __has_include("ModPage.g.cpp")
#include "ModPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLCurseForgeKey.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include "nlohmann/json.hpp"

#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <regex>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "ModPageDetail.h"


    ModPage::ModPage()
    {
        InitializeComponent();
        // 占位符不走遍历替换,按语言设置。
        SearchBox().PlaceholderText(ccgsl::tr(L"搜索模组或插件名称…"));
        SourceBox().SelectedIndex(0);
        VersionBox().SelectedIndex(0);
        TypeBox().SelectedIndex(0);
        m_ready = true;
        // 重活**不进构造函数**(懒加载):LoadVersionList/Refresh 各发一次网络
        // 请求并重建整片列表。高速切页时页面常常"建完立刻被切走",这些工作
        // 落地时页面已经没了 —— 推迟到首次进入可视树,且启动前再判一次存活;
        // 从未 Loaded 的页面一次都不发。
        Loaded([weak = get_weak()](IInspectable const&, RoutedEventArgs const&) {
            const auto strong = weak.get();
            if (!strong || !strong->uiAlive()) {
                return;
            }
            strong->RefreshCart(true);
            strong->StartInitialLoad();
        });
    }

    // 首次进入可视树的初始化(懒加载落点)。幂等。
    void ModPage::StartInitialLoad()
    {
        if (m_initialLoadStarted) {
            return;
        }
        m_initialLoadStarted = true;
        LoadVersionList();
        Refresh();
    }

    ModPage::~ModPage()
    {
        // 先置"已销毁":图标解码/网络回调可能正排在 AppBus 队列里,它们醒来时
        // 必须先看到这个标志,不能再碰已经脱离视觉树的元素(见 uiAlive)。
        m_disposed.store(true);
    }

    void ModPage::ModCardPanel_SizeChanged(IInspectable const& sender, SizeChangedEventArgs const& args)
    {
        const auto panel = sender.as<ItemsWrapGrid>();
        const double viewport = args.NewSize().Width;
        const double host = ModCardGrid().ActualWidth();
        if (viewport <= 0 || host <= 0) return;

        // 搜索结果决定行数。每行的槽位数量只随列表宽度改变。
        constexpr double minColumnWidth = 340.0;
        const int columns = std::max(1, static_cast<int>(host / minColumnWidth));
        const auto root = panel.XamlRoot();
        const double scale = root ? root.RasterizationScale() : 1.0;
        const double width = std::floor(std::min(host, viewport) * scale / columns) / scale;
        if (width <= 0) return;
        if (panel.MaximumRowsOrColumns() != columns) panel.MaximumRowsOrColumns(columns);
        if (panel.ItemWidth() != width) panel.ItemWidth(width);
    }

    void ModPage::SearchButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_page = 0;
        Refresh();
    }

    void ModPage::SearchBox_KeyDown(IInspectable const&, Input::KeyRoutedEventArgs const& e)
    {
        if (e.Key() == Windows::System::VirtualKey::Enter) {
            m_page = 0;
            Refresh();
        }
    }

    void ModPage::SourceBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        m_page = 0;
        LoadVersionList();
        Refresh();
    }

    void ModPage::VersionBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (m_versionBoxLoading) {
            return; // 版本列表回填(清空/追加)引发的选择变化不刷新,避免列表重建闪烁
        }
        m_page = 0;
        Refresh();
    }

    void ModPage::TypeBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        m_page = 0;
        Refresh();
    }

    void ModPage::McimToggle_Changed(IInspectable const&, RoutedEventArgs const&)
    {
        m_page = 0;
        Refresh();
    }

    void ModPage::ServerOnlyToggle_Changed(IInspectable const&, RoutedEventArgs const&)
    {
        m_page = 0;
        Refresh();
    }

    void ModPage::PrevPage_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_page > 0) {
            --m_page;
            Refresh();
        }
    }

    void ModPage::NextPage_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ++m_page;
        Refresh();
    }

    std::string currentVersion(const ComboBox& box)
    {
        const int idx = box.SelectedIndex();
        if (idx <= 0) {
            return std::string();
        }
        return ccgsl::wideToUtf8(winrt::unbox_value_or<hstring>(box.SelectedItem(), L"").c_str());
    }

    void ModPage::LoadVersionList()
    {
        VersionBox().Items().Clear();
        VersionBox().Items().Append(box_value(ccgsl::tr(L"全部版本")));
        VersionBox().SelectedIndex(0);

        const auto weak = get_weak();
        const int srcIdx = SourceBox().SelectedIndex();
        if (srcIdx == 0) {
            const bool mcim = mcimOn(McimToggle());
            const std::wstring base = ccgsl::utf8ToWide(mcim ? mcimModrinthBase() : std::string("https://api.modrinth.com"));
            ccgsl::CCGSLDownloadApi::instance().fetchJson(
                base + L"/v2/tag/game_version",
                [weak](const json& v) {
                    if (hasError(v) || !v.is_array()) return;
                    std::vector<std::string> vers;
                    for (const auto& e : v) {
                        if (e.is_object() && e.contains("version") && e["version"].is_string()) {
                            vers.push_back(e["version"].get<std::string>());
                        }
                    }
                    ccgsl::AppBus::instance().dispatch([weak, vers]() {
                        if (const auto strong = weak.get()) {
                            auto box = strong->VersionBox();
                            // 回填期间的清空/追加会触发 SelectionChanged,抑制之,
                            // 避免首次打开时列表被无谓重建多次(闪烁来源)。
                            strong->m_versionBoxLoading = true;
                            box.Items().Clear();
                            box.Items().Append(box_value(ccgsl::tr(L"全部版本")));
                            for (const auto& s : vers) box.Items().Append(box_value(H(s)));
                            box.SelectedIndex(0);
                            strong->m_versionBoxLoading = false;
                        }
                    });
                });
        } else if (srcIdx == 1) {
            const bool mcim = mcimOn(McimToggle());
            fetchCurseForge("/v1/minecraft/version?sortDescending=true", mcim,
                [weak](const json& v) {
                    if (hasError(v) || !v.is_object() || !v.contains("data") || !v["data"].is_array()) {
                        return;
                    }
                    std::vector<std::string> vers;
                    for (const auto& e : v["data"]) {
                        if (e.is_object() && e.contains("versionString") && e["versionString"].is_string()) {
                            vers.push_back(e["versionString"].get<std::string>());
                        }
                    }
                    ccgsl::AppBus::instance().dispatch([weak, vers]() {
                        if (const auto strong = weak.get()) {
                            auto box = strong->VersionBox();
                            // 回填期间的清空/追加会触发 SelectionChanged,抑制之,
                            // 避免首次打开时列表被无谓重建多次(闪烁来源)。
                            strong->m_versionBoxLoading = true;
                            box.Items().Clear();
                            box.Items().Append(box_value(ccgsl::tr(L"全部版本")));
                            for (const auto& s : vers) box.Items().Append(box_value(H(s)));
                            box.SelectedIndex(0);
                            strong->m_versionBoxLoading = false;
                        }
                    });
                });
        }
        // Hangar:平台维度,无全局游戏版本列表,仅提供「全部版本」。
    }

    void ModPage::Refresh()
    {
        if (!m_ready) {
            return; // 初始化期事件(Checked/SelectionChanged)不触发刷新
        }
        PrevButton().IsEnabled(m_page > 0);
        NextButton().IsEnabled(false);
        PageLabel().Text(L"");
        StatusText().Text(ccgsl::tr(L"加载中…"));
        ModCardGrid().Items().Clear();
        for (int i = 0; i < 8; ++i) {
            ModCardGrid().Items().Append(ccgsl::ui::skeletonBlock(
                std::numeric_limits<double>::quiet_NaN(), 120, 10));
        }
        m_descBoxes.clear();

        const int srcIdx = SourceBox().SelectedIndex();
        const int typeIdx = currentType(TypeBox());
        const bool mcim = mcimOn(McimToggle());
        const std::string q = ccgsl::wideToUtf8(SearchBox().Text().c_str());
        const std::string ver = currentVersion(VersionBox());
        const int offset = m_page * kSearchPageSize;
        const auto weak = get_weak();
        // 列表代数:过期响应(旧刷新/旧翻页的返回)直接丢弃,避免重复重建闪烁。
        const int gen = ++m_listGen;

        if (srcIdx == 0) {
            // 资源类型分离:mod / plugin 独立检索。
            std::string typeFacet = R"(["project_type:mod","project_type:plugin"])";
            if (typeIdx == 1) typeFacet = R"(["project_type:mod"])";
            if (typeIdx == 2) typeFacet = R"(["project_type:plugin"])";
            // 「过滤仅客户端模组」开关(默认开):mod 只显示服务端可用
            // (server_side: required | optional),仅客户端可用的 mod 不展示;
            // 插件本身服务端专属,不加此过滤。
            const bool modsIncluded = (typeIdx == 0 || typeIdx == 1);
            const bool serverOnly = mcimOn(ServerOnlyToggle());
            const std::string serverFacet =
                R"(["server_side:required","server_side:optional"])";
            const std::string sidePart =
                (modsIncluded && serverOnly) ? ("," + serverFacet) : std::string();
            std::string facets = "[" + typeFacet + sidePart + "]";
            if (!ver.empty()) {
                facets = "[" + typeFacet + sidePart
                         + R"(,["versions:)" + ver + R"("]])";
            }
            const std::wstring base = ccgsl::utf8ToWide(
                mcim ? mcimModrinthBase() : std::string("https://api.modrinth.com"));
            const std::wstring url = base + ccgsl::utf8ToWide(
                "/v2/search?limit=" + std::to_string(kSearchPageSize) + "&offset=" + std::to_string(offset)
                + "&query=" + urlEncode(q) + "&facets=" + urlEncode(facets));
            ccgsl::CCGSLDownloadApi::instance().fetchJson(url, [weak, gen](const json& v) {
                const std::string text = hasError(v) ? std::string() : v.dump();
                ccgsl::AppBus::instance().dispatch([weak, text, gen]() {
                    if (const auto strong = weak.get()) {
                        strong->ApplyList(text, gen);
                    }
                });
            });
        } else if (srcIdx == 1) {
            std::string u = "/v1/mods/search?gameId=432&pageSize=" + std::to_string(kSearchPageSize)
                            + "&index=" + std::to_string(offset)
                            + "&sortField=2&sortOrder=desc";
            // classId:6=模组 5=插件。
            if (typeIdx == 1) u += "&classId=6";
            if (typeIdx == 2) u += "&classId=5";
            if (!q.empty()) u += "&searchFilter=" + urlEncode(q);
            if (!ver.empty()) u += "&gameVersion=" + urlEncode(ver);
            if (!fetchCurseForge(u, mcim,
                [weak, gen](const json& v) {
                    const std::string text = hasError(v) ? std::string() : v.dump();
                    ccgsl::AppBus::instance().dispatch([weak, text, gen]() {
                        if (const auto strong = weak.get()) {
                            strong->ApplyList(text, gen);
                        }
                    });
                })) {
                StatusText().Text(ccgsl::tr(L"请在“设置 → 整合包转换”中填写 CurseForge API Key。"));
                ModCardGrid().Items().Clear();
            }
        } else {
            // Hangar 仅有插件资源。
            if (typeIdx == 1) {
                StatusText().Text(ccgsl::tr(L"Hangar 仅提供插件。请将类型切换为“插件”。"));
                ModCardGrid().Items().Clear();
                return;
            }
            std::string u = "https://hangar.papermc.io/api/v1/projects?limit=" + std::to_string(kSearchPageSize)
                            + "&offset=" + std::to_string(offset);
            if (!q.empty()) u += "&q=" + urlEncode(q);
            ccgsl::CCGSLDownloadApi::instance().fetchJson(ccgsl::utf8ToWide(u), [weak, gen](const json& v) {
                const std::string text = hasError(v) ? std::string() : v.dump();
                ccgsl::AppBus::instance().dispatch([weak, text, gen]() {
                    if (const auto strong = weak.get()) {
                        strong->ApplyList(text, gen);
                    }
                });
            });
        }
    }

    void ModPage::ApplyList(const std::string& text, int gen)
    {
        if (gen != m_listGen) {
            return; // 过期响应:期间列表已刷新/翻页,丢弃
        }
        if (text.empty()) {
            StatusText().Text(ccgsl::tr(L"请检查网络连接。使用 CurseForge 时，还需检查 API Key。"));
            ModCardGrid().Items().Clear();
            return;
        }
        try {
            BuildCards(json::parse(text));
        } catch (...) {
            StatusText().Text(ccgsl::tr(L"无法读取发布平台返回的数据。"));
            ModCardGrid().Items().Clear();
        }
    }

    void ModPage::ShowResult(const std::wstring& message)
    {
        try {
            ContentDialog dlg;
            ccgsl::ui::applyDialogTheme(dlg);
            dlg.Title(box_value(ccgsl::tr(L"提示")));
            dlg.Content(box_value(hstring(message)));
            dlg.CloseButtonText(ccgsl::tr(L"确定"));
            dlg.XamlRoot(XamlRoot());
            ccgsl::ui::applyDialogTheme(dlg);
            ccgsl::ui::showDialogTotal(dlg);
        } catch (...) {
        }
    }
}
