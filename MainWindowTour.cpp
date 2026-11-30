// MainWindowTour.cpp - 首次启动全功能教学(WinUI3 TeachingTip 引导,可跳过)。
// 覆盖全部功能页与设置页每个分组;完成或跳过都会写入配置,下次启动不再展示。
#include "pch.h"
#include "MainWindow.xaml.h"

#include "core/CCGSLConfigManager.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLTextUtils.h"
#include "ui/AppBus.h"

#include <iterator>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
#include "MainWindowNavItems.h"

namespace
{
// 引导目标类型:左侧导航项 / 设置入口项 / 设置页内分组标题。
enum class TourTargetKind
{
    NavItem,       // 左侧导航项(tag 指定)。
    SettingsItem,  // 右下角设置入口项。
    SettingsHeader // 设置页内分组标题(header 精确匹配)。
};

struct TourStep
{
    const wchar_t* tag;    // NavItem:导航标签;其余忽略。
    TourTargetKind kind;
    const wchar_t* header; // SettingsHeader:分组标题(需与设置页 addHeader 文本一致)。
    const wchar_t* title;  // 教学标题。
    const wchar_t* body;   // 教学内容。
};

constexpr TourStep kTourSteps[] = {
    { L"home", TourTargetKind::NavItem, L"", L"主页",
      L"选择“新建服务器”开始配置，或选择“管理服务器”查看已有服务器。也可在主页底部输入需求，由 AI 推荐配置。",
    },
    { L"aiserver", TourTargetKind::NavItem, L"", L"AI 开服",
      L"输入游戏版本、玩家人数和玩法。AI 将推荐核心、模组或插件，方案经确认后才会下载和安装。首次使用官方 AI 服务需接受服务条款。",
    },
    { L"configure", TourTargetKind::NavItem, L"", L"新建服务器",
      L"选择游戏版本和服务端核心，设置 Java 与内存。已有整合包可从“导入”开始，也可创建基岩版服务器。",
    },
    { L"manager", TourTargetKind::NavItem, L"", L"服务器管理",
      L"选择服务器可启动或停止运行、修改配置、备份和恢复存档。服务器窗口还提供终端、资源监控和计划任务。",
    },
    { L"download", TourTargetKind::NavItem, L"", L"下载中心",
      L"选择下载源和服务端核心，查看与已安装 Java 版本匹配的推荐版本。下载进度和历史记录可在下载中心查看。",
    },
    { L"mods", TourTargetKind::NavItem, L"", L"模组 / 插件",
      L"搜索模组或插件，将所需项目加入安装队列。选择目标服务器后开始安装，软件会检查版本兼容性并补齐缺少的必需依赖。",
    },
    { L"java", TourTargetKind::NavItem, L"", L"Java 下载",
      L"选择并安装适用于当前系统的 Temurin 或 Microsoft JDK。下载服务端核心时，可根据已安装的 Java 版本查看推荐版本。",
    },
    { L"steam", TourTargetKind::NavItem, L"", L"Steam 游戏",
      L"选择游戏并通过 SteamCMD 部署服务器，也可使用 AppID 或下载链接。部署完成后，可将服务器导入管理列表。",
    },
    { L"console", TourTargetKind::NavItem, L"", L"监控",
      L"查看服务器的终端输出和资源占用。发生异常时，可通过日志分析查看可能的原因和处理建议。",
    },
    { L"tasks", TourTargetKind::NavItem, L"", L"任务中心",
      L"查看下载、安装和部署任务的进度及记录。在计划任务中可查看下次执行时间，或选择“修改”调整定时重启、备份及公告。",
    },
    { L"cloud", TourTargetKind::NavItem, L"", L"云存档",
      // 引导文案必须与真实能力一致(SPEC §17.1:登录已迁到系统浏览器;应用内**没有**
      // 任何发短信的入口)⇒ 这里不能再写"用手机号 + 短信验证码登录"(那是在教一个
      // 本版本不存在的能力)。
      // 按钮名同理必须与页面一致:云存档页的主按钮是「登录 / 注册」(站点没有独立的
      // /register 路由,登录即注册),所以这里不能再写旧名「用浏览器登录」。
      L"选择“登录 / 注册”，在浏览器完成通行证登录。返回后可上传服务器存档、恢复备份或管理云端文件。自动备份时间和保留数量可在“设置 → 云存档”中调整。",
    },
    { L"", TourTargetKind::SettingsItem, L"", L"设置",
      L"设置按功能分组。“关于”提供版本信息和更新检查。选择“跳过教程”可结束引导。",
    },
    { L"", TourTargetKind::SettingsHeader, L"服务器设置", L"服务器设置",
      L"设置服务器文件夹、自动启动和自动重启选项。还可选择停服时是否发送 stop 命令，以及是否自动接受 Mojang EULA。",
    },
    { L"", TourTargetKind::SettingsHeader, L"整合包转换", L"整合包转换",
      L"转换 CurseForge 整合包需要 API 密钥。可选择下载镜像和仅客户端模组的过滤方式。社区数据库地址留空时将停用该项过滤。",
    },
    { L"", TourTargetKind::SettingsHeader, L"新建服务器设置", L"新建服务器设置",
      L"选择创建服务器时使用的默认模式，并设置是否共用 Java 和内存配置，以及退出时是否清空本次填写的内容。",
    },
    { L"", TourTargetKind::SettingsHeader, L"下载设置", L"下载设置",
      L"选择服务端核心的下载源，设置镜像加速和下载线程数。遇到同名文件时，可选择询问、覆盖或停止下载。",
    },
    { L"", TourTargetKind::SettingsHeader, L"终端设置", L"终端设置",
      L"终端出现乱码时，可调整输出和输入编码。此处还可设置常用命令菜单，以及停服后是否清空终端。",
    },
    { L"", TourTargetKind::SettingsHeader, L"Steam 设置", L"Steam 设置",
      L"填写 SteamGridDB API 密钥后可自动下载游戏图标。留空仍可部署服务器。",
    },
    { L"", TourTargetKind::SettingsHeader, L"MCP 服务", L"MCP 服务",
      L"启用 MCP 后，连接的 AI 客户端可查询和下载核心、安装 Java、管理服务器及安装模组和插件。HTTP 默认端口为 8700。更改开关或端口后需重启 CCGSL。命令行接入方式为 CCGSL.exe --mcp-stdio。",
    },
    { L"", TourTargetKind::SettingsHeader, L"AI 服务器助手", L"AI 服务器助手",
      L"AI 开服和日志分析共用服务设置。可使用官方 AI 服务，或填写其他 OpenAI 兼容服务的地址、模型名称和 API 密钥，再选择“测试连接”。",
    },
    { L"", TourTargetKind::SettingsHeader, L"程序设置", L"程序设置",
      L"设置界面语言、主题和开机启动。需要排查问题时，可开启开发模式记录详细日志。",
    },
    { L"", TourTargetKind::SettingsHeader, L"关于", L"关于",
      L"在“关于”中可查看当前版本并从 Gitee 检查更新。排查问题时，可打开日志文件夹或查看系统报告。",
    },
};

// 在设置页 RootPanel 中按精确文本找分组标题 TextBlock。
// 英文模式下遍历替换会把标题翻译成英文,这里用 tr(header) 对齐后再比对。
TextBlock findSettingsHeader(UserControl const& pageRoot, const wchar_t* header)
{
    const hstring want(ccgsl::tr(header));
    if (const auto sv = pageRoot.Content().try_as<ScrollViewer>())
    {
        if (const auto panel = sv.Content().try_as<StackPanel>())
        {
            const auto children = panel.Children();
            for (uint32_t i = 0; i < children.Size(); ++i)
            {
                if (const auto tb = children.GetAt(i).try_as<TextBlock>())
                {
                    if (tb.Text() == want)
                    {
                        return tb;
                    }
                }
            }
        }
    }
    return nullptr;
}
} // namespace

void MainWindow::StartFeatureTour()
{
    CCGSL_LOG_INFO("tour: start");
    try
    {
        m_tourStep = -1;
        NavigateTo("home");
        ShowTourStep(0);
    }
    catch (...)
    {
        CCGSL_LOG_ERROR("tour: StartFeatureTour failed");
        FinishFeatureTour();
    }
}

void MainWindow::ShowTourStep(int index)
{
    try
    {
        CCGSL_LOG_INFO("tour: step " + std::to_string(index) + " begin");
        if (index < 0 || index >= static_cast<int>(std::size(kTourSteps)))
        {
            CCGSL_LOG_INFO("tour: step out of range");
            FinishFeatureTour();
            return;
        }
        const TourStep& step = kTourSteps[index];
        m_tourStep = index;

        // 先切换页面:设置页分组需要页面存在;导航项步骤切换内容页。
        if (step.kind == TourTargetKind::NavItem && step.tag[0] != L'\0')
        {
            NavigateTo(to_string(step.tag));
        }
        else if (step.kind == TourTargetKind::SettingsItem)
        {
            NavigateTo("settings");
        }
        else if (step.kind == TourTargetKind::SettingsHeader)
        {
            // 设置页:选中设置项并(同步)创建页面,后续步骤复用已有页面。
            NavView().SelectedItem(NavView().SettingsItem());
            ApplyTag("settings");
        }

        FrameworkElement target = nullptr;
        if (step.kind == TourTargetKind::NavItem)
        {
            // 顶层 + 「下载」子项查找(NavigateTo 已自动展开父级)。
            // F-31:与导航路径(SelectNavItem)共用同一份按 Tag 查找
            // —— 口径统一为 toLower 归一,不再各写一份。
            target = findNavItemByTag(NavView(), to_string(step.tag));
        }
        else if (step.kind == TourTargetKind::SettingsItem)
        {
            target = NavView().SettingsItem().try_as<FrameworkElement>();
        }
        else
        {
            if (const auto pageRoot = ContentFrame().Content().try_as<UserControl>())
            {
                target = findSettingsHeader(pageRoot, step.header);
            }
        }
        if (!target)
        {
            CCGSL_LOG_ERROR("tour: target not found (step " + std::to_string(index) + ")");
            FinishFeatureTour();
            return;
        }
        CCGSL_LOG_INFO("tour: target found (step " + std::to_string(index) + ")");

        const auto weak = get_weak();
        // 复用单个 TeachingTip,逐步更新内容并挂到视觉树保证弹层正常。
        if (!m_tourTip)
        {
            m_tourTip = TeachingTip();
            m_tourTip.IsLightDismissEnabled(false);
            m_tourTip.PreferredPlacement(TeachingTipPlacementMode::Right);
            // 教学气泡在弹层中,显式跟随当前主题(运行时切换无需重启)。
            try {
                m_tourTip.RequestedTheme(ccgsl::ui::themeFromMode(
                    ccgsl::ui::themeModeFromConfig()));
            } catch (...) {
            }
            RootGrid().Children().Append(m_tourTip);
            // 关闭动画结束后才推进下一步:关闭途中直接重开会被忽略。
            m_tourTip.Closed([weak](TeachingTip const&, IInspectable const&) {
                if (const auto strong = weak.get())
                {
                    if (strong->m_tourAdvance)
                    {
                        strong->m_tourAdvance = false;
                        const int next = strong->m_tourStep + 1;
                        ccgsl::AppBus::instance().dispatch([weak, next]() {
                            if (const auto strong2 = weak.get())
                            {
                                strong2->ShowTourStep(next);
                            }
                        });
                    }
                }
            });
        }

        m_tourTip.Target(target);
        m_tourTip.Title(ccgsl::tr(step.title));
        m_tourTip.Subtitle(ccgsl::tr(step.body));
        const bool last = (index == static_cast<int>(std::size(kTourSteps)) - 1);
        m_tourTip.ActionButtonContent(box_value(ccgsl::tr(last ? L"完成" : L"下一步")));
        m_tourTip.CloseButtonContent(box_value(ccgsl::tr(L"跳过教程")));

        m_tourTip.ActionButtonClick([weak, last](TeachingTip const& sender, IInspectable const&) {
            if (const auto strong = weak.get())
            {
                if (last)
                {
                    strong->FinishFeatureTour();
                }
                else
                {
                    // 关闭气泡;Closed 事件里推进下一步。
                    strong->m_tourAdvance = true;
                    sender.IsOpen(false);
                }
            }
        });
        m_tourTip.CloseButtonClick([weak](TeachingTip const& sender, IInspectable const&) {
            sender.IsOpen(false);
            if (const auto strong = weak.get())
            {
                strong->FinishFeatureTour();
            }
        });

        // 目标滚入视野后再打开(设置页分组在长页面中,滚动是异步动画)。
        target.StartBringIntoView();
        if (step.kind == TourTargetKind::SettingsHeader)
        {
            auto timer = DispatcherQueue().CreateTimer();
            timer.Interval(std::chrono::milliseconds(350));
            timer.IsRepeating(false);
            timer.Tick([weak, index, timer](auto&&, auto&&) {
                timer.Stop();
                if (const auto strong = weak.get())
                {
                    if (strong->m_tourStep == index && strong->m_tourTip)
                    {
                        try
                        {
                            strong->m_tourTip.IsOpen(true);
                        }
                        catch (...)
                        {
                        }
                    }
                }
            });
            timer.Start();
        }
        else
        {
            m_tourTip.IsOpen(true);
        }
    }
    catch (...)
    {
        CCGSL_LOG_ERROR("tour: ShowTourStep failed (step " + std::to_string(index) + ")");
        FinishFeatureTour();
    }
}

void MainWindow::FinishFeatureTour()
{
    CCGSL_LOG_INFO("tour: finish");
    try
    {
        if (m_tourTip)
        {
            m_tourTip.IsOpen(false);
        }
    }
    catch (...)
    {
    }
    // 无论完成还是跳过,都记录已完成,下次启动不再展示。
    ccgsl::CCGSLConfigManager::instance().setBool("Software", "firstRunTutorialDone", true);
}
} // namespace winrt::CCGSL::implementation
