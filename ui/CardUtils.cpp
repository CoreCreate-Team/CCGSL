#include "pch.h"
#include "CardUtils.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLIconCache.h"
#include "core/CCGSLLocalAgent.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLModpackConverter.h"
#include "core/CCGSLProbe.h"
#include "core/CCGSLSteamService.h"
#include "ui/AppBus.h"
#include "ui/CardUtilsDecodePolicy.h"
#include "ui/DecodeQueueStats.h"
#include "ui/DialogUtils.h"

#include <winrt/Microsoft.UI.Composition.h>
#include <mutex>
#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Windows.UI.h>

#include <chrono>
#include <set>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Hosting;
using namespace Microsoft::UI::Xaml::Media;
using namespace Microsoft::UI::Xaml::Media::Animation;
using namespace Microsoft::UI::Xaml::Shapes;

namespace ccgsl::ui {

#include "CardUtilsIcons.h"
#include "CardUtilsStyle.h"

winrt::Microsoft::UI::Xaml::Media::Geometry iconGeometry(std::wstring_view miniLang, double scale)
{
    PathParser ps;
    ps.miniLang = miniLang;
    ps.scale = scale;
    while (ps.i < ps.miniLang.size()) {
        pathSkip(ps);
        if (ps.i >= ps.miniLang.size()) {
            break;
        }
        const wchar_t cmd = ps.miniLang[ps.i++];
        const bool rel = (cmd >= L'a' && cmd <= L'z');
        const wchar_t up = rel ? static_cast<wchar_t>(cmd - 32) : cmd;
        applyPathCommand(ps, up, rel);
    }
    if (ps.hasFig) {
        ps.geo.Figures().Append(ps.fig);
    }
    ps.geo.FillRule(FillRule::EvenOdd);
    return ps.geo;
}

winrt::Microsoft::UI::Xaml::Media::Geometry steamIconGeometry(double size)
{
    return iconGeometry(kSteamData, size / 1024.0);
}

winrt::Microsoft::UI::Xaml::Media::Geometry mcIconGeometry(double size)
{
    // 外框 + 草块两条子路径合并;EvenOdd 填充规则挖出外框内孔。
    std::wstring combined(kMcFrameData);
    combined += L" ";
    combined.append(kMcGrassData);
    return iconGeometry(combined, size / 1024.0);
}

winrt::Microsoft::UI::Xaml::Media::Geometry aiThinkingIconGeometry(double size)
{
    return iconGeometry(kAiThinkingData, size / 1024.0);
}

void styleCard(Border& card, FrameworkElement const& shadowReceiver, bool hoverLift, bool accentUnderline)
{
    // 取证埋点:单张卡片的样式构建(每卡片一次,高频点:只在离开时记一行)。
    ProbeScope probeStyleCard("ui styleCardFlat(卡片样式)", true);
    try {
        Border underline = nullptr;
        Storyboard lineIn = nullptr;
        Storyboard lineOut = nullptr;
        // 卡片阴影(ThemeShadow + Z 位移)**默认关闭**,可用 Software/cardShadow=true 打开。
        //
        // 默认关闭的原因(生产环境崩溃特征:1.0.0.139 / 1.0.0.146,AMD 8845H 集显
        // + WinUI 1.8):批量创建带阴影的卡片会让进程 fail-fast —— 事件日志
        // 0xC000027B、故障模块 Microsoft.UI.Xaml.dll、WER P7=8000ffff(E_UNEXPECTED),
        // last-stage.log 停在 "download BuildCoreCards done":卡片批量建完、
        // XAML 开始布局渲染它们时炸在框架内部(绕过 VEH/过滤器 → 没有弹窗)。
        // 把阴影推迟到 Loaded 之后只降低概率,不能消除;默认不挂阴影的代价只是
        // 观感上少一层投影,换掉一整类静默闪退。
        // 想要投影的用户可在设置里打开(设置页「卡片阴影」)。
        const bool shadowOn = ccgsl::CCGSLConfigManager::instance().boolValue(
            "Software", "cardShadow", false);
        // 卡片特效总开关(Software/cardFx,默认开):关掉后卡片退化为普通圆角
        // 面板 —— 不建变换组、不建 8 个 Storyboard、不挂指针事件处理器。
        // 用途:排查"点核心下载后 XAML 内部 fail-fast(0xC000027B)"到底出在
        // 哪一层(视觉树改动量 / 动画对象 / 合成器),同时作为极端规避手段。
        const bool fxOn = ccgsl::CCGSLConfigManager::instance().boolValue(
            "Software", "cardFx", true);
        if (!fxOn) {
            return;
        }
        if (shadowOn
            && applyCardShadow(card, shadowReceiver, hoverLift, accentUnderline,
                               underline, lineIn, lineOut)) {
            attachCardAnimations(card, underline, lineIn, lineOut);
        }
    } catch (const winrt::hresult_error& e) {
        try {
            CCGSL_LOG_WARNING("styleCard failed (hr): " + winrt::to_string(e.message()));
        } catch (...) {
        }
    } catch (...) {
        try {
            CCGSL_LOG_WARNING("styleCard failed: unknown");
        } catch (...) {
        }
    }
}

void styleCardFlat(Border& card, bool hoverHighlight)
{
    try {
        // 扁平卡片(微软商店风):圆角 + 主题底色 + 描边 + 内边距。
        const auto normalBg = themeBrush(L"CardBackgroundFillColorDefaultBrush", kFallbackCardBg);
        const auto hoverBg = themeBrush(L"CardBackgroundFillColorSecondaryBrush", kFallbackCardBgAlt);
        const auto normalBorder = themeBrush(L"CardStrokeColorDefaultBrush", kFallbackCardStroke);
        const auto hoverBorder = themeBrush(L"AccentFillColorDefaultBrush", 0x005FB8);
        card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
        card.Background(normalBg);
        card.BorderThickness(ThicknessHelper::FromUniformLength(1));
        card.BorderBrush(normalBorder);
        card.Padding(ThicknessHelper::FromLengths(14, 12, 14, 12));

        if (!hoverHighlight) {
            return;
        }
        // 悬停反馈**只换颜色**:底色变浅、描边转强调色。
        // 商店卡片的悬浮感主要就是这两处变化(框架的项容器也是这么实现的)。
        // 不建 RenderTransform + 8 个 Storyboard + 4 个指针处理器(含
        // DispatcherQueueTimer)+ ThemeShadow:一次构建几十张卡就是几百个动画
        // 对象压给合成器,与本机 XAML 内部 fail-fast(0xC000027B,无弹窗闪退)
        // 强相关。这里保留观感,去掉那类对象。
        card.PointerEntered([card, hoverBg, hoverBorder](auto&&, auto&&) {
            try {
                card.Background(hoverBg);
                card.BorderBrush(hoverBorder);
            } catch (...) {
            }
        });
        card.PointerExited([card, normalBg, normalBorder](auto&&, auto&&) {
            try {
                card.Background(normalBg);
                card.BorderBrush(normalBorder);
            } catch (...) {
            }
        });
    } catch (...) {
        // 样式失败只影响观感,绝不让异常逃出去。
    }
}

FrameworkElement skeletonBlock(double width, double height, double radius)
{
    Border block;
    block.Width(width);
    block.Height(height);
    block.CornerRadius(CornerRadiusHelper::FromUniformRadius(radius));
    block.Background(skeletonBrush());
    return block;
}

const char* decodeByteKind(const std::vector<uint8_t>& bytes)
{
    const uint8_t* p = bytes.data();
    const size_t n = bytes.size();
    if (p == nullptr || n < 8) {
        return "unknown";
    }
    // WebP = RIFF 容器 + "WEBP" 四字符码(注意:RIFF 也可能是 WAV/AVI,
    // 所以必须看偏移 8 的码,不能只看 "RIFF")。
    if (p[0] == 'R' && p[1] == 'I' && p[2] == 'F' && p[3] == 'F' && n >= 12
        && p[8] == 'W' && p[9] == 'E' && p[10] == 'B' && p[11] == 'P') {
        return "webp";
    }
    if (p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') {
        return "png";
    }
    if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) {
        return "jpeg";
    }
    if (p[0] == 'G' && p[1] == 'I' && p[2] == 'F' && p[3] == '8') {
        return "gif";
    }
    if (p[0] == 0x00 && p[1] == 0x00 && p[2] == 0x01 && p[3] == 0x00) {
        return "ico";
    }
    if (p[0] == 'B' && p[1] == 'M') {
        return "bmp";
    }
    return "unknown";
}

winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage bitmapFromBytes(
    const std::vector<uint8_t>& bytes, int decodePixelWidth,
    std::function<void(bool ok)> onDone, DecodeAliveGate alive,
    DecodeSource src, unsigned long long reqSeq)
{
    // 真实字节编码:在写任何一行溯源之前定下来 ⇒ START/STORE/DISPATCH/LAND/
    // LANDOK/DONE/FIN **全部**带同一份 enc(见 CardUtils.h 的 DecodeSource)。
    src.enc = ccgsl::ui::decodeByteKind(bytes);
    // 使用 SetSourceAsync 异步解码:解码在 WIC 后台线程完成,不阻塞
    // UI 线程;完成后经 AppBus 切回 UI 线程回调 onDone。
    // 溯源:本次解码一个序号,后面读盘/发起/落地/回调四行都带它(见 CardUtilsIcons.h)。
    const unsigned long long seq = reqSeq != 0 ? reqSeq : ccgsl::ui::nextDecodeSeq();
    // 惰性回收上一批已完成的在飞解码(见 CardUtilsIcons.h 的 InFlightDecode):
    // 只有这里会析构 BitmapImage/IAsyncAction —— 绝不在完成回调内部做。
    ccgsl::ui::reapInFlight();
    winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp;
    if (decodePixelWidth > 0) {
        bmp.DecodePixelWidth(decodePixelWidth);
    }
    ccgsl::ui::decodeTrace(seq, "START", src,
                           "bytes=" + std::to_string(bytes.size())
                               + " w=" + std::to_string(decodePixelWidth));
    // 图标字节上限(4MB):异常大的"图片"直接放弃,避免 WIC 解码
    // 消耗过量内存与时间(图标实际只占几十 KB)。
    if (bytes.size() > 4 * 1024 * 1024) {
        ccgsl::ui::decodeTrace(seq, "SKIP", src, "reason=too-big");
        if (onDone) {
            onDone(false);
        }
        return bmp;
    }
    // 空/非图片字节(网络失败被误存、HTML 错误页等)直接失败,
    // 避免 WIC 解码告警(0x88982F50)与无效缓存内容反复告警。
    if (!ccgsl::CCGSLIconCache::looksLikeImageData(bytes)) {
        ccgsl::ui::decodeTrace(seq, "SKIP", src, "reason=not-image");
        if (onDone) {
            onDone(false);
        }
        return bmp;
    }
    // 发起侧已经不可用(页面在"卡片建到一半"时就被切走)时连解码都不必启动:
    // 后面 SetSourceAsync 无论如何都要被 alive 挡掉,提前收手省掉一次
    // StoreAsync + 派发,也避免给已经积压的 UI 队列再添一条。
    if (alive && !alive()) {
        ccgsl::ui::decodeTrace(seq, "SKIP", src, "reason=dead-at-start");
        if (onDone) {
            onDone(false);
        }
        return bmp;
    }
    winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream;
    winrt::Windows::Storage::Streams::DataWriter writer(stream);
    writer.WriteBytes(bytes);
    // 并发队列的"顺手推一格":万一只在飞的那一个解码迟迟不回来(停滞保护
    // kDecodeStallMs 让它不再计入在飞),队列也不能永远没人推。
    // 只在有派发器时排(没有派发器的早期路径不是 UI 线程,不该在这里碰 XAML)。
    if (ccgsl::ui::pendingDecodeCount() > 0 && ccgsl::AppBus::instance().hasDispatcher()) {
        ccgsl::AppBus::instance().dispatch([]() { ccgsl::ui::pumpPendingDecodes(); });
    }
    ccgsl::ui::decodeTrace(seq, "STORE", src, "StoreAsync issued");
    // 排队策略要按图片字节数记账 —— 只捕获长度,不把整份向量拷进 lambda。
    const size_t byteCount = bytes.size();
    writer.StoreAsync().Completed([stream, writer, bmp, onDone, alive, seq, src, byteCount](auto&&, auto&&) {
        AppBus::instance().dispatch([stream, writer, bmp, onDone, alive, seq, src, byteCount]() {
            writer.DetachStream();
            ccgsl::ui::decodeTrace(seq, "DISPATCH", src, "back on UI thread, about to land");
            // 落地排队(规则见 ui/CardUtilsDecodePolicy.h;数字见 CardUtilsIcons.h):
            //   槽位空闲且没人排队 ⇒ 直接落地;
            //   超额 ⇒ 进待办;待办满 ⇒ 进"有界等待"暂存;
            //   两级都满 / 超字节预算 / 等待超时 ⇒ **放弃这一次**(onDone(false)),
            //   任何情况都不再旁路并发闸门(改前那一支是 18/18 个闪退现场的肇事路径)。
            // 排队的 bmp 就是返回给调用方的那个对象 ⇒ 图到位后调用方的 Image 自动显示。
            if (ccgsl::ui::effectiveInFlightSize() >= ccgsl::ui::kMaxConcurrentDecodes) {
                const ccgsl::ui::DecodeQueueOutcome outcome = ccgsl::ui::enqueuePendingDecode(
                    seq, bmp, stream, onDone, alive, src, byteCount);
                if (outcome == ccgsl::ui::DecodeQueueOutcome::Queued) {
                    ccgsl::ui::decodeTrace(seq, "QUEUE", src,
                                           "over concurrency cap, queued (pending="
                                               + std::to_string(ccgsl::ui::pendingDecodeCount())
                                               + " bytes=" + std::to_string(byteCount) + ")");
                    return;
                }
                if (outcome == ccgsl::ui::DecodeQueueOutcome::Waiting) {
                    ccgsl::ui::decodeTrace(seq, "WAITQ", src,
                                           "pending queue full, waiting for a slot (waiting="
                                               + std::to_string(ccgsl::ui::pendingDecodeCount())
                                               + " bytes=" + std::to_string(byteCount) + ")");
                    return;
                }
                if (outcome == ccgsl::ui::DecodeQueueOutcome::NoRoom) {
                    ccgsl::ui::decodeTrace(seq, "DROPQ", src,
                                           "no room (pending+waiting full or over byte budget),"
                                           " decode abandoned (no bypass)");
                    ccgsl::ui::finishBitmapDecode(onDone, false, alive, seq, src);
                    return;
                }
                // StartNow:策略判定此刻槽位空闲(理论上走不到这里,因为上面刚判过)——
                // 落到下面同一条落地路径,不做旁路。
            }
            decodeIntoBitmap(bmp, stream, onDone, alive, seq, src);
        });
    });
    return bmp;
}

bool bitmapFromLocalFile(const std::string& utf8Path, int decodePixelWidth,
                         winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage& out,
                         std::function<void(bool ok)> onDone, DecodeAliveGate alive,
                         DecodeSource src)
{
    // 本地文件链自己先分配序号:读盘/魔数校验发生在 bitmapFromBytes 之前,
    // 那两步也要能出现在溯源文件里(中文目录下"读不到盘"与"解不出来"是两回事)。
    const unsigned long long seq = ccgsl::ui::nextDecodeSeq();
    ccgsl::ui::decodeTrace(seq, "FSTART", src, "path=" + utf8Path);
    out = winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage{};
    if (utf8Path.empty()) {
        ccgsl::ui::decodeTrace(seq, "FSKIP", src, "reason=empty-path");
        if (onDone) {
            onDone(false);
        }
        return false;
    }
    // 宽路径读盘(ccgsl::readFileEx 内部是 _wfopen_s):路径全程宽字符,
    // 中文/空格/emoji 目录都读得到,不经过 ANSI 代码页。
    std::string bytes;
    if (!ccgsl::readFileEx(utf8Path, bytes) || bytes.empty()) {
        ccgsl::ui::decodeTrace(seq, "FSKIP", src, "reason=read-failed");
        CCGSL_LOG_WARNING("bitmapFromLocalFile: 读盘失败 " + utf8Path);
        if (onDone) {
            onDone(false);
        }
        return false;
    }
    std::vector<uint8_t> buf(bytes.begin(), bytes.end());
    // 真实编码(魔数):读盘之后立刻定下来,FREAD/LAND/... 共用(见 DecodeSource)。
    src.enc = ccgsl::ui::decodeByteKind(buf);
    // 非图片字节(0 字节/被截断/HTML 错误页)不交给 WIC,避免解码告警。
    if (!ccgsl::CCGSLIconCache::looksLikeImageData(buf)) {
        ccgsl::ui::decodeTrace(seq, "FSKIP", src, "reason=not-image");
        CCGSL_LOG_WARNING("bitmapFromLocalFile: 不是图片数据 " + utf8Path);
        if (onDone) {
            onDone(false);
        }
        return false;
    }
    ccgsl::ui::decodeTrace(seq, "FREAD", src, "bytes=" + std::to_string(buf.size()));
    out = bitmapFromBytes(buf, decodePixelWidth, std::move(onDone), std::move(alive),
                          std::move(src), seq);
    return true;
}

FrameworkElement skeletonCard(double width, double height)
{
    Border card;
    card.Width(width > 12 ? width - 12 : width);
    card.Height(height > 12 ? height - 12 : height);
    card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
    card.Background(ccgsl::ui::themeBrush(
        L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackSkeleton));
    card.Padding(ThicknessHelper::FromLengths(16, 14, 16, 14));
    card.Margin(ThicknessHelper::FromLengths(0, 0, 12, 12));

    StackPanel inner;
    inner.Spacing(10);
    inner.Children().Append(skeletonBlock(120, 18, 4));       // 标题行
    inner.Children().Append(skeletonBlock(220, 12, 4));       // 核心名
    inner.Children().Append(skeletonBlock(160, 12, 4));       // 内存
    inner.Children().Append(skeletonBlock(300, 16, 4));       // 动作行
    card.Child(inner);
    return card;
}

// 游戏卡片形状的骨架(大图区 + 两行文字),用于 Steam 游戏列表加载。
FrameworkElement skeletonGameCard(double width, double height)
{
    Border card;
    card.Width(width > 12 ? width - 12 : width);
    card.Height(height > 12 ? height - 12 : height);
    card.CornerRadius(CornerRadiusHelper::FromUniformRadius(8));
    SolidColorBrush bg;
    bg.Color(Windows::UI::Color{ 0xFF, 0xF4, 0xF4, 0xF6 });
    card.Background(bg);
    card.Padding(ThicknessHelper::FromLengths(12, 12, 12, 12));
    card.Margin(ThicknessHelper::FromLengths(0, 0, 12, 12));

    StackPanel inner;
    inner.Spacing(10);
    inner.Children().Append(skeletonBlock(width - 36, height - 100, 6)); // 图片区
    inner.Children().Append(skeletonBlock(width - 80, 16, 4));           // 名称
    inner.Children().Append(skeletonBlock(width - 140, 12, 4));          // 副行
    card.Child(inner);
    return card;
}

StackPanel skeletonList(int count, double width, double height)
{
    StackPanel panel;
    panel.Orientation(Orientation::Vertical);
    for (int i = 0; i < count; ++i) {
        panel.Children().Append(skeletonCard(width, height));
    }
    return panel;
}

namespace {

// 记录"已经挂过卸载回调"的元素(ABI 指针做键):页面会被反复进入,
// 不登记的话同一个元素会累积多个 Unloaded 句柄。
std::mutex& unloadHookMutex()
{
    static std::mutex m;
    return m;
}

std::set<void*>& unloadHooked()
{
    static std::set<void*> s;
    return s;
}

bool hookUnloadOnce(void* key)
{
    std::lock_guard<std::mutex> lock(unloadHookMutex());
    return unloadHooked().insert(key).second;
}

void unhookUnload(void* key)
{
    std::lock_guard<std::mutex> lock(unloadHookMutex());
    unloadHooked().erase(key);
}

}  // namespace

void animatePageEntrance(FrameworkElement const& element)
{
    // 取证埋点:页面入场动画的启动耗时(必须跑在 UI 线程;若这里出现
    // [SLOW] 或卡在这条上不再有 exit,说明动画启动就是当时的卡点)。
    ProbeScope probeAnimate("ui animatePageEntrance(入场动画启动)");
    // 页面切换入场:透明度 0->1 + 自左 24px 滑入。失败静默降级。
    try {
        if (!element.XamlRoot()) {
            return;
        }
        const auto visual = ElementCompositionPreview::GetElementVisual(element);
        if (!visual) {
            return;
        }
        const auto compositor = visual.Compositor();

        const auto fade = compositor.CreateScalarKeyFrameAnimation();
        fade.InsertKeyFrame(0.0f, 0.0f);
        fade.InsertKeyFrame(1.0f, 1.0f);
        fade.Duration(std::chrono::milliseconds(220));
        visual.StartAnimation(L"Opacity", fade);

        const auto slide = compositor.CreateVector3KeyFrameAnimation();
        slide.InsertKeyFrame(0.0f, Windows::Foundation::Numerics::float3{ 24.0f, 0.0f, 0.0f });
        slide.InsertKeyFrame(1.0f, Windows::Foundation::Numerics::float3{ 0.0f, 0.0f, 0.0f });
        slide.Duration(std::chrono::milliseconds(280));
        visual.StartAnimation(L"Translation", slide);

        // 关键:元素离开视觉树时必须先把这两个动画停掉。
        //
        // Composition 动画由合成器持有,元素被切走/销毁后它仍在 tick;下一次
        // XAML 处理该元素(布局/渲染/销毁)就会在框架内部抛 E_UNEXPECTED。
        // 生产环境崩溃特征:异常代码 0xC000027B、故障模块 Microsoft.UI.Xaml.dll、
        // WER P7=8000ffff,而 0xC000027B 是 fail-fast —— 绕过 VEH/未处理异常
        // 过滤器/XAML UnhandledException,用户只看到"软件直接消失、没有弹窗"。
        // 同一份安装的 veh-last.log 里,多次首机会异常的最后阶段正是
        // "ui animatePageEntrance(入场动画启动) enter"。
        //
        // 同一个元素只挂一次卸载回调(页面会被反复进入,避免句柄越积越多)。
        void* key = nullptr;
        try {
            key = reinterpret_cast<void*>(winrt::get_abi(element));
        } catch (...) {
        }
        if (key != nullptr && hookUnloadOnce(key)) {
            element.Unloaded([visual, key](auto&&, auto&&) {
                try {
                    visual.StopAnimation(L"Opacity");
                    visual.StopAnimation(L"Translation");
                } catch (...) {
                }
                unhookUnload(key);
            });
        }
    } catch (...) {
    }
}


} // namespace ccgsl::ui
