#include "pch.h"
#include "ServerSettingsPage.xaml.h"
#include <utility>
#if __has_include("ServerSettingsPage.g.cpp")
#include "ServerSettingsPage.g.cpp"
#endif

#include "core/CCGSLAssetRepo.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLRconClient.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerManagerUtils.h"
#include "core/CCGSLServerProcess.h"
#include "core/CCGSLSteamEgg.h"
#include "core/CCGSLSteamService.h"
#include "ui/AppBus.h"
#include "ui/I18nApply.h"
#include "ui/CardUtils.h"

#include <winrt/Windows.UI.h>

#include <algorithm>
#include <filesystem>
#include <sstream>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "ServerOverviewPageDetail.h"

    ServerSettingsPage::ServerSettingsPage()
        : ServerSettingsPage(ccgsl::ui::makeServerDetailContext(
              ccgsl::AppBus::instance().currentServerName()))
    {
    }

    ServerSettingsPage::ServerSettingsPage(ccgsl::ui::ServerDetailContextPtr owner)
        : m_owner(std::move(owner))
    {
        InitializeComponent();
        if (!m_owner || !m_owner->snapshot().current()) {
            IsEnabled(false);
            return;
        }
        // 占位符不走遍历替换,按语言设置。
        JvmArgsBox().PlaceholderText(ccgsl::tr(L"每行一个参数"));
        CorePathBox().PlaceholderText(ccgsl::tr(L"选择新的核心文件"));
        StopCommandBox().PlaceholderText(ccgsl::tr(L"留空时使用默认命令 stop"));
        LoadConfig();
        RefreshJavaList();
    }

    // 内存输入框的下限/步进必须跟着单位走。
    //
    // MinMemoryBox / MaxMemoryBox 在 XAML 里写死 Minimum="64" SmallChange="64"。
    // 64 是 M 的合理下限,但单位切到 G 后下限仍是 64 —— NumberBox 提交(回车/失焦)时
    // 会把值夹到 [Minimum, Maximum],于是"选了 G 再填 8"立刻变回 64。
    // 读取"单位"下拉的当前值。
    // 这里不用 ConfigurePageDetail.h 的 readComboContent:那个头是 ConfigurePage 的
    // Detail 实现头,包含进来会把 ConfigurePage 的实现一起拉进本 TU。
    std::string ServerSettingsPage::currentMemUnit()
    {
        const auto item = MemoryUnitBox().SelectedItem().try_as<ComboBoxItem>();
        return item
                   ? winrt::to_string(winrt::unbox_value_or<hstring>(item.Content(), L"M"))
                   : std::string("M");
    }

    void ServerSettingsPage::ApplyMemoryUnitLimits()
    {
        try {
            const std::string unit = currentMemUnit();
            const bool g = (unit == "G");
            const double minValue = g ? ccgsl::kMemoryUnitGStepGb : ccgsl::kMemoryUnitMStepMb;
            const double step = g ? ccgsl::kMemoryUnitGStepGb : ccgsl::kMemoryUnitMStepMb;
            MinMemoryBox().Minimum(minValue);
            MinMemoryBox().SmallChange(step);
            MaxMemoryBox().Minimum(minValue);
            MaxMemoryBox().SmallChange(step);
            m_memUnitShown = unit;
        } catch (...) {
            // 控件异常不应让设置页加载失败;保持 XAML 默认下限即可。
        }
    }

    void ServerSettingsPage::MemoryUnitBox_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        // LoadConfig 程序化设置 SelectedIndex 也会触发本事件,那不是用户切换单位:
        // 此时既不能换算数值,也不要覆盖 m_memUnitShown。
        if (m_loadingConfig) {
            return;
        }
        try {
            const std::string unit = currentMemUnit();
            if (unit != m_memUnitShown) {
                // 换算期间先解锁下限(0):NumberBox 在赋 Value 的那一刻按当时的
                // Minimum 夹取,M→G 时会把 1 夹成 M 的 64;G→M 时若先把下限提到 64,
                // 当前值 1 会被夹成 64 再乘 1024 变成 65536。两个方向都要防。
                // 换算完由 ApplyMemoryUnitLimits() 落到目标单位的真实下限。
                MinMemoryBox().Minimum(0);
                MaxMemoryBox().Minimum(0);
                // 只做整数运算(本文件没有显式包含 <cmath>/<algorithm>,不赌间接包含)。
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
        // try/catch 之外:换算抛异常也要把上下限落回正确单位,不能留下 Minimum(0)。
        ApplyMemoryUnitLimits();
    }

    void ServerSettingsPage::LoadConfig()
    {
        // 回填期间抑制单位换算(SelectedIndex 的程序化赋值同样会触发 SelectionChanged)。
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const json cfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!cfg.is_object()) return;
        m_loadingConfig = true;
        NameBox().Text(H(ccgsl::jget(cfg, "name", std::string())));
        const std::string javaPath = ccgsl::jget(cfg, "java_path", std::string());
        for (size_t i = 0; i < m_javaPaths.size(); ++i) {
            if (m_javaPaths[i] == javaPath) {
                JavaBox().SelectedIndex(static_cast<int32_t>(i));
                break;
            }
        }
        // 顺序要紧:先把单位定下来并据此设好下限,再填内存值。
        // 反过来的话,G 单位的记录(例如 8)会先被 XAML 里默认的 M 下限 64 夹一次,
        // 页面刚打开就会显示成 64。
        const ccgsl::MemorySpec mem = ccgsl::memorySpecFromJson(cfg);
        MemoryUnitBox().SelectedIndex(mem.unit == "G" ? 1 : 0);
        ApplyMemoryUnitLimits();
        MinMemoryBox().Value(mem.minMb);
        MaxMemoryBox().Value(mem.maxMb);
        std::wstring jvmText;
        if (cfg.is_object() && cfg.contains("jvm_arg") && cfg["jvm_arg"].is_array()) {
            for (const auto& arg : cfg["jvm_arg"]) {
                if (arg.is_string()) {
                    jvmText += ccgsl::utf8ToWide(arg.get<std::string>()) + L"\n";
                }
            }
        }
        JvmArgsBox().Text(hstring(jvmText));
        const std::string output = ccgsl::jget(cfg, "output_decoding", std::string("ansi"));
        for (int i = 0; i < 3; ++i) {
            if (const auto item = OutputEncodingBox().Items().GetAt(i).try_as<ComboBoxItem>()) {
                if (winrt::to_string(winrt::unbox_value_or<hstring>(item.Content(), L"")) == output) {
                    OutputEncodingBox().SelectedIndex(i);
                    break;
                }
            }
        }
        const std::string input = ccgsl::jget(cfg, "input_encoding", std::string("follow"));
        for (int i = 0; i < 4; ++i) {
            if (const auto item = InputEncodingBox().Items().GetAt(i).try_as<ComboBoxItem>()) {
                if (winrt::to_string(winrt::unbox_value_or<hstring>(item.Content(), L"")) == input) {
                    InputEncodingBox().SelectedIndex(i);
                    break;
                }
            }
        }
        CorePathBox().Text(H(ccgsl::jget(cfg, "core_file_name", std::string())));
        // 「关闭命令」回显:配置值原样显示,未配置则留空(占位符提示默认 stop)。
        {
            const json extra = ccgsl::jget(cfg, "extra_data", json::object());
            StopCommandBox().Text(
                H(ccgsl::jget(extra, "stop_command", std::string())));
        }
        UpdateSteamVisibility();
        BuildEggConfigPanel();
        // 回填结束:解除抑制(下限已在设置内存值之前按单位设好)。
        m_loadingConfig = false;
    }

    void ServerSettingsPage::UpdateSteamVisibility()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const json cfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!cfg.is_object()) return;
        const std::string type = ccgsl::jget(cfg, "server_type", std::string());
        const bool steam = type == "steam";
        // Steam/基岩版与 Java/内存/JVM/核心无关,隐藏这些设置项
        // (基岩版显示 Java 专属配置会误导用户)。
        const bool nonJava = steam || type == "bedrock" || type == "custom";
        JavaSettingsGroup().Visibility(nonJava ? Visibility::Collapsed : Visibility::Visible);
    }

    void ServerSettingsPage::BuildEggConfigPanel()
    {
        // Steam servers: show the egg's current configuration (Pterodactyl
        // style) — every viewable variable with its current value, editable.
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const json cfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!cfg.is_object()) return;
        const bool steam = ccgsl::jget(cfg, "server_type", std::string()) == "steam";
        m_eggVarEnv.clear();
        m_eggVarEditors.clear();
        m_eggGame = json::object();
        const auto card = EggConfigCard();
        const auto panel = EggVarsPanel();
        if (!card || !panel) {
            return;
        }
        if (!steam) {
            card.Visibility(Visibility::Collapsed);
            return;
        }
        card.Visibility(Visibility::Visible);
        ccgsl::ui::reapplyLanguageLater(card, DispatcherQueue());
        panel.Children().Clear();
        const json extra = ccgsl::jget(cfg, "extra_data", json::object());
        const std::string eggFile = ccgsl::jget(extra, "egg_file", std::string());
        const json varValues = ccgsl::jget(extra, "var_values", json::object());
        json game = json::object();
        if (!eggFile.empty()) {
            // 资源仓库(Gitee)内存缓存。
            const std::string content = ccgsl::CCGSLAssetRepo::instance().eggText(eggFile);
            if (!content.empty()) {
                try {
                    game = json::parse(content);
                    if (!game.is_object()) {
                        game = json::object();
                    }
                } catch (...) {
                    game = json::object();
                }
            }
            // Fall back to the builtin/egg registry lookup by appid.
            if (game.empty()) {
                const json all = ccgsl::CCGSLSteamService::instance().games();
                if (all.is_array()) {
                    for (const auto& g : all) {
                        if (g.is_object()
                            && ccgsl::jget(g, "egg_file", std::string()) == eggFile) {
                            game = g;
                            break;
                        }
                    }
                }
            }
        }
        m_eggGame = game;
        const json variables = ccgsl::jget(game, "variables", json::array());
        const auto nameTb = EggNameText();
        if (nameTb) {
            const std::string eggName = ccgsl::jget(game, "name_cn", std::string()).empty()
                ? ccgsl::jget(game, "name_en", ccgsl::jget(game, "name", std::string()))
                : ccgsl::jget(game, "name_cn", std::string());
            nameTb.Text(H(eggFile.empty()
                              ? ccgsl::wideToUtf8(ccgsl::trs(L"未记录 Egg 文件"))
                              : eggFile + (eggName.empty() ? "" : " — " + eggName)));
        }
        if (variables.is_array()) {
            for (const auto& v : variables) {
                if (!v.is_object()) {
                    continue;
                }
                const std::string env = ccgsl::jget(v, "env_variable", std::string());
                if (env.empty()) {
                    continue;
                }
                bool viewable = true;
                if (v.contains("user_viewable") && v["user_viewable"].is_boolean()) {
                    viewable = v["user_viewable"].get<bool>();
                }
                if (!viewable) {
                    continue;
                }
                panel.Children().Append(makeEggVarRow(v, env, varValues));
            }
        } else {
            TextBlock tb;
            tb.Text(ccgsl::tr(L"该 Egg 没有可配置的变量。"));
            tb.Opacity(0.7);
            panel.Children().Append(tb);
        }
    }

    StackPanel ServerSettingsPage::makeEggVarRow(const json& v, const std::string& env,
                                                 const json& varValues)
    {
        return ccgsl::ui::makeEggVarRow(v, env, varValues, m_eggVarEditors, m_eggVarEnv);
    }

    void ServerSettingsPage::RefreshJavaList()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, snapshot]() {
            try {
                const json javas = ccgsl::CCGSLJavaDetector::detect();
                const std::string text = javas.dump();
                ccgsl::AppBus::instance().dispatch([weak, text, snapshot]() {
                    if (const auto strong = weak.get(); strong && snapshot.current()) {
                        strong.get()->ApplyJavaResults(text);
                    }
                });
            } catch (...) {
            }
        });
    }

    void ServerSettingsPage::ApplyJavaResults(const std::string& jsonText)
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const auto cfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!cfg.is_object()) return;
        try {
            const json javas = json::parse(jsonText);
            if (!javas.is_array()) return;
            JavaBox().Items().Clear();
            m_javaPaths.clear();
            for (const auto& j : javas) {
                if (j.is_object()) {
                    const std::string path = j.value("path", "");
                    const std::string version = j.value("version", "");
                    const std::wstring label =
                        ccgsl::utf8ToWide(ccgsl::javaDisplayLabel(path, version));
                    JavaBox().Items().Append(box_value(hstring(label)));
                    m_javaPaths.push_back(path);
                }
            }
            const auto current = ccgsl::jget(cfg, "java_path", std::string());
            int match = -1;
            for (size_t i = 0; i < m_javaPaths.size(); ++i) {
                if (m_javaPaths[i] == current) {
                    match = static_cast<int>(i);
                    break;
                }
            }
            if (match >= 0) {
                JavaBox().SelectedIndex(match);
            } else if (JavaBox().Items().Size() > 0) {
                JavaBox().SelectedIndex(0);
            }
        } catch (...) {
        }
    }

    void ServerSettingsPage::Save()
    {
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        const std::string name = snapshot.name;
        const json oldCfg = ccgsl::ui::serverDetailConfig(snapshot);
        if (!oldCfg.is_object()) return;
        const std::string oldCore = ccgsl::jget(oldCfg, "core_file_name", std::string());

        const std::string newName = winrt::to_string(NameBox().Text());
        if (newName != name && ccgsl::CCGSLServerProcess::instance().isRunning(name)) {
            StatusText().Text(L"请先停止服务器，再修改名称。");
            return;
        }
        const std::string javaPath = JavaBox().SelectedIndex() >= 0
                                         && static_cast<size_t>(JavaBox().SelectedIndex()) < m_javaPaths.size()
                                         ? m_javaPaths[JavaBox().SelectedIndex()] : std::string();
        const int minMemory = static_cast<int>(MinMemoryBox().Value());
        const int maxMemory = static_cast<int>(MaxMemoryBox().Value());
        // 单位必须与 ApplyMemoryUnitLimits 用同一份读取逻辑(这里曾内联复制一遍,
        // 两处一旦分叉就是"下限跟着 A 走、保存按 B 存")。
        const std::string unit = currentMemUnit();

        std::vector<std::string> jvmArgs;
        {
            std::wistringstream iss(JvmArgsBox().Text().c_str());
            std::wstring line;
            while (std::getline(iss, line)) {
                const std::string trimmed = ccgsl::trim(ccgsl::wideToUtf8(line));
                if (!trimmed.empty()) {
                    jvmArgs.push_back(trimmed);
                }
            }
        }

        const auto outItem = OutputEncodingBox().SelectedItem().try_as<ComboBoxItem>();
        const std::string output = outItem
            ? winrt::to_string(winrt::unbox_value_or<hstring>(outItem.Content(), L"ansi"))
            : "ansi";
        const auto inItem = InputEncodingBox().SelectedItem().try_as<ComboBoxItem>();
        const std::string inputEncoding = inItem
            ? winrt::to_string(winrt::unbox_value_or<hstring>(inItem.Content(), L"follow"))
            : "follow";

        std::string newCore = winrt::to_string(CorePathBox().Text());
        const bool deleteOldCore = DeleteOldCoreBox().IsChecked().GetBoolean();
        std::string newCorePath;
        if (!m_newCorePath.empty() && newCore != oldCore) {
            newCorePath = m_newCorePath;
        }

        json extra = oldCfg.is_object() && oldCfg.contains("extra_data")
                         && oldCfg["extra_data"].is_object()
                         ? oldCfg["extra_data"] : json::object();
        // 关闭命令:存进该服务器的 CCGSL 配置(serverconfig\<服务器名>\,不写服务器目录);
        // 空串 = 未配置,执行停服时回退默认 stop。
        extra[ccgsl::serverManagerDetail::kStopCommandKey] =
            ccgsl::trim(winrt::to_string(StopCommandBox().Text()));
        const bool steam = ccgsl::jget(oldCfg, "server_type", std::string()) == "steam";
        // Steam 服务器:保存设置同时持久化 Egg 配置(合并为同一个保存按钮),
        // 并按编辑后的变量值重新解析启动命令。
        if (steam) {
            json varValues = json::object();
            for (size_t i = 0; i < m_eggVarEnv.size() && i < m_eggVarEditors.size(); ++i) {
                varValues[m_eggVarEnv[i]] = winrt::to_string(m_eggVarEditors[i].Text());
            }
            extra["var_values"] = varValues;
            if (!m_eggGame.empty()) {
                const auto cmd = ccgsl::CCGSLSteamEgg::resolveCommand(m_eggGame, varValues);
                if (!cmd.first.empty()) {
                    newCore = cmd.first;
                }
                extra["args"] = cmd.second;
            }
        }

        json input = {
            {"name", newName},
            {"java_path", javaPath},
            {"min_memory", minMemory},
            {"max_memory", maxMemory},
            {"memory_unit", unit},
            {"jvm_arg", jvmArgs},
            {"output_decoding", output},
            {"input_encoding", inputEncoding},
            {"icon", ccgsl::jget(oldCfg, "icon", std::string("Grass.png"))},
            {"server_type", ccgsl::jget(oldCfg, "server_type", std::string())},
            {"first_start_time", ccgsl::jget(oldCfg, "first_start_time", 0LL)},
            {"extra_data", extra},
            {"core_file_name", newCore},
        };

        const std::string validation = ccgsl::CCGSLServerManager::instance().validate(input);
        if (!validation.empty()) {
            StatusText().Text(H(validation));
            return;
        }

        StatusText().Text(ccgsl::tr(L"正在保存…"));
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, snapshot, name, input, newCorePath, deleteOldCore]() {
            // updateServer owns the exclusive lifetime transaction; never hold
            // a shared lease while asking it to rename/write this instance.
            const std::string err = ccgsl::CCGSLServerManager::instance().updateServer(
                name, input, newCorePath, deleteOldCore, snapshot.token);
            ccgsl::AppBus::instance().dispatch([weak, snapshot, err, input]() {
                if (const auto strong = weak.get()) {
                    auto* page = strong.get();
                    if (!err.empty()) {
                        // A failed physical rename can invalidate the Manager
                        // token. This same live draft must still show its error;
                        // a closed or newer-revision page must not be touched.
                        const auto owner = snapshot.owner.lock();
                        if (owner && owner->matches(snapshot)) {
                            page->StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"保存失败: ")) + err));
                        }
                        return;
                    }
                    const auto savedName = ccgsl::jget(input, "name", std::string());
                    if (savedName != snapshot.name) {
                        if (!ccgsl::AppBus::instance().commitServerDetailRename(snapshot, savedName)) return;
                    } else if (!snapshot.current()) {
                        return;
                    }
                    page->StatusText().Text(ccgsl::tr(
                        ccgsl::jget(input, "server_type", std::string()) == "steam"
                            ? L"已保存。服务器运行期间修改的启动变量将在下次启动时生效。"
                            : L"已保存"));
                }
            });
        });
    }

    void ServerSettingsPage::RefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        LoadConfig();
    }

    void ServerSettingsPage::JavaRefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshJavaList();
    }

    void ServerSettingsPage::PickCoreButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // Win32 common file dialog (see ConfigurePage for the rationale).
        const auto snapshot = ownerSnapshot();
        if (!snapshot.current()) return;
        std::string path;
        if (ccgsl::pickOpenFile(
                ccgsl::AppBus::instance().mainWindowHandle(), path) && snapshot.current()) {
            m_newCorePath = path;
            CorePathBox().Text(hstring(ccgsl::utf8ToWide(
                ccgsl::fsFileNameUtf8(ccgsl::fsPath(path)))));
        }
    }

    void ServerSettingsPage::SaveButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        Save();
    }

}
