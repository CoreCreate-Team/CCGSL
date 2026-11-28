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
      L"这是启动后的首页:上方两个卡片是「新建服务器 / 管理服务器」快捷入口,底部是 AI 开服对话输入框 —— "
      L"用一句话描述需求(如「开一个 1.21 生存服」)就能开始。左侧栏可以随时切换功能页,右下角齿轮进入设置。",
    },
    { L"aiserver", TourTargetKind::NavItem, L"", L"AI 开服",
      L"用自然语言描述开服需求(版本、玩家数、玩法),AI 会确认需求、推荐核心与插件/模组,"
      L"经你同意后自动完成下载与安装。官方 AI 登录 CCGSL 通行证后自动开通"
      L"(每位用户赠送试用额度),首次使用还需接受《CCGSL AI服务条款》;"
      L"高级用户也可在「设置 → AI 服务器助手」配置自己的 OpenAI 兼容服务。"
      L"页面顶部进度条显示官方 AI 的剩余试用额度。询问模组/插件/命令/游戏机制等实际问题时,"
      L"AI 会先实时检索模组库与内置技能再回答;官方服务繁忙时会显示"
      L"「排队/生成中(已等待 N 秒)」进度提示。",
    },
    { L"configure", TourTargetKind::NavItem, L"", L"新建服务器",
      L"选择服务端核心与 MC 版本、配置 Java 与内存即可创建服务器;支持整合包转换导入,"
      L"也支持基岩版一键开服。新手 / 进阶 / 导入三种模式覆盖从简单到完整的需求。",
    },
    { L"manager", TourTargetKind::NavItem, L"", L"服务器管理",
      L"已创建的服务器都在这里:启动 / 停止、编辑配置文件、备份与恢复存档、"
      L"查看终端输出、资源占用监控、定时任务与 AI 助手。左侧列表选中服务器后操作。",
    },
    { L"download", TourTargetKind::NavItem, L"", L"下载中心",
      L"从创云镜像浏览并下载服务端核心,支持切换镜像源、自定义下载链接、下载队列与下载记录。"
      L"按 Java 版本智能推荐可用的核心版本,列表默认选中最高版本。",
    },
    { L"mods", TourTargetKind::NavItem, L"", L"模组 / 插件",
      L"搜索并下载 Modrinth / CurseForge / Hangar 的模组与插件,自动匹配你的服务器版本。"
      L"可勾选「过滤客户端模组」只显示服务端可用的模组,翻译开关显示中文简介。",
    },
    { L"java", TourTargetKind::NavItem, L"", L"Java 下载",
      L"一键下载安装 Temurin / 微软 JDK 并自动配置,按系统架构自动识别。"
      L"核心下载页会按这里安装的 Java 版本推荐合适的服务端核心。",
    },
    { L"steam", TourTargetKind::NavItem, L"", L"Steam 游戏",
      L"通过 SteamCMD 一键部署 Steam 游戏服务器,支持自定义 AppID 与直链部署,"
      L"部署后可导入服务器管理统一启停、看终端与监控。",
    },
    { L"console", TourTargetKind::NavItem, L"", L"监控",
      L"所有服务器的控制台、资源占用与错误日志分析集中在这里,"
      L"崩溃堆栈与常见报错会自动给出中文解释和修复建议。",
    },
    { L"tasks", TourTargetKind::NavItem, L"", L"任务中心",
      L"所有服务器的后台任务(下载 / 安装 / 部署)与计划任务集中在这里:"
      L"实时查看进行中的任务进度与已执行记录,计划任务显示下次执行时间,"
      L"可一键删除,或点击「修改」跳到对应服务器的「计划任务」页编辑(定时重启、"
      L"定时备份、定时公告都在那里配置)。",
    },
    { L"cloud", TourTargetKind::NavItem, L"", L"云存档",
      // 引导文案必须与真实能力一致(SPEC §17.1:登录已迁到系统浏览器;应用内**没有**
      // 任何发短信的入口)⇒ 这里不能再写"用手机号 + 短信验证码登录"(那是在教一个
      // 本版本不存在的能力)。
      // 按钮名同理必须与页面一致:云存档页的主按钮是「登录 / 注册」(站点没有独立的
      // /register 路由,登录即注册),所以这里不能再写旧名「用浏览器登录」。
      L"把服务器存档备份到云端:点「登录 / 注册」后会在系统浏览器里打开登录页(在那里输入"
      L"手机号与短信验证码),完成后自动回到应用,可以查看云端备份并恢复 / 改名 / 删除,"
      L"也可以勾选服务器与备份内容后「立即上传」;自动备份日程(每日时间 / 间隔 / 保留份数)在"
      L"设置页的「云存档」分组里配置。服务器概览页的「上传到云」按钮可一键备份当前服务器。",
    },
    { L"", TourTargetKind::SettingsItem, L"", L"设置",
      L"设置页汇总了服务器、下载、终端、Steam、AI、MCP、主题与更新等所有全局选项。"
      L"接下来会逐个分组介绍,最后一项是「关于」(检查更新就在这里)。任何时候都可以点「跳过教程」。",
    },
    { L"", TourTargetKind::SettingsHeader, L"服务器设置", L"服务器设置",
      L"全局服务器行为:自动运行上次服务器、自动启动指定服务器(勾选随软件启动的服务器)、"
      L"自动同意 Mojang EULA(自动开服必需)、停止时发送 stop 而非强杀、崩溃后自动重启,"
      L"以及开服目录(所有服务器文件的根目录,默认 Servers 文件夹)。",
    },
    { L"", TourTargetKind::SettingsHeader, L"整合包转换", L"整合包转换",
      L"整合包导入时使用:CurseForge API Key(转换 CurseForge 整合包必需,在 curseforge.com 控制台免费申请)、"
      L"BMCLAPI 镜像开关,以及 4 种客户端模组过滤策略(哈希+Modrinth / Mixin 分析 / MCmod / 社区数据库),"
      L"过滤掉客户端专用模组,只保留服务端需要的;社区数据库 URL 留空则禁用该项。",
    },
    { L"", TourTargetKind::SettingsHeader, L"新建服务器设置", L"新建服务器设置",
      L"新建服务器页的默认行为:默认新建服务器类型(Default 简洁 / Noob 新手 / Extended 进阶 / Import 导入)、"
      L"仅保存全局服务器配置(所有服务器共用一套 Java/内存设置)、退出时清空新建配置。",
    },
    { L"", TourTargetKind::SettingsHeader, L"下载设置", L"下载设置",
      L"下载中心的行为:下载源(创云镜像 / FastMirror)、"
      L"BMCLAPI 镜像加速开关(核心 / Forge / NeoForge 可分别控制)、下载线程数、强制并行下载、"
      L"同名文件处理方式(询问 / 覆盖 / 停止)。",
    },
    { L"", TourTargetKind::SettingsHeader, L"终端设置", L"终端设置",
      L"服务器终端的行为:输出解码与输入编码(utf-8 / GB18030 / ansi,乱码时切换)、"
      L"快捷菜单(点按常用命令)、停止服务器时清空终端。",
    },
    { L"", TourTargetKind::SettingsHeader, L"Steam 设置", L"Steam 设置",
      L"SteamGridDB API Key:在 steamgriddb.com 免费注册后申请,用于自动下载游戏图标;"
      L"留空则跳过图标下载,不影响开服功能。",
    },
    { L"", TourTargetKind::SettingsHeader, L"MCP 服务", L"MCP 服务",
      L"MCP(模型上下文协议)本地服务:开启后向 AI 客户端提供核心查询/下载、Java 检测/安装、"
      L"服务器创建/启停、插件模组推荐与安装等工具;HTTP 端口默认 8700,"
      L"也支持命令行模式 CCGSL.exe --mcp-stdio。开关或端口修改后需重启软件生效。",
    },
    { L"", TourTargetKind::SettingsHeader, L"AI 服务器助手", L"AI 服务器助手",
      L"AI 开服与服务器日志分析的共用配置:官方 AI 登录 CCGSL 通行证后自动开通"
      L"(每位用户赠送试用额度),这里可管理官方条款的接受状态;高级用户也可切换为自有 OpenAI 兼容服务"
      L"(DeepSeek 官方、阿里百炼、硅基流动等),填写 API 地址、模型名与 API Key 并点"
      L"「测试连接」验证后生效。配置完成后,AI 对话即可调用本机全部工具"
      L"(开服 / 装模组 / 查日志 / 改配置),服务器窗口「错误分析」页可一键让助手"
      L"自动读取并分析日志;Key 只保存在本机配置文件中。",
    },
    { L"", TourTargetKind::SettingsHeader, L"程序设置", L"程序设置",
      L"软件本身的设置:主题模式(浅色 / 深色 / 跟随系统)、开机自启(开机后自动运行 CCGSL)、"
      L"开发模式(开启后输出详细日志,排查问题时打开)、界面语言(简体中文 / English)。",
    },
    { L"", TourTargetKind::SettingsHeader, L"关于", L"关于",
      L"版本信息与开源致谢,以及「检查更新 / 立即更新」:从 Gitee 获取最新版本并增量更新,"
      L"不会改动你的服务器、配置与 AI 设置;还有打开日志文件夹与系统报告(排查问题用)。"
      L"教程到此结束,祝你开服愉快!",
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
