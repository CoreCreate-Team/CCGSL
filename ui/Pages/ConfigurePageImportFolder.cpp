#include "pch.h"
#include "ConfigurePage.xaml.h"
#if __has_include("ConfigurePage.g.cpp")
#include "ConfigurePage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLFolderImport.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "ui/AppBus.h"
#include "ui/DialogUtils.h"
#include "ui/ServerDirPrompt.h"

#include "nlohmann/json.hpp"

#include <numeric>
#include <utility>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

#include "ConfigurePageDetail.h"

namespace winrt::CCGSL::implementation
{
    void ConfigurePage::ImportFolderGuide_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowMode("importfolder");
    }

    void ConfigurePage::PickImportFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::string path;
        if (!ccgsl::pickFolder(
                ccgsl::AppBus::instance().mainWindowHandle(), path)) {
            return;
        }
        ImportFolderBox().Text(hstring(ccgsl::utf8ToWide(path)));
        DetectImportFolder(path);
    }

    void ConfigurePage::ImportFolderCreateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        // 本子页最底部的「导入！」按钮:与共用 CreateButton 走同一创建入口。
        CreateImportFolder();
    }

    void ConfigurePage::ImportFolderLaunchBox_SelectionChanged(IInspectable const&,
                                                               SelectionChangedEventArgs const&)
    {
        // 启动方式切换:bat 模式显示脚本选择下拉。
        const int idx = ImportFolderLaunchBox().SelectedIndex();
        ImportFolderBatBox().Visibility(idx == 1 ? Visibility::Visible : Visibility::Collapsed);
        UpdateImportFolderJavaSummary();
    }

    void ConfigurePage::ImportFolderBatBox_SelectionChanged(IInspectable const&,
                                                            SelectionChangedEventArgs const&)
    {
    }

    bool ConfigurePage::ImportFolderFormActive()
    {
        return uiAlive() && m_mode == "importfolder" && SubpagePanel().Visibility() == Visibility::Visible;
    }

    void ConfigurePage::DetectImportFolder(const std::string& path)
    {
        m_importFolderPath = path;
        // 复位:识别期间不得保留上一次(可能失败/过期)的结果。
        m_importFolderDetect = json::object();
        ImportFolderDetectText().Text(ccgsl::tr(L"正在识别服务端内容…"));
        const int gen = ++m_importFolderDetectGen; // 过期结果丢弃(重选文件夹竞态)
        const auto weak = get_weak();
        // 识别永远必须有回音:worker 内任何异常都就地转成 ok=false 结果并回派 UI,
        // 否则界面只会停在「等待识别完成」。
        ccgsl::AppBus::instance().runWorker([weak, path, gen]() {
            json det = json::object();
            try {
                det = ccgsl::detectServerFolder(path);
                if (!det.is_object()) {
                    det = json{{"ok", false}, {"error", "识别返回了无效结果"}};
                }
            } catch (const std::exception& e) {
                det = json{{"ok", false}, {"error", std::string("检测失败: ") + e.what()}};
            } catch (...) {
                det = json{{"ok", false}, {"error", "检测失败(未知异常)"}};
            }
            if (!ccgsl::jget(det, "ok", false)) {
                CCGSL_LOG_WARNING("importfolder: 识别未成功(" + path + "): "
                                  + ccgsl::jget(det, "error", std::string("未知原因")));
            }
            ccgsl::AppBus::instance().dispatch([weak, det, gen]() {
                if (const auto strong = weak.get()) {
                    if (strong->m_importFolderDetectGen != gen || !strong->ImportFolderFormActive()) {
                        return; // 文件夹已切换,或不再显示导入表单。
                    }
                    strong->ApplyImportFolderDetect(det);
                }
            });
        });
    }

    void ConfigurePage::ApplyImportFolderDetect(const json& det)
    {
        // 失败出口:原因回显 + 状态复位(绝不停在「等待识别完成」)。
        const auto fail = [this](const std::wstring& why) {
            m_importFolderDetect = json::object(); // 复位:禁止用失败结果创建服务器
            ImportFolderBatBox().Items().Clear();
            const std::wstring msg = ccgsl::trs(L"识别失败: ") + why;
            ImportFolderDetectText().Text(hstring(msg));
            ImportFolderStatusText().Text(hstring(msg + ccgsl::trs(L"（请重新选择服务端文件夹后重试）")));
        };
        try {
            // exists 与 ok 是两件事,必须分开判:
            //   * exists=false —— 文件夹不存在,无解,如实报错;
            //   * ok=false 且 exists=true —— 文件夹在,只是根目录没有可识别的核心 jar。
            //     它可能就是一个非 MC 的服务端/程序(靠 start.bat 启动),
            //     仍要允许按「非 MC」导入(只保留 概览 + 快捷终端),与 Linux 版一致;
            //     一律当失败处理等于把这类文件夹彻底挡在门外。
            if (!det.is_object() || !ccgsl::jget(det, "exists", false)) {
                const std::string detectErr = ccgsl::jget(det, "error", std::string());
                fail(detectErr.empty() ? ccgsl::trs(L"未知原因") : ccgsl::utf8ToWide(detectErr));
                return;
            }
            m_importFolderDetect = det;
            const json bats = det.contains("bats") && det["bats"].is_array() ? det["bats"] : json::array();
            if (!ccgsl::jget(det, "ok", false)) {
                // 非 MC 分支:没有核心,只能用文件夹内的脚本启动。
                ImportFolderBatBox().Items().Clear();
                if (bats.is_array()) {
                    for (const auto& b : bats) {
                        if (b.is_string()) {
                            ImportFolderBatBox().Items().Append(
                                box_value(hstring(ccgsl::utf8ToWide(b.get<std::string>()))));
                        }
                    }
                }
                if (ImportFolderBatBox().Items().Size() > 0) {
                    ImportFolderBatBox().SelectedIndex(0);
                }
                // 「CCGSL 启动命令」没有 jar 可跑,直接把启动方式切到脚本并展开下拉。
                ImportFolderLaunchBox().SelectedIndex(1);
                ImportFolderBatBox().Visibility(Visibility::Visible);
                if (ccgsl::trim(winrt::to_string(NameBox().Text())).empty()) {
                    NameBox().Text(hstring(ccgsl::utf8ToWide(
                        ccgsl::jget(det, "folder_name", std::string("imported")))));
                }
                // 这里是 std::wstring 拼接,必须用 trs(hstring 不能隐式转 std::wstring);
                // 只喂给 Text() 的才用 tr。
                std::wstring summary = ccgsl::trs(L"未识别到 Minecraft 服务端核心");
                const std::string detectErr = ccgsl::jget(det, "error", std::string());
                if (!detectErr.empty()) {
                    summary += L": " + ccgsl::utf8ToWide(detectErr);
                }
                std::vector<std::string> batNames;
                for (const auto& b : bats) {
                    if (b.is_string()) {
                        batNames.push_back(b.get<std::string>());
                    }
                }
                if (!batNames.empty()) {
                    summary += ccgsl::trs(L"\n发现启动脚本: ")
                             + ccgsl::utf8ToWide(std::accumulate(
                                   batNames.begin(), batNames.end(), std::string(),
                                   [](const std::string& a, const std::string& b) {
                                       return a.empty() ? b : a + ", " + b;
                                   }));
                    summary += ccgsl::trs(L"\n将按「非 MC 程序」导入:只保留 概览 与 快捷终端。");
                    ImportFolderStatusText().Text(
                        ccgsl::tr(L"未识别到 MC 服务端核心:请选择启动脚本后创建(仅保留 概览 + 快捷终端)。"));
                } else {
                    summary += ccgsl::trs(L"\n文件夹里也没有 .bat / .cmd 启动脚本,无法导入。");
                    ImportFolderStatusText().Text(
                        ccgsl::tr(L"文件夹内没有核心 jar,也没有可用的 .bat / .cmd 启动脚本,无法导入。"));
                }
                ImportFolderDetectText().Text(hstring(summary));
                return;
            }
            const std::string coreFile = ccgsl::jget(det, "core_file", std::string());
            const std::string coreType = ccgsl::jget(det, "core_type", std::string());
            const std::string mc = ccgsl::jget(det, "mc_version", std::string());
            const int mods = ccgsl::jget(det, "mods", 0);
            const int plugins = ccgsl::jget(det, "plugins", 0);
            const bool hasProps = ccgsl::jget(det, "has_properties", false);

            std::wstring summary = ccgsl::trs(L"已识别:核心 ") + ccgsl::utf8ToWide(coreFile);
            if (!coreType.empty()) {
                summary += ccgsl::trs(L" · 类型 ") + ccgsl::utf8ToWide(coreType);
            }
            if (!mc.empty()) {
                summary += L" · MC " + ccgsl::utf8ToWide(mc);
            }
            std::wstring counts;
            if (mods > 0) {
                counts += ccgsl::trs(L"模组 ") + std::to_wstring(mods) + ccgsl::trs(L" 个(mods/)");
            }
            if (plugins > 0) {
                if (!counts.empty()) {
                    counts += L" · ";
                }
                counts += ccgsl::trs(L"插件 ") + std::to_wstring(plugins) + ccgsl::trs(L" 个(plugins/)");
            }
            if (!counts.empty()) {
                summary += L"\n" + counts;
            }
            if (hasProps) {
                summary += ccgsl::trs(L" · 含 server.properties");
            }
            if (bats.is_array() && !bats.empty()) {
                std::vector<std::string> names;
                for (const auto& b : bats) {
                    if (b.is_string()) {
                        names.push_back(b.get<std::string>());
                    }
                }
                if (!names.empty()) {
                    summary += ccgsl::trs(L"\n发现启动脚本: ") + ccgsl::utf8ToWide(
                        std::accumulate(names.begin(), names.end(), std::string(),
                                        [](const std::string& a, const std::string& b) {
                                            return a.empty() ? b : a + ", " + b;
                                        }));
                }
            }
            m_importFolderSummary = std::move(summary);
            ChooseJavaPath(SelectedJavaPath());
            // 把 UI 从「等待识别」复位成明确的完成态。
            ImportFolderStatusText().Text(ccgsl::tr(L"识别完成。确认启动设置后，选择「导入服务器」。"));

            // 名称默认取文件夹名。
            if (ccgsl::trim(winrt::to_string(NameBox().Text())).empty()) {
                NameBox().Text(hstring(ccgsl::utf8ToWide(
                    ccgsl::jget(det, "folder_name", std::string("imported")))));
            }
            // bat 脚本下拉。
            ImportFolderBatBox().Items().Clear();
            if (bats.is_array()) {
                for (const auto& b : bats) {
                    if (b.is_string()) {
                        ImportFolderBatBox().Items().Append(
                            box_value(hstring(ccgsl::utf8ToWide(b.get<std::string>()))));
                    }
                }
            }
            if (ImportFolderBatBox().Items().Size() > 0) {
                ImportFolderBatBox().SelectedIndex(0);
            }
            ImportFolderBatBox().Visibility(
                ImportFolderLaunchBox().SelectedIndex() == 1 ? Visibility::Visible : Visibility::Collapsed);
        } catch (const std::exception& e) {
            // 回填本身出错也要给出原因:AppBus 的 SEH 兜底会静默跳过抛异常的
            // UI 动作,若不在这里收口,用户看到的仍是「等待识别完成」。
            try {
                fail(ccgsl::utf8ToWide(e.what()));
            } catch (...) {
            }
        } catch (...) {
            try {
                fail(ccgsl::trs(L"未知异常"));
            } catch (...) {
            }
        }
    }

    void ConfigurePage::UpdateImportFolderJavaSummary()
    {
        if (m_mode != "importfolder" || SubpagePanel().Visibility() != Visibility::Visible
            || !ccgsl::jget(m_importFolderDetect, "ok", false)) {
            return;
        }
        std::wstring summary = m_importFolderSummary;
        if (ImportFolderLaunchBox().SelectedIndex() == 1) {
            summary += ccgsl::trs(L"\nJava: 由启动脚本决定");
        } else if (const auto selected = SelectedJavaPath(); !selected.empty()) {
            const auto recommended = ccgsl::jget(m_importFolderDetect, "java_path", std::string());
            const wchar_t* message = selected == m_userJavaPath ? L"\nJava: 手动选择 "
                : selected == recommended ? L"\nJava: 已自动匹配 " : L"\nJava: 当前选择 ";
            summary += ccgsl::trs(message) + ccgsl::utf8ToWide(selected);
        } else {
            summary += ccgsl::trs(L"\nJava: 需要 Java ")
                     + std::to_wstring(ccgsl::jget(m_importFolderDetect, "java_need", 0))
                     + ccgsl::trs(L",未检测到匹配版本,请先到「Java 下载」页安装");
        }
        ImportFolderDetectText().Text(hstring(summary));
    }

    void ConfigurePage::CreateImportFolder()
    {
        if (m_importFolderBusy) {
            return;
        }
        const std::string name = ccgsl::trim(winrt::to_string(NameBox().Text()));
        if (name.empty()) {
            ImportFolderStatusText().Text(ccgsl::tr(L"请填写服务器名称"));
            return;
        }
        const json det = m_importFolderDetect;
        std::string batFile;
        if (ImportFolderLaunchBox().SelectedIndex() == 1) {
            const auto item = ImportFolderBatBox().SelectedItem();
            batFile = item ? winrt::to_string(winrt::unbox_value_or<hstring>(item, L"")) : "";
            if (batFile.empty()) {
                ImportFolderStatusText().Text(ccgsl::tr(L"请选择文件夹内的 .bat 启动脚本"));
                return;
            }
        }
        // 闸门与无头自测共用 core/folderImportGate 这一个函数:两边判据必须是同一份,
        // 否则自测通过也不代表界面上真的放行。理由文案在这里翻译。
        const std::string gate = ccgsl::folderImportGate(det, batFile);
        if (gate == "no-folder") {
            // 识别没成功时必须回显真实原因,而不是让用户看着「等待识别完成」。
            const std::string detectErr = ccgsl::jget(det, "error", std::string());
            if (detectErr.empty()) {
                ImportFolderStatusText().Text(
                    ccgsl::tr(L"尚未识别到服务器核心。请重新选择服务端文件夹，等待识别完成后再导入。"));
            } else {
                ImportFolderStatusText().Text(hstring(ccgsl::trs(L"识别未完成,无法创建: ")
                                          + ccgsl::utf8ToWide(detectErr)));
            }
            return;
        }
        if (gate == "no-core") {
            // 没有核心 jar 时「CCGSL 启动命令」没有可跑的目标,只能用文件夹内的脚本。
            // 口径与 Linux 版一致(那边同样是「请改用脚本启动方式」)。
            ImportFolderStatusText().Text(
                ccgsl::tr(L"未识别到服务器核心 JAR。请选择「使用原目录中的 .bat 启动脚本」后重试。"));
            return;
        }
        const std::string javaPath = SelectedJavaPath();
        const int minMem = static_cast<int>(MinMemoryBox().Value());
        const int maxMem = static_cast<int>(MaxMemoryBox().Value());
        const std::string unit = readComboContent(MemoryUnitBox(), L"M");
        const std::string outputDecoding = readComboContent(OutputEncodingBox(), L"utf-8");
        const std::string inputEncoding = readComboContent(InputEncodingBox(), L"follow");

        json input;
        // 这次导入的文件夹到底是不是 MC 服务端:导入时探测一次并记进配置。
        // 「脚本启动方式」的服务器 Type 是 custom,而详情页原本只看
        // "是不是 custom" 就隐藏 编辑配置文件/计划任务/错误分析/服务器设置 四个页 ——
        // 于是整合包/服主自带的 start.sh(背后就是 MC 服务端)也只剩下概览 + 快捷终端。
        // 记下这个标记后,是 MC 就保留完整功能,确认不是 MC 才精简。
        const bool mcServer = ccgsl::isMcServerDetect(det);
        if (!batFile.empty()) {
            // bat 启动:检测到 Java 核心时关闭走 stdin「stop」优雅退出。
            const std::string coreType = ccgsl::toLower(ccgsl::jget(det, "core_type", std::string()));
            const bool javaCore = !coreType.empty() && coreType != "custom";
            json extra{
                {"custom_kind", "bat"},
                {"stop_method", javaCore ? "stdin" : "ctrl_c"},
                {"mc_server", mcServer},
            };
            if (javaCore) {
                extra["stop_commands"] = json::array({"stop"});
            }
            input = ccgsl::buildServerInputJson(
                name, "", ccgsl::kMemoryUseDefaultSentinel, ccgsl::kMemoryUseDefaultSentinel,
                ccgsl::kDefaultMemoryUnit, json::array(), "utf-8", "follow",
                "Grass.png", "custom", batFile, extra);
        } else {
            // CCGSL 启动命令:与自带开服完全一致(java -Xms -Xmx -jar core nogui)。
            // mc_server 一并记下:核心类型偶尔识别不出来时 Type 会退化成 custom,
            // 有标记才不会连功能页一起被藏掉。
            input = ccgsl::buildServerInputJson(
                name, javaPath, minMem, maxMem, unit, json::array(),
                outputDecoding, inputEncoding, "Grass.png",
                ccgsl::jget(det, "core_type", std::string()),
                ccgsl::jget(det, "core_file", std::string()),
                json{{"mc_server", mcServer}});
        }

        const std::string srcDir = m_importFolderPath;
        // 两种启动方式都不复制文件、不写入用户文件夹(统一外部控制器
        // 模式):bat 模式经脚本启动,CCGSL 命令模式由 CCGSL 直接管理启动。
        const auto weak = get_weak();
        ccgsl::ui::ensureServerDirChosen(
            XamlRoot(), [weak, srcDir, name, input](bool proceed) {
                if (!proceed) {
                    if (const auto strong = weak.get()) {
                        strong->ImportFolderStatusText().Text(ccgsl::tr(L"已取消导入服务器。"));
                    }
                    return;
                }
                if (const auto strong = weak.get()) {
                    if (strong->m_importFolderBusy) {
                        return; // 连点防护:已有导入在进行
                    }
                    strong->m_importFolderBusy = true;
                    strong->ImportFolderStatusText().Text(ccgsl::tr(L"正在导入服务端文件夹…"));
                }
                ccgsl::AppBus::instance().runWorker([weak, srcDir, name, input]() {
                    // 导入也必须"永远有回音":异常转成错误文案回派,并复位忙碌标志,
                    // 否则界面会永久停在「正在导入服务端文件夹…」且无法再次创建。
                    std::string err;
                    try {
                        err = ccgsl::importServerFolder(srcDir, name, input);
                    } catch (const std::exception& e) {
                        err = std::string("导入异常: ") + e.what();
                    } catch (...) {
                        err = "导入异常(未知)";
                    }
                    const std::string errText = err;
                    ccgsl::AppBus::instance().dispatch([weak, errText, name]() {
                        if (const auto strong = weak.get()) {
                            strong->m_importFolderBusy = false;
                            if (!errText.empty()) {
                                strong->ImportFolderStatusText().Text(
                                    hstring(ccgsl::trs(L"导入失败: ") + ccgsl::utf8ToWide(errText)));
                                return;
                            }
                            strong->ImportFolderStatusText().Text(
                                ccgsl::tr(L"服务器已导入。CCGSL 将在原目录管理文件。"));
                            ccgsl::AppBus::instance().setCurrentServerName(name);
                            ccgsl::AppBus::instance().requestNav("manager");
                        }
                    });
                });
            });
    }
}
