/*
 * CCGSL - 商店风卡片与骨架屏工具。
 *  - styleCard: 圆角 + ThemeShadow 阴影 + 悬停上浮/阴影加深(微软商店风)。
 *  - skeleton*: 骨架式加载占位(脉冲呼吸动画),异步加载期间替代真实卡片。
 */
#pragma once

#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.UI.h>

#include "AppBus.h"
#include "DialogUtils.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerProcess.h"

#include <cstdint>
#include <string>
#include <functional>
#include <string_view>
#include <vector>

// F-378:按变更轴分出去的两块(状态弹窗 / AI 条款门)。这里**包含**回来——
// 既有 29 个消费者一行都不用改;想改条款文案或进度弹窗的人只需要打开
// AiTerms.h / StatusDialogs.h,不必在卡片样式里找。
#include "ui/AiTerms.h"
#include "ui/StatusDialogs.h"

namespace ccgsl::ui {

// 从迷你语言(仅 M/L/C/Z,绝对坐标,贝塞尔化后无圆弧)构建 PathGeometry。
// 用于代码侧构造矢量图标,绕开 XAML 编译器的几何解析。
// 填充规则 EvenOdd(与 SVG 孔洞语义一致)。
// scale: 坐标缩放(源数据为 1024 视图盒;PathIcon 不自动拉伸几何,
// 必须按图标像素尺寸缩放,否则 1024 坐标在 36px 视口内全在界外 = 空白)。
winrt::Microsoft::UI::Xaml::Media::Geometry iconGeometry(std::wstring_view miniLang, double scale);

// Steam 图标几何(原始 SVG 圆弧经标准近似转换为贝塞尔,形状逐像素
// 与原始 SVG 一致)。size 为图标目标像素尺寸。
winrt::Microsoft::UI::Xaml::Media::Geometry steamIconGeometry(double size);

// MC 草方块图标几何(外框 + 草块)。size 为图标目标像素尺寸。
winrt::Microsoft::UI::Xaml::Media::Geometry mcIconGeometry(double size);

// AI 思考火花图标几何(用户提供 SVG,圆弧已转纯三次贝塞尔)。size 为图标目标像素尺寸。
winrt::Microsoft::UI::Xaml::Media::Geometry aiThinkingIconGeometry(double size);

// 解码落地前的「存活判定」(在 UI 线程求值;空 = 不判)。
//
// 为什么这个参数是必须的(不是可选优化):
//   bitmapFromBytes 的解码是**异步**的 —— WriteBytes → StoreAsync().Completed
//   → AppBus::dispatch →(UI 线程)SetSourceAsync。发起解码的页面在这一串里
//   随时可能被导航切走(ContentFrame 换页 ⇒ 旧页析构)。此时再让 XAML 去处理
//   那张 BitmapImage,WinUI 会在 Microsoft.UI.Xaml.dll 内部抛
//   E_UNEXPECTED(0x8000FFFF)并**直接 fail-fast**(0xC000027B):绕过 VEH /
//   未处理异常过滤器 / XAML UnhandledException ⇒ 用户看到的是「点快一点就
//   整个消失,没有弹窗、没有崩溃报告」。
//   实测调用链(全量 dump 还原):AppBus Tick → runUiAction → bitmapFromBytes
//   的 Completed lambda → decodeIntoBitmap → BitmapImage::SetSourceAsync →
//   Microsoft.UI.Xaml.dll。
//   ⇒ 谁发起解码,谁必须给一个"我还活着吗"的判定,并在**紧挨 SetSourceAsync
//   之前**再求值一次(中间隔着线程切换,注册那一刻的结论会过期)。
using DecodeAliveGate = std::function<bool()>;

// 一次解码的「来源标签」——回答"崩的是**哪个调用点的哪张图**"。
//
// 为什么必须显式传:失败点在 XAML 内部(Microsoft.UI.Xaml.dll,符号化后只有
// 一个我们自己的帧 decodeIntoBitmap),而本仓有十几个图片入口(核心卡片/已下载
// 卡片/版本对话框/Java logo/模组图标/Steam 卡片/服务器图标/主窗口 logo…)。
// 崩溃又是**概率性**的(单次运行一两成),不做标签就只能一轮一轮地猜。
// 有了标签,崩前最后几行直接读出 (site, detail)。
//
//   site:   调用点身份,人头可读。约定写成 "<源文件名> <函数/位置>"。
//   detail: 这张图的身份(本地图片文件名 / 核心名 / 图标 URL);可为空。
//   enc:    **真实字节编码**(按魔数判定:webp/png/jpeg/gif/ico/bmp/unknown),
//           不是 URL 后缀。为什么必须分开记:模组页图标的 URL 是
//           `xxxx_96.webp`,而缓存/网络回来的字节**未必**是 WebP;w37 的
//           "把缓存里的 WebP 换成 PNG"判别实验就是因为只记 URL 后缀而作废
//           (应用在跑的过程中又把真 WebP 下载回来,日志里分不出)。
//           有了 enc,"这一轮到底有没有 WebP 真的进 XAML"才是可判定的。
struct DecodeSource {
    const char* site = "?";
    std::string detail;
    std::string enc;
};

// 图片字节的真实编码(魔数判定,与 CCGSLIconCache::looksLikeImageData 同一套
// 签名;那里只回答"是不是图片",这里回答"是哪种图片")。永不抛异常。
const char* decodeByteKind(const std::vector<uint8_t>& bytes);

// 从路径取文件名(填 DecodeSource::detail 用):两种分隔符都认,不抛异常。
inline std::string decodeFileBaseName(const std::string& path)
{
    const size_t p = path.find_last_of("\\/");
    return p == std::string::npos ? path : path.substr(p + 1);
}

// 从内存字节异步解码 BitmapImage(字节来自 CCGSLIconCache)。
// decodePixelWidth>0 时先设置解码宽度再解码,节省内存。
// 解码在后台完成,不阻塞 UI 线程;完成后经 AppBus 切回 UI 线程回调
// onDone(ok)。返回值立即可用(先挂空图,解码完成后自动显示)。
// alive:见 DecodeAliveGate;判为"已死"时既不碰这张图,也不回调 onDone。
// src:见 DecodeSource。reqSeq:内部用——bitmapFromLocalFile 已经分配过序号时
//      把它传下来,好让"读盘/发起/落地/回调"四行共用同一个 seq。
winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage bitmapFromBytes(
    const std::vector<uint8_t>& bytes, int decodePixelWidth = 0,
    std::function<void(bool ok)> onDone = {}, DecodeAliveGate alive = {},
    DecodeSource src = {}, unsigned long long reqSeq = 0);

// 本地图片文件(UTF-8 路径)→ BitmapImage:**宽路径读盘 + 内存流解码**。
// 读盘失败或不是图片数据时返回 false 且不修改 out(调用方保持占位)。
//
// 为什么不用 file:// URI(本仓唯一的本地图片入口):
//   把本地路径编成 file:///…%E4%B8%AD… 交给 BitmapImage.UriSource 时,
//   URI 层解百分号编码用的是**系统 ANSI 码页**:目录名含非 ASCII 字符
//   (中文/emoji)时解出来是乱码路径 ⇒ 图片静默不显示(不抛异常、不报错,
//   BitmapImage 只是永远没有内容)。纯 ASCII 目录(含空格)看不出问题 ——
//   实测:空格目录正常、中文目录三张核心卡片图标全空。
// 本函数把"路径 → 字节"这一步留在我们自己手里(_wfopen_s 宽路径),
// 交给 XAML 的只有内存字节 ⇒ 路径里有什么字符都不影响。
bool bitmapFromLocalFile(const std::string& utf8Path, int decodePixelWidth,
                         winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage& out,
                         std::function<void(bool ok)> onDone = {},
                         DecodeAliveGate alive = {}, DecodeSource src = {});

// 页面侧的存活判定桥(单一实现):把 get_weak() **在注册时**取到的弱引用
// 变成一个可在延迟回调里安全求值的判定,免得每个调用点各写一遍
// (在延迟回调里用裸 this 现取弱引用是本仓明令禁止的写法)。
// TPageImpl = 实现类型(即 get_weak() 的返回类型),必须提供 uiAlive()。
template <typename TPageImpl>
inline DecodeAliveGate pageAliveGate(const winrt::weak_ref<TPageImpl>& weak)
{
    return [weak]() {
        const auto strong = weak.get();
        return strong && strong->uiAlive();
    };
}

// 给代码构建的卡片加上商店风交互:
//  - ThemeShadow 阴影(接收者为页面根元素,须是卡片的祖先容器)
//  - 悬停时上浮 + 阴影加深,按下时轻微下沉
//  - accentUnderline: 悬停时卡片底部淡入一条强调色横线(WinUI 3 搜索框风)
void styleCard(winrt::Microsoft::UI::Xaml::Controls::Border& card,
               winrt::Microsoft::UI::Xaml::FrameworkElement const& shadowReceiver,
               bool hoverLift = true,
               bool accentUnderline = false);

// 扁平卡片:只做圆角 + 主题底色 + 描边 + 内边距(微软商店风)。
//
// 刻意**不**建 RenderTransform / TransformGroup / Storyboard / 指针事件处理器 /
// ThemeShadow —— 那种做法每张卡要建一个变换组、8 个 Storyboard 和 4 个事件
// 处理器,一次建 30 张卡等于给"视觉树 + 合成器"叠加一个数量级的负担,建卡后会在
// XAML 内部 fail-fast(0xC000027B,无弹窗闪退)。
// 悬停反馈保留,但**只换颜色**(底色变浅 + 描边转强调色),不建任何变换/
// 动画对象 —— 商店卡片的悬浮感主要就是颜色变化,框架的项容器也是这么做的。
void styleCardFlat(winrt::Microsoft::UI::Xaml::Controls::Border& card,
                   bool hoverHighlight = true);

// 骨架屏占位块(灰色圆角 + 脉冲动画)。
winrt::Microsoft::UI::Xaml::FrameworkElement skeletonBlock(double width, double height, double radius = 6);

// 骨架卡片(与服务器/游戏卡片同尺寸的占位)。
winrt::Microsoft::UI::Xaml::FrameworkElement skeletonCard(double width = 430, double height = 150);

// 游戏卡片形状的骨架(大图区 + 两行文字)。
winrt::Microsoft::UI::Xaml::FrameworkElement skeletonGameCard(double width = 320, double height = 280);

// 一列 N 张骨架卡片(横向换行由容器的 ItemsWrapGrid 决定)。
winrt::Microsoft::UI::Xaml::Controls::StackPanel skeletonList(int count, double width = 430, double height = 150);

// 页面切换入场动画:轻微左移淡入(微软商店风)。元素必须已挂载。
void animatePageEntrance(winrt::Microsoft::UI::Xaml::FrameworkElement const& element);

// 徽章组件(单一实现:服务器管理卡片与 Steam 部署卡片共用):
// 小圆角标签,背景 0x22 透明度、前景不透明。
inline void appendBadge(const winrt::Microsoft::UI::Xaml::Controls::StackPanel& badges,
                        const std::wstring& text, uint8_t r, uint8_t g, uint8_t b)
{
    winrt::Microsoft::UI::Xaml::Controls::Border badge;
    badge.CornerRadius(winrt::Microsoft::UI::Xaml::CornerRadiusHelper::FromUniformRadius(4));
    badge.Padding(winrt::Microsoft::UI::Xaml::ThicknessHelper::FromLengths(6, 2, 6, 2));
    winrt::Microsoft::UI::Xaml::Media::SolidColorBrush bg;
    bg.Color(winrt::Windows::UI::Color{ 0x22, r, g, b });
    badge.Background(bg);
    winrt::Microsoft::UI::Xaml::Controls::TextBlock t;
    t.Text(winrt::hstring(text));
    t.FontSize(11);
    winrt::Microsoft::UI::Xaml::Media::SolidColorBrush fg;
    fg.Color(winrt::Windows::UI::Color{ 0xFF, r, g, b });
    t.Foreground(fg);
    badge.Child(t);
    badges.Children().Append(badge);
}

// Egg 变量编辑行(单一实现:Steam 部署对话框与服务器设置页共用):
// 名称(缺省用 env)、描述、编辑框(user_editable 决定只读;varValues 提供
// 已存值时优先于默认值)。editor/env 回填到传入 vector,行由调用方挂载。
inline winrt::Microsoft::UI::Xaml::Controls::StackPanel makeEggVarRow(
    const nlohmann::json& v, const std::string& env, const nlohmann::json& varValues,
    std::vector<winrt::Microsoft::UI::Xaml::Controls::TextBox>& editors,
    std::vector<std::string>& envNames)
{
    bool editable = true;
    if (v.contains("user_editable") && v["user_editable"].is_boolean()) {
        editable = v["user_editable"].get<bool>();
    }
    winrt::Microsoft::UI::Xaml::Controls::StackPanel row;
    row.Spacing(4);
    winrt::Microsoft::UI::Xaml::Controls::TextBlock label;
    const std::string name = ccgsl::jget(v, "name", std::string());
    const std::string desc = ccgsl::jget(v, "description", std::string());
    // 旧 Soldat Egg 把只读的 Steam 应用 ID 错标为「添加IP」。
    const bool mislabeledAppId = !editable && env == "SRCDS_APPID"
        && name == "添加IP" && desc == "Steam 应用 ID";
    label.Text(mislabeledAppId ? ccgsl::tr(L"Steam 应用 ID")
                             : winrt::hstring(ccgsl::utf8ToWide(name.empty() ? env : name)));
    label.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
    row.Children().Append(label);
    if (!desc.empty() && !mislabeledAppId) {
        winrt::Microsoft::UI::Xaml::Controls::TextBlock descTb;
        descTb.Text(winrt::hstring(ccgsl::utf8ToWide(desc)));
        descTb.FontSize(11);
        descTb.Opacity(0.65);
        descTb.TextWrapping(winrt::Microsoft::UI::Xaml::TextWrapping::Wrap);
        row.Children().Append(descTb);
    }
    winrt::Microsoft::UI::Xaml::Controls::TextBox editor;
    const std::string current = varValues.is_object() && varValues.contains(env)
                                    && varValues[env].is_string()
                                    ? varValues[env].get<std::string>()
                                    : ccgsl::jget(v, "default_value", std::string());
    editor.Text(winrt::hstring(ccgsl::utf8ToWide(current)));
    if (!editable) {
        editor.IsReadOnly(true);
        editor.Opacity(0.6);
    }
    row.Children().Append(editor);
    editors.push_back(editor);
    envNames.push_back(env);
    return row;
}

// 启动服务器后台任务(单一实现:服务器管理页与 Steam 页共用):
// 后台线程 startServer,失败回 UI 线程弹「无法启动」错误框(页面已销毁
// 时走全局弹窗);成功回调 onStarted(UI 线程,可为空)。
// errPrefix 区分页面的日志措辞(「启动服务器」/「启动 Steam 服务器」)。
template <typename TPage>
inline void startServerWorker(
    const std::string& name, const std::string& errPrefix,
    const winrt::weak_ref<TPage>& weak,
    const std::function<void()>& onStarted)
{
    ccgsl::AppBus::instance().runWorker([weak, name, errPrefix, onStarted]() {
        std::string err;
        try {
            err = ccgsl::CCGSLServerProcess::instance().startServer(name);
        } catch (const std::exception& e) {
            err = errPrefix + "异常: " + std::string(e.what());
        } catch (...) {
            err = errPrefix + "未知异常";
        }
        if (err.empty()) {
            if (onStarted) {
                ccgsl::AppBus::instance().dispatch([weak, onStarted]() {
                    if (weak.get()) {
                        onStarted();
                    }
                });
            }
            return; // 状态监听器会自动刷新卡片为「运行中」
        }
        CCGSL_LOG_WARNING(errPrefix + "失败: " + err);
        ccgsl::AppBus::instance().dispatch([weak, err]() {
            if (const auto strong = weak.get()) {
                winrt::Microsoft::UI::Xaml::Controls::ContentDialog dlg;
                ccgsl::ui::applyDialogTheme(dlg);
                dlg.Title(winrt::box_value(ccgsl::tr(L"无法启动")));
                dlg.Content(winrt::box_value(winrt::hstring(ccgsl::utf8ToWide(err))));
                dlg.CloseButtonText(ccgsl::tr(L"知道了"));
                dlg.XamlRoot(strong->XamlRoot());
                ccgsl::ui::applyDialogTheme(dlg);
                ccgsl::ui::showDialogTotal(dlg);
            } else {
                ccgsl::AppBus::instance().showGlobalDialog(L"无法启动", ccgsl::utf8ToWide(err));
            }
        });
    });
}

} // namespace ccgsl::ui
