#include "pch.h"
#include "ModPage.xaml.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLCurseForgeKey.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLServerManager.h"
#include "ui/AppBus.h"
#include "ui/DialogUtils.h"
#include "ui/Pages/ModInstallQueue.h"
#include "ui/Pages/ModPageVersionDetect.h"
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <algorithm>
#include <thread>

using json = nlohmann::json;
using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation {
#include "ModPageDetail.h"
#include "ModPageDetailDialogs.h"

namespace {
struct CartItem {
    ProjectInfo project;
    std::string mc, versionId;
    ccgsl::ui::LoaderOption loader;
    std::wstring versionLabel;
};

// Owned by the UI dispatcher. Navigation creates new ModPage instances; the queue belongs to
// the app session. Workers receive only immutable requests and an atomic cancellation flag.
struct Cart {
    std::vector<CartItem> items;
    std::string server;
    ccgsl::ServerInstanceToken owner;
    std::wstring notice;
    std::shared_ptr<std::atomic<bool>> cancel;
    size_t done = 0, total = 0;
    bool open = false;
    weak_ref<ModPage> page;
};
Cart cart;

auto findItem(const ProjectInfo& p)
{
    return std::find_if(cart.items.begin(), cart.items.end(), [&](const CartItem& item) {
        return item.project.source == p.source && item.project.id == p.id;
    });
}

void clearPins()
{
    for (auto& item : cart.items) {
        item.mc.clear();
        item.loader = {};
        item.versionId.clear();
        item.versionLabel.clear();
    }
}

std::string upperPlatform(std::string loader)
{
    if (loader == "velocity") return "VELOCITY";
    if (loader == "waterfall") return "WATERFALL";
    if (loader == "paper" || loader == "purpur" || loader == "folia") return "PAPER";
    return {};
}
} // namespace

void ModPage::RefreshCart(bool rebuildRows)
{
    cart.page = get_weak();
    const bool busy = bool(cart.cancel);
    const auto shown = Visibility::Visible, hidden = Visibility::Collapsed;
    BrowseFilters().Visibility(cart.open ? hidden : shown);
    ModCardGrid().Visibility(cart.open ? hidden : shown);
    PagerPanel().Visibility(cart.open ? hidden : shown);
    CartPanel().Visibility(cart.open ? shown : hidden);
    QueueActions().Visibility(cart.open ? shown : hidden);
    QueueToggle().Content(box_value(cart.open ? ccgsl::tr(L"继续浏览")
        : hstring(ccgsl::trs(L"安装队列") + L" (" + std::to_wstring(cart.items.size()) + L")")));
    CartNotice().Text(hstring(cart.notice));
    CartNotice().Visibility(cart.notice.empty() ? hidden : shown);
    QueueServer().IsEnabled(!busy);
    QueueInstall().IsEnabled(!busy && !cart.items.empty() && bool(cart.owner));
    QueueCancel().Visibility(busy ? shown : hidden);
    QueueCancel().IsEnabled(busy && !cart.cancel->load());
    QueueProgress().Visibility(busy ? shown : hidden);
    QueueProgress().IsIndeterminate(busy && cart.total == 0);
    QueueProgress().Value(cart.total ? 100.0 * cart.done / cart.total : 0.0);
    if (!rebuildRows || !cart.open) return;
    LoadQueueServers();
    QueueInstall().IsEnabled(!busy && !cart.items.empty() && bool(cart.owner));
    auto rows = QueueRows().Children();
    rows.Clear();
    if (cart.items.empty()) {
        TextBlock empty;
        empty.Text(ccgsl::tr(L"队列为空。请在模组或插件卡片上点击“加入队列”。"));
        empty.TextWrapping(TextWrapping::Wrap);
        rows.Append(empty);
        return;
    }
    for (const auto& item : cart.items) {
        Grid row;
        row.ColumnSpacing(8);
        ColumnDefinition textCol, optionsCol, removeCol;
        textCol.Width(GridLength{1, GridUnitType::Star});
        optionsCol.Width(GridLength{1, GridUnitType::Auto});
        removeCol.Width(GridLength{1, GridUnitType::Auto});
        row.ColumnDefinitions().Append(textCol);
        row.ColumnDefinitions().Append(optionsCol);
        row.ColumnDefinitions().Append(removeCol);
        StackPanel labels;
        TextBlock title, detail;
        title.Text(H(item.project.title));
        title.TextWrapping(TextWrapping::Wrap);
        detail.Opacity(0.7);
        detail.TextWrapping(TextWrapping::Wrap);
        const auto mode = item.versionLabel.empty() ? ccgsl::trs(L"自动选择版本") : item.versionLabel;
        detail.Text(hstring(ccgsl::utf8ToWide(item.project.source) + L" · " + mode));
        labels.Children().Append(title);
        labels.Children().Append(detail);
        row.Children().Append(labels);
        const auto weak = get_weak();
        Button edit, remove;
        edit.Content(box_value(ccgsl::tr(L"选择版本")));
        edit.IsEnabled(!busy && bool(cart.owner));
        edit.Click([weak, project = item.project](auto&&, auto&&) {
            if (auto self = weak.get(); self && !cart.cancel && cart.owner)
                self->OpenInstallOptions(project, cart.server);
        });
        remove.Content(box_value(ccgsl::tr(L"移除")));
        remove.IsEnabled(!busy);
        remove.Click([weak, project = item.project](auto&&, auto&&) {
            if (auto self = weak.get(); self && !cart.cancel) {
                const auto it = findItem(project);
                if (it != cart.items.end()) cart.items.erase(it);
                cart.notice.clear();
                self->RefreshCart(true);
            }
        });
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(
            remove, hstring(ccgsl::trs(L"移除") + L" " + ccgsl::utf8ToWide(item.project.title)));
        Grid::SetColumn(edit, 1);
        Grid::SetColumn(remove, 2);
        row.Children().Append(edit);
        row.Children().Append(remove);
        rows.Append(row);
    }
}

void ModPage::LoadQueueServers()
{
    m_updatingServerList = true;
    auto combo = QueueServer();
    combo.Items().Clear();
    int selected = -1;
    auto& manager = ccgsl::CCGSLServerManager::instance();
    for (const auto& server : manager.serverList()) {
        const auto name = ccgsl::jget(server, "name", std::string());
        if (name.empty()) continue;
        if (name == cart.server && manager.serverInstanceMatches(name, cart.owner))
            selected = static_cast<int>(combo.Items().Size());
        combo.Items().Append(box_value(H(name)));
    }
    combo.SelectedIndex(selected);
    if (selected == -1 && !cart.server.empty() && !cart.cancel) {
        cart.server.clear();
        cart.owner.reset();
        clearPins();
        cart.notice = ccgsl::trs(L"服务器已变更，请重新选择。");
        CartNotice().Text(hstring(cart.notice));
        CartNotice().Visibility(Visibility::Visible);
    }
    m_updatingServerList = false;
}

void ModPage::QueueServer_SelectionChanged(winrt::Windows::Foundation::IInspectable const&, SelectionChangedEventArgs const&)
{
    if (!m_ready || m_updatingServerList || cart.cancel) return;
    auto selected = QueueServer().SelectedItem();
    if (!selected) return;
    auto name = ccgsl::wideToUtf8(unbox_value<hstring>(selected).c_str());
    auto token = ccgsl::CCGSLServerManager::instance().serverInstanceToken(name);
    if (name != cart.server || token != cart.owner) clearPins();
    cart.server = std::move(name);
    cart.owner = std::move(token);
    cart.notice.clear();
    if (!cart.owner) cart.notice = ccgsl::trs(L"服务器正忙，请稍后重新选择。");
    RefreshCart(true);
}

void ModPage::AddToQueue(const ProjectInfo& project)
{
    if (cart.cancel) {
        cart.notice = ccgsl::trs(L"正在安装。安装完成后可继续添加。");
    } else if (findItem(project) != cart.items.end()) {
        cart.notice = ccgsl::utf8ToWide(project.title) + L" · " + ccgsl::trs(L"已在队列中");
    } else {
        cart.items.push_back({project});
        cart.notice = ccgsl::utf8ToWide(project.title) + L" · " + ccgsl::trs(L"已加入队列");
    }
    RefreshCart(false);
}

void ModPage::QueueToggle_Click(winrt::Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
{
    cart.open = !cart.open;
    RefreshCart(true);
}

void ModPage::QueueCancel_Click(winrt::Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
{
    if (!cart.cancel) return;
    cart.cancel->store(true);
    cart.notice = ccgsl::trs(L"正在取消…");
    RefreshCart(false);
}

void ModPage::OpenInstallOptions(const ProjectInfo& project, const std::string& serverName)
{
    if (cart.cancel || !cart.owner) return;
    ccgsl::ui::clearMcVersionCache();
    const auto target = ccgsl::ui::resolveModInstallTarget(serverName);
    const auto environment = ccgsl::ui::modInstallEnvironment(target, project.source, project.kind);
    if (!environment.error.empty()) { ShowResult(environment.error); return; }
    const auto loader = project.source == "hangar" ? upperPlatform(environment.loader) : environment.loader;
    if (project.source == "hangar" && !environment.loader.empty() && loader.empty()) {
        ShowResult(ccgsl::trs(L"所选服务器不支持此平台的插件。")); return;
    }
    const auto mc = project.source == "hangar" && hangarProxy(loader) ? std::string{} :
        ccgsl::ui::mcVersionForServer(target.root, target.coreName);
    const bool mirror = mcimOn(McimToggle());
    auto st = std::make_shared<InstallDialogState>();
    st->loaderValues = std::make_shared<std::vector<ccgsl::ui::LoaderOption>>();
    st->verKeys = std::make_shared<std::vector<std::string>>();
    st->loadedKey = std::make_shared<std::string>();
    ContentDialog dialog;
    ccgsl::ui::applyDialogTheme(dialog);
    dialog.Title(box_value(H(project.title)));
    dialog.PrimaryButtonText(ccgsl::tr(L"保存选择"));
    dialog.CloseButtonText(ccgsl::tr(L"取消"));
    dialog.DefaultButton(ContentDialogButton::Primary);
    dialog.XamlRoot(XamlRoot());
    dialog.Content(buildInstallDialogContent(project, true, loader,
                                               environment.cfLoader, mc, st));
    const auto weak = get_weak();
    const auto reload = makeVersionReloader(weak, project, mirror, st, environment);
    auto gvToken = st->gvBox.SelectionChanged([reload](auto&&, auto&&) { reload(false); });
    auto ldToken = st->loaderBox.SelectionChanged([reload](auto&&, auto&&) { reload(false); });
    const auto old = findItem(project);
    if (old != cart.items.end()) {
        st->previousVersion = old->versionId;
        if (hangarProxy(loader)) st->proxyVersion.Text(H(old->mc));
    }
    auto versionTimer = DispatcherQueue().CreateTimer();
    versionTimer.IsRepeating(false);
    versionTimer.Interval(std::chrono::milliseconds(350));
    auto timerToken = versionTimer.Tick([reload](auto&&, auto&&) { reload(false); });
    auto proxyToken = st->proxyVersion.TextChanged([st, versionTimer](auto&&, auto&&) {
        st->loadedKey->clear();
        st->verKeys->clear();
        st->verBox.Items().Clear();
        versionTimer.Start();
    });
    if (!mc.empty()) {
        st->gvBox.Items().Clear();
        st->gvBox.Items().Append(box_value(H(mc)));
        st->gvBox.SelectedIndex(0);
    } else if (!hangarProxy(loader)) {
        startGameVersionLoad(weak, project, mirror, st, mc);
    }
    reload(false);
    dialog.PrimaryButtonClick([st](ContentDialog const&, ContentDialogButtonClickEventArgs const& args) {
        if (st->modeBox.SelectedIndex() != 1) return;
        const int index = st->verBox.SelectedIndex();
        if (index < 0 || static_cast<size_t>(index) >= st->verKeys->size()) {
            args.Cancel(true);
            st->rvHint.Text(ccgsl::tr(L"请先选择可用的发布版本。"));
        }
    });
    dialog.Closed([weak, project, owner = cart.owner, st, gvToken, ldToken,
                   versionTimer, timerToken, proxyToken]
                  (ContentDialog const&, ContentDialogClosedEventArgs const& args) {
        st->closed = true;
        if (st->cancelVersions) st->cancelVersions->store(true);
        versionTimer.Stop();
        versionTimer.Tick(timerToken);
        st->proxyVersion.TextChanged(proxyToken);
        st->gvBox.SelectionChanged(gvToken);
        st->loaderBox.SelectionChanged(ldToken);
        if (args.Result() != ContentDialogResult::Primary || cart.owner != owner || cart.cancel) return;
        auto item = findItem(project);
        if (item == cart.items.end()) return;
        if (st->modeBox.SelectedIndex() == 1) {
            const auto vi = st->verBox.SelectedIndex(), li = st->loaderBox.SelectedIndex();
            if (vi < 0 || li < 0 || static_cast<size_t>(vi) >= st->verKeys->size() ||
                static_cast<size_t>(li) >= st->loaderValues->size()) return;
            item->mc = selectedGameVersion(st);
            item->loader = st->loaderValues->at(li);
            item->versionId = st->verKeys->at(vi);
            item->versionLabel = std::wstring(unbox_value<hstring>(st->verBox.SelectedItem()));
        } else {
            *item = {project};
        }
        cart.notice.clear();
        if (auto self = weak.get(); self && self->uiAlive()) self->RefreshCart(true);
    });
    ccgsl::ui::showDialogTotal(dialog);
}

void ModPage::QueueInstall_Click(winrt::Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
{
    if (cart.cancel || cart.items.empty() || !cart.owner) return;
    auto& manager = ccgsl::CCGSLServerManager::instance();
    if (!manager.serverInstanceMatches(cart.server, cart.owner)) {
        cart.notice = ccgsl::trs(L"服务器已变更，请重新选择。");
        RefreshCart(true);
        return;
    }
    const auto target = ccgsl::ui::resolveModInstallTarget(cart.server);
    if (!target.error.empty()) { cart.notice = target.error; RefreshCart(false); return; }
    ccgsl::ui::clearMcVersionCache();
    const auto detected = ccgsl::ui::mcVersionForServer(target.root, target.coreName);
    std::vector<ccgsl::AddonInstallRequest> requests;
    for (const auto& item : cart.items) {
        const auto& p = item.project;
        const auto env = ccgsl::ui::modInstallEnvironment(target, p.source, p.kind);
        if (!env.error.empty()) {
            cart.notice = ccgsl::utf8ToWide(p.title) + L" · " + env.error;
            RefreshCart(false);
            return;
        }
        auto mc = item.versionId.empty() ? detected : item.mc;
        auto loader = env.loader;
        int cfLoader = env.cfLoader;
        if (p.source == "hangar") loader = upperPlatform(loader);
        if (!item.versionId.empty()) {
            if (p.source == "curseforge") {
                cfLoader = item.loader.curseForgeLoaderType();
                if (cfLoader > 0) loader = ccgsl::toLower(ccgsl::wideToUtf8(item.loader.label));
            } else {
                loader = item.loader.value;
            }
        }
        if (p.source == "hangar" && hangarProxy(loader) && item.versionId.empty()) {
            cart.notice = ccgsl::utf8ToWide(p.title) + L" · " +
                ccgsl::trs(L"请点击“选择版本”并填写代理软件版本。");
            RefreshCart(false);
            return;
        }
        auto expectedLoader = p.source == "hangar" ? upperPlatform(env.loader) : env.loader;
        if (!item.versionId.empty() && ((!env.loader.empty() && loader != expectedLoader)
            || (!hangarProxy(loader) && !detected.empty() && mc != detected))) {
            cart.notice = ccgsl::utf8ToWide(p.title) + L" · " +
                ccgsl::trs(L"所选版本与当前服务器不匹配，请重新选择版本。");
            RefreshCart(false);
            return;
        }
        if (loader.empty() || mc.empty()) {
            cart.notice = ccgsl::utf8ToWide(p.title) + L" · " +
                ccgsl::trs(L"无法识别游戏版本或加载器。请点击“选择版本”手动设置。");
            RefreshCart(false);
            return;
        }
        requests.push_back({p.source, p.id, p.slug, p.title, mc, loader, item.versionId,
                            cfLoader, std::filesystem::path(ccgsl::utf8ToWide(env.directory))});
    }
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    const bool mirror = mcimOn(McimToggle());
    cart.cancel = cancelled;
    cart.done = cart.total = 0;
    cart.notice = ccgsl::trs(L"正在检查已安装文件和必需的依赖项…");
    RefreshCart(true);
    auto progress = [cancelled](const std::string& message, size_t done, size_t total) {
        ccgsl::AppBus::instance().dispatch([cancelled, message, done, total] {
            if (cart.cancel != cancelled || cancelled->load()) return;
            cart.notice = ccgsl::utf8ToWide(message);
            cart.done = done;
            cart.total = total;
            if (auto page = cart.page.get(); page && page->uiAlive()) page->RefreshCart(false);
        });
    };
    try {
        std::thread([requests = std::move(requests), name = cart.server, owner = cart.owner,
                     root = std::filesystem::path(ccgsl::utf8ToWide(target.root)), cancelled, mirror, progress] {
            ccgsl::ui::ModQueueResult result;
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
                struct ApartmentExit { ~ApartmentExit() { winrt::uninit_apartment(); } } apartment;
                result = ccgsl::ui::installModQueue(name, owner, root, requests, mirror,
                    [cancelled] { return cancelled->load(); }, progress);
            } catch (...) {
                result.error = "安装中断，请检查网络和服务器文件夹后重试。";
            }
            ccgsl::AppBus::instance().dispatch([cancelled, name, result = std::move(result)] {
                if (cart.cancel != cancelled) return;
                cart.cancel.reset();
                if (result.error.empty()) {
                    cart.notice = ccgsl::utf8ToWide(name) + L" · " + ccgsl::trs(L"已安装") +
                        L" " + std::to_wstring(result.added) + ccgsl::trs(L" 个文件");
                    if (result.dependenciesAdded) cart.notice += L"（" + ccgsl::trs(L"其中依赖项") +
                        L" " + std::to_wstring(result.dependenciesAdded) + L"）";
                    if (result.present) cart.notice += L" · " + ccgsl::trs(L"已存在") +
                        L" " + std::to_wstring(result.present);
                    cart.items.clear();
                } else {
                    cart.notice = ccgsl::utf8ToWide(result.error);
                    if (result.added) cart.notice += L" · " + ccgsl::trs(L"已安装") +
                        L" " + std::to_wstring(result.added) + ccgsl::trs(L" 个文件");
                }
                if (auto page = cart.page.get(); page && page->uiAlive()) page->RefreshCart(true);
            });
        }).detach();
    } catch (...) {
        cart.cancel.reset();
        cart.notice = ccgsl::trs(L"无法开始安装，请重试。");
        RefreshCart(true);
    }
}
} // namespace winrt::CCGSL::implementation
