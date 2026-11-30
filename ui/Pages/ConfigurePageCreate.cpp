#include "pch.h"
#include "ConfigurePage.xaml.h"
#if __has_include("ConfigurePage.g.cpp")
#include "ConfigurePage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLCoreCatalog.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLFabricInstaller.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLForgeInstaller.h"
#include "core/CCGSLQuiltDistribution.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLCloudProvisionPolicy.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/ActionGuard.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"
#include "ui/I18nApply.h"
#include "ui/IconUtils.h"
#include "ui/ServerDirPrompt.h"
// 卡片版式族单一来源(B4b):文件作用域包含(不要放进下面的 implementation 命名空间)。
#include "ui/Pages/CoreCardChrome.h"

#include "nlohmann/json.hpp"

#include <cctype>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <regex>
#include <sstream>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

#include "ConfigurePageDetail.h"

namespace winrt::CCGSL::implementation
{
    namespace {
    // The Maven path contains a loader identity. Modern NeoForge does not
    // encode Minecraft there: use its bounded inert --fml.mcVersion instead.
    std::string mcVersionFromWinArgs(const std::string& winArgs,
                                     const std::string& argsText, bool neoForge)
    {
        using namespace ccgsl::cloud;
        if (argsText.empty() || argsText.size() > 128 * 1024
            || argsText.find('\0') != std::string::npos) return {};
        const auto identity = cloudInitMavenIdentity(json::array({"@" + winArgs}));
        if (!identity.present || identity.rejected
            || identity.serverType != (neoForge ? "neoforge" : "forge")) return {};
        // Reuse the restore parser, but reject duplicate or partial scalar
        // tokens rather than silently choosing the first conflicting value.
        const auto scalar = [&](const char* option, std::string& value) {
            const std::regex marker(std::string(R"((?:^|\s))") + option + R"((?=\s|=|$))");
            const auto begin = std::sregex_iterator(argsText.begin(), argsText.end(), marker);
            if (begin == std::sregex_iterator()) { value.clear(); return true; }
            if (std::distance(begin, std::sregex_iterator()) != 1) return false;
            const std::regex token(std::string(R"((?:^|\s))") + option
                + R"((?:\s+|=)(?:"[A-Za-z0-9._+\-]+"|'[A-Za-z0-9._+\-]+'|[A-Za-z0-9._+\-]+)(?=\s|$))");
            if (!std::regex_search(argsText, token)) return false;
            value = provisionLaunchOption(argsText, option);
            return !value.empty();
        };
        std::string declaredMc, declaredNeo, declaredForge;
        if (!scalar(R"(--fml\.mcVersion)", declaredMc)
            || !scalar(R"(--fml\.neoForgeVersion)", declaredNeo)
            || !scalar(R"(--fml\.forgeVersion)", declaredForge)) return {};
        if ((!neoForge && !declaredNeo.empty())
            || (neoForge && (declaredMc.empty()
                || (declaredNeo.empty() && declaredForge.empty())))
            || (!declaredNeo.empty() && !declaredForge.empty()
                && declaredNeo != declaredForge)) return {};
        const auto mc = identity.minecraftVersion.empty() ? declaredMc : identity.minecraftVersion;
        if (!cloudInitSafeToken(mc) || cloudInitJavaMajorForMinecraft(mc) == 0) return {};
        CloudProvisionRequest request;
        request.serverType = identity.serverType;
        request.minecraftVersion = mc;
        request.coreVersion = identity.coreVersion;
        std::string error;
        return validateForgeEnvironmentIdentity(request, winArgs, argsText, error) ? mc : std::string();
    }

    // 按 MC 版本挑选满足要求的 Java;失败时给出可行动的中文提示并返回空。
    std::string pickOrExplainJava(const std::string& mcVersion, const std::string& preferred,
                                  std::wstring& failMessage, const std::string& corePath = {})
    {
        const int need = ccgsl::CCGSLJavaDetector::minJavaMajorForCoreJar(mcVersion, corePath);
        int maxMajor = 0;
        const std::string java =
            ccgsl::CCGSLJavaDetector::pickJavaExeForMajor(need, preferred, maxMajor);
        if (java.empty()) {
            failMessage = L"此核心需要 Java " + std::to_wstring(need)
                        + L"；当前检测到最高仅 Java " + std::to_wstring(maxMajor)
                        + L"。\n请先到「Java 下载」页安装更高版本，再重新创建服务器。";
        }
        return java;
    }

    // #7 基岩版服务端包文件名识别:bedrock-server-1.26.45.1.zip /
    // bedrock_server-1.26.45.1.zip(创云镜像与官方均为该命名)→ 解析出版本号。
    bool parseBedrockZipName(const std::string& filePath, std::string& version)
    {
        const std::string base =
            ccgsl::toLower(filePath.substr(filePath.find_last_of("/\\") + 1));
        const std::string prefixA = "bedrock-server-";
        const std::string prefixB = "bedrock_server-";
        std::string rest;
        if (ccgsl::startsWith(base, prefixA)) {
            rest = base.substr(prefixA.size());
        } else if (ccgsl::startsWith(base, prefixB)) {
            rest = base.substr(prefixB.size());
        } else {
            return false;
        }
        if (!ccgsl::endsWith(rest, ".zip")) {
            return false;
        }
        version = rest.substr(0, rest.size() - 4);
        return !version.empty();
    }
    } // namespace

    void ConfigurePage::ShowGuideLevel(int level)
    {
        // 取证埋点:引导层级切换(含三个层级的 Visibility 与延迟入场回调)。
        ccgsl::ui::ProbeScope probeShowGuideLevel("ConfigurePage ShowGuideLevel(引导层级)");
        m_guideLevel = level;
        GuideGrid().Visibility(Visibility::Visible);
        SubpagePanel().Visibility(Visibility::Collapsed);
        GuideLevel1().Visibility(level == 1 ? Visibility::Visible : Visibility::Collapsed);
        GuideLevel2().Visibility(level == 2 ? Visibility::Visible : Visibility::Collapsed);
        GuideLevel3().Visibility(level == 3 ? Visibility::Visible : Visibility::Collapsed);
        if (level == 1) {
            GuideSubtitleText().Text(ccgsl::tr(L"选择要创建的服务器类型"));
        } else if (level == 2) {
            GuideSubtitleText().Text(ccgsl::tr(L"选择我的世界服务器的创建方式"));
        } else {
            GuideSubtitleText().Text(ccgsl::tr(L"选择整合包开服方式"));
        }
        // 层级切换平滑入场(淡入 + 左滑,延迟到下一 UI tick 等面板挂载)。
        // 延迟回调必须整体隔离:页面已被导航替换/元素已从可视树摘除时,
        // 取元素属性会抛 hresult_error,逃出 DispatcherQueue 回调边界即
        // 终结进程(r84 veh-last.log 实锤:0xE06D7363,返回地址
        // 0x22EEF7 = 本 lambda 内 GuideLevel2() 取元素之后,CCGSL+0x1C5AC
        // = winrt::throw_hresult)。
        const auto weak = get_weak();
        DispatcherQueue().TryEnqueue([weak, level]() {
            ccgsl::ui::ProbeScope probeEntrance("ConfigurePage ShowGuideLevel.entrance(延迟回调)");
            ccgsl::ui::runUiAction("ConfigurePage", "ShowGuideLevel.entrance", [weak, level]() {
                if (const auto strong = weak.get()) {
                    if (level == 1) {
                        ccgsl::ui::animatePageEntrance(strong->GuideLevel1());
                    } else if (level == 2) {
                        ccgsl::ui::animatePageEntrance(strong->GuideLevel2());
                    } else {
                        ccgsl::ui::animatePageEntrance(strong->GuideLevel3());
                    }
                }
            });
        });
        // 折叠时模板子元素未实例化,遍历替换够不到;显示后延迟重新应用一次。
        ccgsl::ui::reapplyLanguageLater(GuideGrid(), DispatcherQueue());
    }

    void ConfigurePage::ShowMode(const std::string& mode)
    {
        const bool leavingFolderImport = m_mode == "importfolder" && mode != m_mode;
        m_mode = mode;
        GuideGrid().Visibility(Visibility::Collapsed);
        SubpagePanel().Visibility(Visibility::Visible);
        SimpleGrid().Visibility((mode == "custom" || mode == "bedrock")
                                    ? Visibility::Collapsed : Visibility::Visible);
        AdvancedGrid().Visibility((mode == "advanced" || mode == "import" || mode == "importfolder")
                                      ? Visibility::Visible : Visibility::Collapsed);
        ImportGrid().Visibility(mode == "import" ? Visibility::Visible : Visibility::Collapsed);
        CustomGrid().Visibility(mode == "custom" ? Visibility::Visible : Visibility::Collapsed);
        ImportFolderGrid().Visibility(mode == "importfolder" ? Visibility::Visible : Visibility::Collapsed);
        BedrockGrid().Visibility(mode == "bedrock" ? Visibility::Visible : Visibility::Collapsed);
        // Memory unit: simple mode keeps a fixed "M" label; other modes use the M/G combo.
        MemoryUnitBox().Visibility(mode == "simple" ? Visibility::Collapsed : Visibility::Visible);
        SimpleMemUnitText().Visibility(mode == "simple" ? Visibility::Visible : Visibility::Collapsed);
        // 进入任意模式都把内存下限/步进按当前单位重算:简易模式单位固定为 M,
        // 其它模式用下拉框的值(它可能被上一个模式留在 G)。
        ApplyMemoryUnitLimits();
        // 导入文件夹不复制文件、不写入用户目录,EULA 勾选无意义(必须用户
        // 原文件夹内已有 eula.txt)。
        AcceptEulaBox().Visibility(mode == "importfolder" ? Visibility::Collapsed : Visibility::Visible);
        // Import mode selects the core from the extracted zip; hide the plain core picker.
        // 导入文件夹模式核心已自动识别,同样隐藏核心选择器。
        CorePickerGrid().Visibility((mode == "import" || mode == "importfolder")
                                        ? Visibility::Collapsed : Visibility::Visible);
        if (!m_javaLoaded && mode != "bedrock") {
            m_javaLoaded = true;
            RefreshJavaList();
        }
        if (leavingFolderImport) {
            ChooseJavaPath({});
        }
        if (mode == "simple") {
            ModeTitleText().Text(ccgsl::tr(L"简易配置"));
            CreateButton().Content(box_value(ccgsl::tr(L"创建服务器")));
            CreateButton().Visibility(Visibility::Visible);
        } else if (mode == "advanced") {
            ModeTitleText().Text(ccgsl::tr(L"高级配置"));
            CreateButton().Content(box_value(ccgsl::tr(L"创建服务器")));
            CreateButton().Visibility(Visibility::Visible);
        } else if (mode == "custom") {
            ModeTitleText().Text(ccgsl::tr(L"自定义命令(.bat)"));
            CreateButton().Visibility(Visibility::Collapsed);
        } else if (mode == "bedrock") {
            ModeTitleText().Text(ccgsl::tr(L"基岩版开服"));
            CreateButton().Visibility(Visibility::Collapsed);
            BedrockStatusText().Text(L"");
            // 镜像源选择回显(默认创云镜像)。
            {
                const std::string src =
                    ccgsl::CCGSLConfigManager::instance().value("Bedrock", "downloadSource", "coreyun");
                const int want = src == "official" ? 1 : 0;
                const int count = static_cast<int>(BedrockMirrorBox().Items().Size());
                if (want >= 0 && want < count && BedrockMirrorBox().SelectedIndex() != want) {
                    BedrockMirrorBox().SelectedIndex(want);
                }
            }
            // 首次进入拉版本列表(缓存优先);后续手动「刷新版本」。
            if (m_bedrockVersions.empty() && !m_bedrockCreating) {
                RefreshBedrockVersions();
            }
        } else if (mode == "importfolder") {
            ModeTitleText().Text(ccgsl::tr(L"导入服务端文件夹"));
            // 导入按钮已移到本子页最底部(ImportFolderGrid 末尾),共用按钮隐藏,
            // 避免按钮夹在字段中间;状态文本同步用底部那一份。
            CreateButton().Visibility(Visibility::Collapsed);
            StatusText().Text(L"");
            ImportFolderStatusText().Text(L"");
            if (!m_importFolderPath.empty()) {
                // 再次进入:重跑检测回显(检测结果可能已过期)。
                DetectImportFolder(m_importFolderPath);
            }
        } else {
            ModeTitleText().Text(ccgsl::tr(L"导入服务器"));
            CreateButton().Content(box_value(ccgsl::tr(L"导入服务器")));
            CreateButton().Visibility(Visibility::Visible);
        }
        // 向导 → 表单子页的平滑入场(延迟到下一 UI tick 等面板挂载)。
        // 同上:延迟回调内的元素访问必须隔离(导航/销毁竞态会抛)。
        const auto weak = get_weak();
        DispatcherQueue().TryEnqueue([weak]() {
            ccgsl::ui::ProbeScope probeEntrance("ConfigurePage ShowMode.entrance(延迟回调)");
            ccgsl::ui::runUiAction("ConfigurePage", "ShowMode.entrance", [weak]() {
                if (const auto strong = weak.get()) {
                    ccgsl::ui::animatePageEntrance(strong->SubpagePanel());
                }
            });
        });
        // 折叠时模板子元素未实例化,遍历替换够不到;显示后延迟重新应用一次。
        ccgsl::ui::reapplyLanguageLater(SubpagePanel(), DispatcherQueue());
    }

    void ConfigurePage::ApplyPickedCore(const std::string& path)
    {
        CCGSL_LOG_INFO("pickcore: enter " + path);
        m_corePath = path;
        m_coreForgeZip = false;
        m_coreQuiltZip = false;
        m_coreForgeZipNeo = false;
        m_coreZipDetectDone = false;
        m_coreForgeZipWinArgs.clear();
        m_extractDir.clear();
        ZipCoreBox().Items().Clear();
        ZipCoreBox().Visibility(Visibility::Collapsed);
        StatusText().Text(L"");
        CorePathBox().Text(hstring(ccgsl::utf8ToWide(path)));
        CCGSL_LOG_INFO("pickcore: text set");
        // #7 基岩版服务端包:路由到基岩版开服向导,直接使用本地 zip 免下载,
        // 不再误走整合包/Forge 识别流程(生产日志 pickcore: bedrock-server-*.zip)。
        std::string bedrockVer;
        if (parseBedrockZipName(path, bedrockVer)) {
            m_bedrockLocalZip = path;
            m_bedrockLocalVersion = bedrockVer;
            m_coreForgeZip = false;
            m_coreZipDetectDone = true;
            m_extractDir.clear();
            ShowMode("bedrock");
            BedrockStatusText().Text(
                hstring(ccgsl::trs(L"已选择本地基岩版服务端包(") + ccgsl::utf8ToWide(bedrockVer)
                        + ccgsl::trs(L")，创建时将直接解压使用，无需下载。")));
            CCGSL_LOG_INFO("pickcore: bedrock zip routed to bedrock guide: " + path);
            return;
        }
        const std::string lower = ccgsl::toLower(path);
        if (!ccgsl::endsWith(lower, ".zip")) {
            m_extractDir.clear();
            return;
        }
        // zip 双用途:先识别创云镜像 Forge 预装包(server.jar + libraries),
        // 不是预装包才按整合包解压并列出根目录 jar。
        StatusText().Text(ccgsl::tr(L"正在识别压缩包…"));
        const std::string corePath = path;
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, corePath]() {
            const ccgsl::ForgeZipInfo info = ccgsl::inspectForgePreinstalledZip(corePath);
            const auto quilt = ccgsl::inspectQuiltDistribution(corePath);
            ccgsl::AppBus::instance().dispatch([weak, corePath, info, quilt]() {
                if (const auto strong = weak.get()) {
                    auto* page = strong.get();
                    // Ignore a delayed result for a file that has since changed.
                    if (page->m_corePath != corePath) return;
                    page->m_coreZipDetectDone = true;
                    if (quilt.recognized) {
                        page->m_coreQuiltZip = true;
                        page->ZipCoreBox().Visibility(Visibility::Collapsed);
                        page->StatusText().Text(ccgsl::tr(
                            L"已选择 Quilt 核心，创建时会自动准备所需文件。"));
                    } else if (info.isForgePreinstalled) {
                        page->m_coreForgeZip = true;
                        page->m_coreForgeZipNeo = info.isNeoForge;
                        page->m_coreForgeZipWinArgs = info.winArgsEntry;
                        try {
                            page->ZipCoreBox().Visibility(Visibility::Collapsed);
                        } catch (...) {
                        }
                        page->StatusText().Text(hstring(
                            ccgsl::trs(L"已识别为 ") + ccgsl::utf8ToWide(info.isNeoForge ? "NeoForge" : "Forge")
                            + ccgsl::trs(L" 预装服务端包，创建时将自动解压安装（") + ccgsl::utf8ToWide(info.serverJarEntry)
                            + ccgsl::trs(L"）。")));
                        CCGSL_LOG_INFO("pickcore: forge preinstalled zip detected");
                    } else {
                        page->StartModpackExtract(corePath);
                    }
                }
            });
        });
    }

    void ConfigurePage::StartModpackExtract(const std::string& zipPath)
    {
        // Modpack zip: extract and offer the root jars.
        StatusText().Text(ccgsl::tr(L"正在解压整合包…"));
        const auto ts = std::chrono::system_clock::now().time_since_epoch().count();
        m_extractDir = "CCGSL/Downloads/_import_" + std::to_string(ts);
        const std::string extractDir = m_extractDir;
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, zipPath, extractDir]() {
            const auto result = ccgsl::extractZip(zipPath, extractDir);
            ccgsl::AppBus::instance().dispatch([weak, result, zipPath, extractDir]() {
                if (const auto strong = weak.get()) {
                    auto* page = strong.get();
                    if (page->m_corePath != zipPath || page->m_extractDir != extractDir) return;
                    if (!result.ok) {
                        page->StatusText().Text(hstring(ccgsl::trs(L"解压失败: ") + ccgsl::utf8ToWide(result.error)));
                        return;
                    }
                    page->StatusText().Text(hstring(ccgsl::trs(L"解压完成，找到 ") + std::to_wstring(result.jarFiles.size()) + ccgsl::trs(L" 个核心文件")));
                    page->ZipCoreBox().Items().Clear();
                    for (const auto& jar : result.jarFiles) {
                        page->ZipCoreBox().Items().Append(box_value(hstring(ccgsl::utf8ToWide(jar))));
                    }
                    if (page->ZipCoreBox().Items().Size() > 0) {
                        page->ZipCoreBox().SelectedIndex(0);
                    }
                    page->ZipCoreBox().Visibility(Visibility::Visible);
                }
            });
        });
    }

    void ConfigurePage::PickDownloadedButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // 已下载的核心以卡片展示(与下载页镜像源卡片同款样式:
        // Logo + 核心类型 + 游戏版本 + 构建版本),点击卡片即选中并进入
        // 下一步(核心路径填入表单)。
        const json entries = ccgsl::CCGSLDownloadEntries::instance().entriesList();
        ContentDialog dialog;
        dialog.Title(box_value(ccgsl::tr(L"选择已下载的核心")));
        dialog.CloseButtonText(ccgsl::tr(L"取消"));
        dialog.DefaultButton(ContentDialogButton::Close);
        dialog.XamlRoot(XamlRoot());

        ccgsl::ui::applyDialogTheme(dialog);
        ScrollViewer sv;
        sv.MaxHeight(420);
        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(480);

        if (!entries.is_array() || entries.empty()) {
            TextBlock tb;
            tb.Text(ccgsl::tr(L"还没有下载过核心，请先到「下载」页下载。"));
            tb.Opacity(0.7);
            tb.TextWrapping(TextWrapping::Wrap);
            panel.Children().Append(tb);
        } else {
            for (const auto& e : entries) {
                if (!e.is_object()) {
                    continue;
                }
                // 卡片内容(字段兜底解析 / 标题 / 描述 / 图标回退)走单一实现
                // (F-448/F-449/F-456,见 ui/Pages/CoreCardChrome.h)。
                const ccgsl::ui::DownloadedCoreInfo info = ccgsl::ui::downloadedCoreInfo(e);
                if (info.fileName.empty()) {
                    continue;
                }
                // 路径在 ui 层统一按 UTF-8 传递,绝不把窄串交给 std::filesystem
                // (它按 CP_ACP/GBK 解释,中文下载目录会乱码)。
                const std::string absDir =
                    ccgsl::wideToUtf8(ccgsl::trs(L"CCGSL/Downloads/")) + info.fileName;

                Border card;
                // 卡片外壳(单一来源):圆角 8、内边距 12,10、主题描边
                // (弹窗里的列表卡片与网格卡片不同款,数值逐站点给)。
                {
                    ccgsl::ui::CoreCardChrome chrome;
                    chrome.cornerRadius = 8;
                    chrome.padLeft = 12;
                    chrome.padTop = 10;
                    chrome.padRight = 12;
                    chrome.padBottom = 10;
                    chrome.bg = ccgsl::ui::CoreCardChrome::Bg::Default;
                    chrome.stroke = ccgsl::ui::CoreCardChrome::Stroke::Theme;
                    ccgsl::ui::applyCoreCardChrome(card, chrome);
                }

                Grid row;
                ColumnDefinition c0;
                c0.Width(GridLengthHelper::Auto());
                row.ColumnDefinitions().Append(c0);
                ColumnDefinition c1;
                c1.Width(GridLengthHelper::FromValueAndType(1, GridUnitType::Star));
                row.ColumnDefinitions().Append(c1);

                // Logo(核心类型内置图标;识别失败时显示首字母)。
                ccgsl::ui::CoreIconRequest iconReq;
                iconReq.logoKeys = { info.type };
                iconReq.type = info.type;
                iconReq.fileName = info.fileName;
                iconReq.size = 40;
                iconReq.placeholder = ccgsl::ui::CoreIconRequest::Placeholder::Letter;
                iconReq.placeholderFontSize = 20;
                iconReq.placeholderOpacity = 0.5;
                iconReq.verticalCenter = true;
                // 发起页存活判定:内置 logo 的解码是异步的,落地时这个弹窗所在的
                // ConfigurePage 可能已经被切走/销毁(见 CardUtils.h 的 DecodeAliveGate)。
                iconReq.alive = ccgsl::ui::pageAliveGate(get_weak());
                const ccgsl::ui::CoreIcon icon = ccgsl::ui::buildCoreIcon(iconReq);
                if (icon.imageShown) {
                    row.Children().Append(icon.img);
                } else {
                    row.Children().Append(icon.letter);
                }
                Grid::SetColumn(icon.img, 0);
                Grid::SetColumn(icon.letter, 0);

                StackPanel textCol;
                textCol.Spacing(2);
                textCol.Margin(ThicknessHelper::FromLengths(12, 0, 0, 0));
                TextBlock titleTb;
                titleTb.Text(hstring(ccgsl::utf8ToWide(
                    ccgsl::ui::downloadedCoreTitle(info))));
                titleTb.FontWeight(Microsoft::UI::Text::FontWeights::SemiBold());
                textCol.Children().Append(titleTb);
                TextBlock descTb;
                // 弹窗版描述追加原文件名(下载页卡片不追加)——
                // 由 downloadedCoreDesc 的 withFileName 决定。
                descTb.Text(hstring(ccgsl::ui::downloadedCoreDesc(info, true)));
                ccgsl::ui::applyCardDescText(descTb);
                textCol.Children().Append(descTb);
                row.Children().Append(textCol);
                Grid::SetColumn(textCol, 1);

                card.Child(row);
                ccgsl::ui::styleCardFlat(card);

                // 点击卡片 = 选中该核心并进入下一步(路径填入表单)。
                card.Tapped([this, dialog, fileName = info.fileName, absDir](auto&&, auto&&) {
                    std::error_code ec;
                    // UTF-8 → 宽 → absolute → 回 UTF-8:全链路不经过 ANSI 代码页。
                    const std::string path =
                        ccgsl::fsPathUtf8(std::filesystem::absolute(ccgsl::fsPath(absDir), ec));
                    if (!ccgsl::fileExists(path)) {
                        StatusText().Text(hstring(
                            ccgsl::trs(L"文件不存在: ") + ccgsl::utf8ToWide(fileName) + ccgsl::trs(L"，请重新下载")));
                        return;
                    }
                    dialog.Hide();
                    ApplyPickedCore(path);
                });
                panel.Children().Append(card);
            }
        }
        sv.Content(panel);
        dialog.Content(sv);
        ccgsl::ui::showDialogTotal(dialog);
    }

    void ConfigurePage::Create()
    {
        CreateInputSpec spec;
        if (!collectCreateInput(spec)) return;
        json input = buildInputJson(spec);
        const std::string validation = ccgsl::CCGSLServerManager::instance().validate(input);
        if (!validation.empty()) {
            StatusText().Text(hstring(ccgsl::utf8ToWide(validation)));
            return;
        }
        const auto weak = get_weak();
        ccgsl::ui::ensureServerDirChosen(XamlRoot(), [weak, input, spec](bool proceed) {
            if (!proceed) {
                if (const auto strong = weak.get()) {
                    strong->StatusText().Text(ccgsl::tr(L"已取消创建服务器。"));
                }
                return;
            }
            if (const auto strong = weak.get()) {
                strong->StatusText().Text(ccgsl::tr(L"正在创建服务器…"));
            }
            ccgsl::AppBus::instance().runWorker([weak, input, spec]() {
                if (const auto strong = weak.get()) {
                    strong->createServerWorker(weak, input, spec);
                }
            });
        });
    }

    // 当前生效的内存单位:简易模式固定 M,其它模式取下拉框。
    static std::string effectiveMemUnit(const std::string& mode, const std::string& comboUnit)
    {
        return mode == "simple" ? std::string("M") : comboUnit;
    }

    // 内存输入框的下限/步进必须跟着单位走。
    //
    // MinMemoryBox / MaxMemoryBox 在 XAML 里写死 Minimum="64" SmallChange="64"。
    // 64 是 M 的合理下限,但单位切到 G 之后下限仍然是 64 —— NumberBox 在提交
    // (回车/失焦)时会把值夹到 [Minimum, Maximum],于是"选了 G 再填 8"立刻变回 64,
    // 看起来像值自己弹回去了(实际存下去就是 64G)。
    void ConfigurePage::ApplyMemoryUnitLimits()
    {
        try {
            const std::string unit = effectiveMemUnit(m_mode, readComboContent(MemoryUnitBox(), L"M"));
            const bool g = (unit == "G");
            const double minValue = g ? 1.0 : 64.0;
            const double step = g ? 1.0 : 64.0;
            MinMemoryBox().Minimum(minValue);
            MinMemoryBox().SmallChange(step);
            MaxMemoryBox().Minimum(minValue);
            MaxMemoryBox().SmallChange(step);
            m_memUnitShown = unit;
        } catch (...) {
            // 单位/控件异常不应让页面初始化失败;保持 XAML 里的默认下限即可。
        }
    }

    void ConfigurePage::MemoryUnitBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        try {
            const std::string unit = effectiveMemUnit(m_mode, readComboContent(MemoryUnitBox(), L"M"));
            if (unit != m_memUnitShown) {
                // 单位切换时把已填数值换算过去,避免 8G 切成 M 之后变成 8M。
                //
                // 换算期间必须先把下限解锁(0),否则两个方向都会被 NumberBox 夹坏 ——
                // 它在赋 Value 的**那一刻**按当时的 Minimum 夹取:
                //   M→G: 下限还是 64,写进去的 1 被夹成 64("切到 G 回跳到 64");
                //   G→M: 若先把下限提到 64,当前值 1 立刻被夹成 64,再乘 1024 就成了 65536。
                // 顺序必须是:解锁下限 → 换算 → 由 ApplyMemoryUnitLimits() 落到目标单位的
                // 真实下限(它同时更新 m_memUnitShown)。
                MinMemoryBox().Minimum(0);
                MaxMemoryBox().Minimum(0);
                //
                // 只用整数运算(不引 <cmath>):本文件没有显式包含 <cmath>/<algorithm>,
                // 编译期是否拿得到 std::round/std::max 取决于其它头文件的间接包含,
                // 这里不去赌它。四舍五入到 1 位小数/整数各写一个极小助手。
                const auto roundTo = [](double v, bool oneDecimal) -> double {
                    const double scaled = oneDecimal ? v * 10.0 : v;
                    const double shifted = scaled >= 0 ? scaled + 0.5 : scaled - 0.5;
                    const long long r = static_cast<long long>(shifted);
                    return oneDecimal ? static_cast<double>(r) / 10.0 : static_cast<double>(r);
                };
                const auto atLeastOne = [](double v) -> double { return v < 1.0 ? 1.0 : v; };
                const double minV = MinMemoryBox().Value();
                const double maxV = MaxMemoryBox().Value();
                if (unit == "G") {
                    MinMemoryBox().Value(atLeastOne(roundTo(minV / 1024.0, true)));
                    MaxMemoryBox().Value(atLeastOne(roundTo(maxV / 1024.0, true)));
                } else {
                    MinMemoryBox().Value(atLeastOne(roundTo(minV * 1024.0, false)));
                    MaxMemoryBox().Value(atLeastOne(roundTo(maxV * 1024.0, false)));
                }
            }
        } catch (...) {
        }
        // 放在 try/catch 之外:即使换算中途抛异常,也必须把上下限落回正确单位,
        // 不能把解锁用的 Minimum(0) 留在界面上。
        ApplyMemoryUnitLimits();
    }

    // 从表单收集创建参数;校验失败时已设置状态文本并返回 false。
    bool ConfigurePage::collectCreateInput(CreateInputSpec& spec)
    {
        spec.name = winrt::to_string(NameBox().Text());
        spec.javaPath = JavaBox().SelectedIndex() >= 0
                            && static_cast<size_t>(JavaBox().SelectedIndex()) < m_javaPaths.size()
                            ? m_javaPaths[JavaBox().SelectedIndex()] : std::string();
        spec.minMemory = static_cast<int>(MinMemoryBox().Value());
        spec.maxMemory = static_cast<int>(MaxMemoryBox().Value());
        spec.unit = "M";
        if (m_mode != "simple") {
            spec.unit = readComboContent(MemoryUnitBox(), L"M");
        }
        spec.acceptEula = AcceptEulaBox().IsChecked().GetBoolean();
        spec.mode = m_mode;
        if (m_coreQuiltZip) {
            spec.quiltZip = true;
            spec.coreFileName = "server.jar";
            spec.corePath = m_corePath;
            spec.jvmArgs = readJvmArgs(JvmArgsBox());
            spec.outputDecoding = readComboContent(OutputEncodingBox(), L"utf-8");
            spec.inputEncoding = readComboContent(InputEncodingBox(), L"follow");
            return true;
        }
        // Forge 预装包(zip):核心即压缩包本身,解压与安装配置在工作线程完成。
        if (m_coreForgeZip) {
            spec.forgeZip = true;
            spec.forgeZipNeo = m_coreForgeZipNeo;
            spec.forgeZipWinArgs = m_coreForgeZipWinArgs;
            spec.coreFileName = "server.jar";
            spec.corePath = m_corePath;
            spec.jvmArgs = readJvmArgs(JvmArgsBox());
            spec.outputDecoding = readComboContent(OutputEncodingBox(), L"utf-8");
            spec.inputEncoding = readComboContent(InputEncodingBox(), L"follow");
            return true;
        }
        // Import mode: pick the jar from the extracted modpack.
        if (spec.mode == "import") {
            if (m_extractDir.empty()) {
                StatusText().Text(ccgsl::tr(L"请先选择整合包 zip 文件"));
                return false;
            }
            const auto jarItem = ZipCoreBox().SelectedItem();
            if (jarItem) {
                spec.coreFileName = winrt::to_string(winrt::unbox_value_or<hstring>(jarItem, L""));
                spec.corePath = m_extractDir + "/" + spec.coreFileName;
            } else {
                StatusText().Text(ccgsl::tr(L"整合包内未找到核心文件"));
                return false;
            }
        } else {
            if (m_corePath.empty()) {
                StatusText().Text(ccgsl::tr(L"请选择服务器核心文件"));
                return false;
            }
            // zip 核心:识别未完成或非 Forge 预装包时禁止按原样创建
            // (过去会把整合包 zip 直接当核心复制进服务器目录,必然无法启动)。
            if (ccgsl::endsWith(ccgsl::toLower(m_corePath), ".zip")) {
                if (!m_coreZipDetectDone) {
                    StatusText().Text(ccgsl::tr(L"正在识别核心压缩包，请稍候再试…"));
                    return false;
                }
                if (!m_coreForgeZip) {
                    StatusText().Text(ccgsl::tr(L"此文件是整合包。请返回并选择「整合包开服」中的「服务端压缩包开服」。"));
                    return false;
                }
            }
            spec.coreFileName = ccgsl::fsFileNameUtf8(ccgsl::fsPath(m_corePath));
            spec.corePath = m_corePath;
        }
        spec.jvmArgs = readJvmArgs(JvmArgsBox());
        spec.outputDecoding = readComboContent(OutputEncodingBox(), L"ansi");
        spec.inputEncoding = readComboContent(InputEncodingBox(), L"follow");
        return true;
    }

    // 组装创建服务器输入(导入模式带上解压目录与核心文件名)。
    nlohmann::json ConfigurePage::buildInputJson(const CreateInputSpec& spec)
    {
        json j = ccgsl::buildServerInputJson(
            spec.name, spec.javaPath, spec.minMemory, spec.maxMemory, spec.unit,
            spec.jvmArgs, spec.outputDecoding, spec.inputEncoding, "Grass.png",
            "", spec.coreFileName, json::object());
        j["_from_zip_dir"] = spec.mode == "import" ? m_extractDir : "";
        return j;
    }

    // 创建工作线程体:安装器检测、创建与 Forge 后置安装。
    void ConfigurePage::createServerWorker(const winrt::weak_ref<ConfigurePage>& weak,
                                           const nlohmann::json& input, const CreateInputSpec& spec)
    {
        json effectiveInput = input;
        std::string effectiveCorePath = spec.corePath;
        const std::string serverName = ccgsl::jget(effectiveInput, "name", std::string());

        if (spec.quiltZip) {
            const auto prepared = ccgsl::prepareQuiltDistribution(spec.corePath,
                [weak](const std::string& message) {
                    ccgsl::AppBus::instance().dispatch([weak, message]() {
                        if (const auto strong = weak.get())
                            strong->StatusText().Text(hstring(ccgsl::utf8ToWide(message)));
                    });
                });
            if (!prepared.ok) {
                ccgsl::AppBus::instance().dispatch([weak, error = prepared.error]() {
                    if (const auto strong = weak.get())
                        strong->StatusText().Text(hstring(ccgsl::utf8ToWide(error)));
                });
                return;
            }
            int maximum = 0;
            const auto java = ccgsl::CCGSLJavaDetector::pickJavaExeForMajor(
                prepared.requiredJavaMajor, spec.javaPath, maximum);
            if (java.empty()) {
                ccgsl::AppBus::instance().dispatch([weak, major = prepared.requiredJavaMajor]() {
                    if (const auto strong = weak.get())
                        strong->StatusText().Text(hstring(ccgsl::trs(L"请先安装 Java ")
                            + std::to_wstring(major) + ccgsl::trs(L"，再创建服务器。")));
                });
                return;
            }
            effectiveInput["_from_zip_dir"] = prepared.directory;
            effectiveInput["core_file_name"] = "server.jar";
            effectiveInput["server_type"] = "quilt";
            effectiveInput["java_path"] = java;
            effectiveInput["extra_data"] = prepared.serverExtraData;
            effectiveCorePath = prepared.directory + "/server.jar";
        }

        // 创云镜像 Forge/NeoForge 预装包(zip 内含 server.jar + libraries):
        // 解压到临时目录,创建时整体拷入服务器目录,并写 forge 启动配置
        // (@libraries/.../win_args.txt + server.jar + server_type)。
        if (spec.forgeZip) {
            const auto argsText = ccgsl::readZipEntryBounded(
                spec.corePath, spec.forgeZipWinArgs, 128 * 1024);
            const auto mc = mcVersionFromWinArgs(spec.forgeZipWinArgs, argsText, spec.forgeZipNeo);
            if (mc.empty()) {
                ccgsl::AppBus::instance().dispatch([weak]() {
                    if (const auto strong = weak.get()) {
                        strong->StatusText().Text(ccgsl::tr(
                            L"该预装包的版本信息不完整或不一致，请选择对应安装器，或手动导入已配置的服务器。"));
                    }
                });
                return;
            }
            const auto ts = std::chrono::system_clock::now().time_since_epoch().count();
            const std::string extractDir = "CCGSL/Downloads/_forge_" + std::to_string(ts);
            const ccgsl::ZipExtractResult zr = ccgsl::extractZip(spec.corePath, extractDir);
            if (!zr.ok) {
                ccgsl::AppBus::instance().dispatch([weak, zr]() {
                    if (const auto strong = weak.get()) {
                        strong->StatusText().Text(
                            hstring(ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"解压 Forge 预装包失败: ")) + zr.error)));
                    }
                });
                return;
            }
            effectiveInput["_from_zip_dir"] = extractDir;
            effectiveInput["core_file_name"] = "server.jar";
            effectiveInput["server_type"] = spec.forgeZipNeo ? "neoforge" : "forge";
            effectiveInput["icon"] = "Anvil.png";
            json jvm = effectiveInput.is_object() && effectiveInput.contains("jvm_arg")
                           && effectiveInput["jvm_arg"].is_array()
                           ? effectiveInput["jvm_arg"] : json::array();
            jvm.push_back("@" + spec.forgeZipWinArgs);
            effectiveInput["jvm_arg"] = jvm;
            effectiveCorePath = extractDir + "/server.jar";
            // 按 MC 版本挑选满足要求的 Java(新版 MC 服务端需要 Java 25)。
            {
                std::wstring failMsg;
                const std::string java = pickOrExplainJava(mc, spec.javaPath, failMsg, effectiveCorePath);
                if (java.empty()) {
                    const std::wstring msg = failMsg;
                    ccgsl::AppBus::instance().dispatch([weak, msg]() {
                        if (const auto strong = weak.get()) {
                            ContentDialog dlg;
                            dlg.Title(box_value(ccgsl::tr(L"无法创建服务器")));
                            dlg.Content(box_value(hstring(msg)));
                            dlg.CloseButtonText(ccgsl::tr(L"知道了"));
                            dlg.XamlRoot(strong->XamlRoot());
                            ccgsl::ui::applyDialogTheme(dlg);
                            ccgsl::ui::showDialogTotal(dlg);
                        } else {
                            ccgsl::AppBus::instance().showGlobalDialog(ccgsl::trs(L"无法创建服务器"), msg);
                        }
                    });
                    return;
                }
                effectiveInput["java_path"] = java;
                CCGSL_LOG_INFO("forge zip java: " + java);
            }
            CCGSL_LOG_INFO("forge zip install: extractDir=" + extractDir
                           + " winArgs=" + spec.forgeZipWinArgs);
        }

        // 核心类型识别:创建时写入 server_type(插件/模组页的加载器识别与
        // 启动分支都依赖它);文件名优先,其次 jar 内部元数据。
        {
            const std::string curType = ccgsl::jget(effectiveInput, "server_type", std::string());
            if (curType.empty() && !effectiveCorePath.empty()) {
                std::string detected = ccgsl::detectCoreType(effectiveCorePath);
                if (detected.empty()) {
                    detected = ccgsl::detectCoreTypeByName(spec.coreFileName);
                }
                if (!detected.empty()) {
                    effectiveInput["server_type"] = detected;
                    CCGSL_LOG_INFO("核心类型识别: " + detected);
                }
            }
        }

        // Forge/NeoForge 安装器 jar:创建前解析 MC 版本并挑选满足要求的
        // Java(旧 Java 会让安装器/服务端抛 UnsupportedClassVersionError)。
        json forgeInfoPre = ccgsl::CCGSLForgeInstaller::instance().inspectInstaller(spec.corePath);
        std::string forgeJava; // 解析出的安装器 Java(空 = 非 Forge 安装器)
        {
            const bool isForgePre = forgeInfoPre.is_object()
                && (ccgsl::jget(forgeInfoPre, "isForge", false)
                    || ccgsl::jget(forgeInfoPre, "isNeoForge", false));
            if (isForgePre) {
                const std::string mc = ccgsl::jget(forgeInfoPre, "mcVersion", std::string());
                std::wstring failMsg;
                const std::string java = pickOrExplainJava(mc, spec.javaPath, failMsg, spec.corePath);
                if (java.empty()) {
                    const std::wstring msg = failMsg;
                    ccgsl::AppBus::instance().dispatch([weak, msg]() {
                        if (const auto strong = weak.get()) {
                            ContentDialog dlg;
                            dlg.Title(box_value(ccgsl::tr(L"无法创建服务器")));
                            dlg.Content(box_value(hstring(msg)));
                            dlg.CloseButtonText(ccgsl::tr(L"知道了"));
                            dlg.XamlRoot(strong->XamlRoot());
                            ccgsl::ui::applyDialogTheme(dlg);
                            ccgsl::ui::showDialogTotal(dlg);
                        } else {
                            ccgsl::AppBus::instance().showGlobalDialog(ccgsl::trs(L"无法创建服务器"), msg);
                        }
                    });
                    return;
                }
                forgeJava = java;
                effectiveInput["java_path"] = java;
                CCGSL_LOG_INFO("forge installer java: " + java);
            }
        }

        // installer jar → run the official installer in the server dir.
        // A live progress dialog mirrors the Forge flow (download phase
        // takes ~1-2 minutes; without it the create just looks stuck).
        if (ccgsl::isPossibleFabricInstaller(spec.corePath)) {
            if (!runFabricInstall(weak, effectiveInput, spec.corePath, spec.javaPath, serverName)) {
                return;
            }
            effectiveCorePath.clear(); // jar already in the server dir
        }

        // A direct proxy/server JAR can require a newer Java than a guessed
        // Minecraft version. Keep the user's selection when compatible.
        if (forgeJava.empty() && !spec.forgeZip && !spec.quiltZip
            && ccgsl::endsWith(ccgsl::toLower(effectiveCorePath), ".jar")) {
            std::wstring failMsg;
            const auto java = pickOrExplainJava(ccgsl::parseCoreMcVersion(spec.coreFileName),
                ccgsl::jget(effectiveInput, "java_path", std::string()), failMsg, effectiveCorePath);
            if (java.empty()) {
                ccgsl::AppBus::instance().dispatch([weak, failMsg]() {
                    if (const auto strong = weak.get())
                        strong->StatusText().Text(hstring(failMsg));
                });
                return;
            }
            effectiveInput["java_path"] = java;
        }

        const std::string err = ccgsl::CCGSLServerManager::instance().createServer(
            effectiveInput, effectiveCorePath, spec.acceptEula);

        // Forge/NeoForge installer jar → run after create (all modes: an
        // imported Forge installer auto-installs and rewrites the launch command).
        if (err.empty() && !forgeJava.empty()) {
            runForgeInstall(weak, serverName, spec.coreFileName, forgeJava);
            return; // the finished callback handles status + navigation
        }

        ccgsl::AppBus::instance().dispatch([weak, err, spec]() {
            if (const auto strong = weak.get()) {
                auto* page = strong.get();
                if (!err.empty()) {
                    page->StatusText().Text(hstring(ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"创建失败: ")) + err)));
                    return;
                }
                page->StatusText().Text(ccgsl::tr(L"服务器创建成功！"));
                ccgsl::AppBus::instance().requestNav("manager");
            }
        });
    }

    // Fabric 安装器 jar:自动安装 + 实时进度弹窗。返回 false 表示安装失败。
    bool ConfigurePage::runFabricInstall(const winrt::weak_ref<ConfigurePage>& weak,
                                         nlohmann::json& effectiveInput,
                                         const std::string& corePath, const std::string& javaPath,
                                         const std::string& serverName)
    {
        // 按安装器 install.properties 里的 MC 版本挑选满足要求的 Java:
        // 旧 Java 启动新版服务端会抛 UnsupportedClassVersionError
        // (bundler class file version 69.0 需要 Java 25)。
        std::string usedJava = javaPath;
        ccgsl::FabricInstallerInfo capturedFabric;
        {
            ccgsl::FabricInstallerInfo finfo;
            if (ccgsl::inspectFabricInstaller(corePath, finfo)) {
                capturedFabric = finfo;
                std::wstring failMsg;
                const std::string java = pickOrExplainJava(finfo.mcVersion, javaPath, failMsg, corePath);
                if (java.empty()) {
                    const std::wstring msg = failMsg;
                    ccgsl::AppBus::instance().dispatch([weak, msg]() {
                        if (const auto strong = weak.get()) {
                            ContentDialog dlg;
                            dlg.Title(box_value(ccgsl::tr(L"Fabric 无法安装")));
                            dlg.Content(box_value(hstring(msg)));
                            dlg.CloseButtonText(ccgsl::tr(L"知道了"));
                            dlg.XamlRoot(strong->XamlRoot());
                            ccgsl::ui::applyDialogTheme(dlg);
                            ccgsl::ui::showDialogTotal(dlg);
                        } else {
                            ccgsl::AppBus::instance().showGlobalDialog(ccgsl::trs(L"Fabric 无法安装"), msg);
                        }
                    });
                    return false;
                }
                if (java != javaPath) {
                    usedJava = java;
                    // 写入服务器配置,后续启动使用同一 Java。
                    effectiveInput["java_path"] = java;
                    CCGSL_LOG_INFO("fabric java: 自动改用 " + java + "(MC " + finfo.mcVersion + ")");
                }
            }
        }
        // 后台任务注册:管理框右侧红点实时显示安装任务数。
        const std::string taskId =
            ccgsl::AppBus::instance().beginTask("fabric",
                ccgsl::wideToUtf8(ccgsl::trs(L"Fabric 自动安装 - ")) + serverName, serverName);
        auto fdlg = std::make_shared<ForgeInstallDlgState>();
        showInstallDialog(weak, fdlg, ccgsl::tr(L"Fabric 自动安装"),
                          hstring(ccgsl::trs(L"正在为「") + ccgsl::utf8ToWide(serverName)
                                  + ccgsl::trs(L"」自动安装 Fabric，将下载服务端与依赖库…")),
                          true);
        std::string ferr;
        const std::string jar = ccgsl::installFabricServer(
            corePath, ccgsl::serverRootDir() + "/" + serverName, usedJava, makeDlgLogSink(fdlg), ferr);
        ccgsl::AppBus::instance().dispatch([weak, fdlg, ferr, jar, taskId]() {
            ccgsl::AppBus::instance().endTask(taskId);
            if (fdlg && fdlg->open && fdlg->dialog) {
                fdlg->dialog.Hide();
            }
            if (jar.empty()) {
                if (const auto strong = weak.get()) {
                    strong.get()->StatusText().Text(
                        hstring(ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"Fabric 安装失败: ")) + ferr)));
                }
            }
        });
        if (jar.empty()) {
            return false;
        }
        effectiveInput["core_file_name"] = jar;
        effectiveInput["server_type"] = "fabric";
        effectiveInput["icon"] = "Grass.png";
        if (!effectiveInput.contains("extra_data")) effectiveInput["extra_data"] = json::object();
        if (effectiveInput["extra_data"].is_object()) {
            if (!capturedFabric.mcVersion.empty())
                effectiveInput["extra_data"]["mc_version"] = capturedFabric.mcVersion;
            if (!capturedFabric.loaderVersion.empty())
                effectiveInput["extra_data"]["loader_version"] = capturedFabric.loaderVersion;
        }
        return true;
    }

    // Forge/NeoForge 安装器 jar:注册回调 + 实时进度弹窗,完成后的状态
    // 与导航由 applyForgeFinish 处理。
    void ConfigurePage::runForgeInstall(const winrt::weak_ref<ConfigurePage>& weak,
                                        const std::string& serverName,
                                        const std::string& coreFileName, const std::string& javaPath)
    {
        // 后台任务注册:管理框右侧红点实时显示安装任务数。
        const std::string taskId =
            ccgsl::AppBus::instance().beginTask("forge",
                ccgsl::wideToUtf8(ccgsl::trs(L"Forge 自动安装 - ")) + serverName, serverName);
        auto dlg = std::make_shared<ForgeInstallDlgState>();
        showInstallDialog(weak, dlg, ccgsl::tr(L"Forge 自动安装"),
                          hstring(ccgsl::trs(L"正在为「") + ccgsl::utf8ToWide(serverName)
                                  + ccgsl::trs(L"」自动安装 Forge，将下载依赖库并生成启动脚本…")),
                          false);
        auto& inst = ccgsl::CCGSLForgeInstaller::instance();
        inst.setLogOutputCallback(makeDlgLogSink(dlg));
        inst.setDownloadInfoCallback(makeDlgProgressSink(dlg));
        inst.setFinishedCallback(
            [weak, serverName, dlg, taskId](bool ok, const std::string& msg, const json& result) {
                ccgsl::AppBus::instance().endTask(taskId);
                // 该回调在安装器工作线程触发。工作全在 applyForgeFinish
                // (纯文件 I/O + 极简 UI 分发)中完成;跨线程 COM 异常由
                // applyForgeFinishSeh 的 SEH 兜底。
                applyForgeFinishSeh(ForgeFinishArgs{ weak, serverName, dlg, ok, msg, result });
            });
        inst.install(ccgsl::serverRootDir() + "/" + serverName + "/" + coreFileName,
                     ccgsl::serverRootDir() + "/" + serverName, javaPath);
    }

}
