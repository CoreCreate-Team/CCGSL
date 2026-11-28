#pragma once

// CardUtils 内部实现细节(仅在 CardUtils.cpp 的 pch.h 与 XAML 头之后、全局 using 之后包含)。

#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Windows.Foundation.h>

#include "core/CCGSLCommon.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLModpackConverter.h"
#include "core/CCGSLProbe.h"
#include "core/CCGSLSteamService.h"
#include "ui/AppBus.h"
#include "ui/DialogUtils.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

namespace {
// ---- 矢量图标几何数据(原始 SVG 路径;Steam 含 q/t 二次曲线与相对
// 命令;MC 外框/草块为贝塞尔化数据)----
// 描边式 Steam 图标(用户提供的 24×24 SVG,stroke-width 2):离线把描边
// 加宽成填充轮廓(GDI+ Widen,圆头/圆角)+ 实心圆轮廓,坐标缩放至
// 1024 视图盒,与其余图标同一套填充渲染管线。
// Steam 图标:用户提供的填充式 SVG(viewBox 0 0 1025 1024,c/s 平滑
// 曲线命令),离线转换为纯三次贝塞尔数据(工具
// tools/convert_steam_filled.ps1),1024 视图盒坐标。
constexpr std::wstring_view kSteamData =
    L"M704.036 288 C704.036 234.976 747.012 192 800.036 192 C853.06 192 896.036 234.976 896.036 288 C896.036 341.024"
    L" 853.06 384 800.036 384 C747.012 384 704.036 341.024 704.036 288 Z L958.436 129.6 C870.948 42.112 729.124 42.1"
    L"12 641.636 129.6 C606.052 165.184 584.964 209.76 578.308 256 L578.308 256 L373.604 566.24 C346.084 567.648 318"
    L".82 574.656 293.636 587.264 L135.748 463.84 C99.204 435.264 46.404 441.728 17.828 478.272 C-10.748 514.816 -4."
    L"284 567.616 32.292 596.192 L188.228 718.08 C171.268 784.864 188.9 858.624 241.156 910.88 C320.068 989.792 448."
    L"004 989.792 526.884 910.88 C575.364 862.4 594.02 795.456 582.948 732.704 L832.004 509.728 C878.244 503.104 922"
    L".82 481.984 958.404 446.4 C1045.892 358.912 1045.892 217.088 958.404 129.632 Z L384.036 902.688 C309.636 902.6"
    L"88 249.348 842.4 249.348 768 C249.348 767.296 249.38 766.592 249.412 765.888 L316.324 818.176 C331.684 830.176"
    L" 349.892 836 368.004 836 C392.964 836 417.668 824.928 434.244 803.712 C462.82 767.168 456.356 714.368 419.812 "
    L"685.792 L356.324 636.16 C365.284 634.272 374.564 633.28 384.1 633.28 C458.5 633.28 518.788 693.568 518.788 767"
    L".968 C518.788 842.368 458.468 902.656 384.1 902.656 Z L800.036 448 C711.684 448 640.036 376.352 640.036 288 C6"
    L"40.036 199.648 711.684 128 800.036 128 C888.388 128 960.036 199.648 960.036 288 C960.036 376.352 888.388 448 8"
    L"00.036 448 Z";

constexpr std::wstring_view kMcFrameData =
    L"M819.2 51.2 C859.937 51.2 899.006 67.383 927.812 96.188 C956.617 124.994 972.8 164.063 972.8 204.8 L972.8 819.2 "
    L"C972.8 859.937 956.617 899.006 927.812 927.812 C899.006 956.617 859.937 972.8 819.2 972.8 L204.8 972.8 "
    L"C164.063 972.8 124.994 956.617 96.188 927.812 C67.383 899.006 51.2 859.937 51.2 819.2 L51.2 204.8 "
    L"C51.2 119.969 119.969 51.2 204.8 51.2 L819.2 51.2 Z "
    L"L819.2 153.6 L204.8 153.6 C178.843 153.603 156.995 173.031 153.958 198.81 L153.6 204.8 L153.6 819.2 "
    L"C153.603 845.157 173.031 867.005 198.81 870.042 L204.8 870.4 L819.2 870.4 C845.157 870.397 867.005 850.969 870.042 825.19 "
    L"L870.4 819.2 L870.4 204.8 C870.397 178.843 850.969 156.995 825.19 153.958 L819.2 153.6 Z";

constexpr std::wstring_view kMcGrassData =
    L"M395.264 256 C402.054 256 408.565 258.697 413.366 263.498 C418.167 268.299 420.864 274.81 420.864 281.6 L420.864 446.464 L420.506 450.458 "
    L"L603.443 450.458 C603.24 449.153 603.137 447.835 603.136 446.515 L603.136 281.6 C603.136 274.81 605.833 268.299 610.634 263.498 "
    L"C615.435 258.697 621.946 256 628.736 256 L793.6 256 C800.39 256 806.901 258.697 811.702 263.498 C816.503 268.299 819.2 274.81 819.2 281.6 "
    L"L819.2 446.464 C819.2 453.254 816.503 459.765 811.702 464.566 C806.901 469.367 800.39 472.064 793.6 472.064 L628.736 472.064 "
    L"C625.951 472.069 623.184 471.619 620.544 470.733 L620.544 544.41 L669.082 544.41 C695.056 544.416 716.91 563.871 719.923 589.67 "
    L"L720.282 595.61 L720.282 768 C720.497 795.268 699.304 817.92 672.082 819.517 C644.861 821.114 621.164 801.096 618.189 773.99 L617.882 768 "
    L"L617.83 731.392 L404.48 731.392 L404.48 768 C404.477 793.957 385.049 815.805 359.27 818.842 L353.28 819.2 "
    L"C327.323 819.197 305.475 799.769 302.438 773.99 L302.08 768 L302.08 595.61 C302.083 569.652 321.511 547.805 347.29 544.768 "
    L"L353.28 544.41 L404.48 544.41 L404.48 470.374 C401.542 471.518 398.417 472.109 395.264 472.115 L230.4 472.115 "
    L"C223.61 472.115 217.099 469.418 212.298 464.617 C207.497 459.816 204.8 453.305 204.8 446.515 L204.8 281.6 "
    L"C204.8 274.81 207.497 268.299 212.298 263.498 C217.099 258.697 223.61 256 230.4 256 L395.264 256 Z";

// AI 思考火花图标(用户提供 SVG,viewBox 1024,含 a 圆弧,已离线转纯三次贝塞尔:
// 工具 tools/convert_ai_think_icon.ps1 + 圆弧手算校验)。
// 注意:每行末尾保留空格,避免相邻字面量拼接时数字粘连。
constexpr std::wstring_view kAiThinkingData =
    L"M480 179.2 C492.8 185.6 505.6 192 512 211.2 L518.4 256 C531.2 320 563.2 377.6 608 422.4 C652.8 "
    L"467.2 710.4 499.2 774.4 512 L819.2 524.8 C825.6 524.8 832 531.2 838.4 537.6 C844.8 544 844.8 "
    L"550.4 844.8 563.2 C844.8 569.6 844.8 582.4 838.4 588.8 C832 595.2 825.6 601.6 819.2 601.6 "
    L"L774.4 614.4 C710.4 627.2 652.8 659.2 608 704 C563.2 748.8 531.2 806.4 518.4 870.4 L512 915.2 "
    L"C512 921.6 505.6 928 499.2 934.4 C492.8 940.8 486.4 940.8 473.6 940.8 C467.2 940.8 454.4 940.8 "
    L"448 934.4 C441.6 928 435.2 921.6 435.2 915.2 L422.4 870.4 C409.6 806.4 377.6 748.8 332.8 704 "
    L"C287.35 658.4 229.49 627.22 166.4 614.4 L115.2 601.6 C108.8 601.6 102.4 595.2 96 588.8 C89.6 "
    L"582.4 89.6 569.6 89.6 563.2 C89.6 556.8 89.6 544 96 537.6 C102.4 531.2 108.8 524.8 115.2 524.8 "
    L"L166.4 512 C230.4 499.2 288 467.2 332.8 422.4 C377.6 377.6 409.6 320 422.4 256 L435.2 211.2 "
    L"C435.2 198.4 441.6 192 454.4 185.6 C460.8 179.2 473.6 179.2 480 179.2 M473.6 364.8 C428.8 454.4 "
    L"358.4 518.4 275.2 563.2 C358.4 601.6 428.8 672 467.2 755.2 C505.6 672 576 601.6 659.2 563.2 "
    L"C582.4 518.4 512 454.4 473.6 364.8 M780.8 76.8 C806.4 76.8 793.6 134.4 832 179.2 C870.4 217.6 "
    L"934.4 204.8 934.4 230.4 C934.4 256 870.4 256 838.4 288 C806.4 326.4 812.8 377.6 787.2 377.6 "
    L"C761.6 377.6 774.4 320 729.6 281.6 C684.8 243.2 633.6 256 633.6 224 C633.6 198.4 691.2 211.2 "
    L"729.6 172.8 C768 140.8 755.2 76.8 780.8 76.8 ";

// 卡片悬浮全部使用 WinUI 3 内置 XAML 动画组件:
// Storyboard + DoubleAnimation + CubicEase(缓动)+ TransformGroup
// (ScaleTransform 中心缩放 + TranslateTransform 上浮),响应快且稳定。
constexpr float kRestZ = 16.0f;

// 骨架块为静态灰色块:图片字节经 CCGSLIconCache 同步解码直换,
// 加载过程平滑无闪烁。

// 便捷:构建一个带 CubicEase 缓动的依赖属性动画 Storyboard。
Storyboard makeEasedSb(const DependencyObject& target, const wchar_t* prop, double to, int ms)
{
    Storyboard sb;
    const auto anim = DoubleAnimation();
    anim.To(to);
    anim.Duration(DurationHelper::FromTimeSpan(std::chrono::milliseconds(ms)));
    CubicEase ease;
    ease.EasingMode(EasingMode::EaseOut);
    anim.EasingFunction(ease);
    anim.EnableDependentAnimation(true); // RenderTransform 动画必须显式启用
    Storyboard::SetTarget(anim, target);
    Storyboard::SetTargetProperty(anim, prop);
    sb.Children().Append(anim);
    return sb;
}

SolidColorBrush skeletonBrush()
{
    // 主题感知骨架色:深色模式下自动变暗。
    return ccgsl::ui::themeBrush(L"CardBackgroundFillColorDefaultBrush", ccgsl::ui::kFallbackSkeleton);
}

// 系统强调色(读取失败回退默认蓝)。独立成函数以展平 styleCard 的嵌套。
Windows::UI::Color systemAccentColor()
{
    Windows::UI::Color accent{ 0xFF, 0x00, 0x78, 0xD4 };
    try {
        const auto res = Application::Current().Resources();
        if (res.HasKey(box_value(hstring(L"SystemAccentColor")))) {
            accent = winrt::unbox_value<Windows::UI::Color>(
                res.Lookup(box_value(hstring(L"SystemAccentColor"))));
        }
    } catch (...) {
    }
    return accent;
}

struct AccentUnderline {
    Border underline{ nullptr };
    Storyboard lineIn{ nullptr };
    Storyboard lineOut{ nullptr };
};

// 构建卡片底部强调色底线(含淡入/淡出动画),失败返回空结构。
AccentUnderline buildAccentUnderline(const Border& card)
{
    AccentUnderline r;
    try {
        const Windows::UI::Color accent = systemAccentColor();
        SolidColorBrush underlineBrush;
        underlineBrush.Color(accent);
        r.underline = Border();
        r.underline.Height(3);
        r.underline.Background(underlineBrush);
        r.underline.Opacity(0);
        r.underline.HorizontalAlignment(HorizontalAlignment::Stretch);
        r.underline.VerticalAlignment(VerticalAlignment::Bottom);
        const auto pad = card.Padding();
        r.underline.Margin(ThicknessHelper::FromLengths(-pad.Left, 0, -pad.Right, -pad.Bottom));
        const auto cr = card.CornerRadius();
        r.underline.CornerRadius(CornerRadiusHelper::FromRadii(0, 0, cr.BottomRight, cr.BottomLeft));

        Grid wrap;
        const auto oldChild = card.Child();
        bool contentMoved = false;
        try {
            if (oldChild) {
                card.Child(nullptr);
                wrap.Children().Append(oldChild);
                contentMoved = true;
            }
            wrap.Children().Append(r.underline);
            card.Child(wrap);
        } catch (...) {
            // 若换父失败,恢复原内容,底线放弃。
            if (contentMoved && oldChild) {
                card.Child(oldChild);
            }
            r.underline = nullptr;
            throw;
        }
        r.lineIn = makeEasedSb(r.underline, L"Opacity", 1.0, 120);
        r.lineOut = makeEasedSb(r.underline, L"Opacity", 0.0, 150);
        // 同上:lineIn/lineOut 由调用方的指针事件 lambda 按值捕获保活,
        // 不再插进元素 ResourceDictionary(避免每次建卡都改动资源字典)。
    } catch (...) {
        // 底线失败不能连累上浮动画:置空后继续。
        r.underline = nullptr;
        r.lineIn = nullptr;
        r.lineOut = nullptr;
    }
    return r;
}

// ── 解码溯源标签(诊断;见 CardUtils.h 的 DecodeSource)────────────────────
// 每次解码一个全进程唯一序号,把"读盘/发起/落地/回调"四行串起来;
// 每行都带调用点标签 + AppBus 批次身份(同批第几个),写进追加式
// CCGSL\Logs\decode-trace.log(崩溃可读,见 core/CCGSLProbe.h)。
//
// 为什么落地前后要**两行**(LAND / LANDOK):实测失败就是 SetSourceAsync
// **同步抛出**的(栈:BitmapImage::SetSourceAsync ← decodeIntoBitmap)。
// 于是"最后一行是 LAND 而没有配对的 LANDOK"就等于指定了肇事的那一次解码。
inline unsigned long long nextDecodeSeq()
{
    static std::atomic<unsigned long long> n{ 0 };
    return n.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline std::string decodeTraceClamp(std::string s, size_t maxLen = 160)
{
    if (s.size() > maxLen) {
        s.resize(maxLen);
        s += "…";
    }
    // 单行文件:换行/回车会把一条记录劈成两半,直接换成空格。
    for (char& c : s) {
        if (c == '\n' || c == '\r') {
            c = ' ';
        }
    }
    return s;
}

inline void decodeTrace(unsigned long long seq, const char* ev, const DecodeSource& src,
                        std::string const& extra = {})
{
    // 只在开发模式写(与 CCGSLLogger 的开关同一个来源 Software.devMode)。
    //
    // 为什么正式版要关掉:解码链每张图写 7 行(FSTART/START/STORE/DISPATCH/LAND/
    // LANDOK/FIN),每行一次 fopen+fputs+fclose —— 一页 50 张图 ≈ 350 次文件打开,
    // 而这条路径跑在 **UI 线程**上(StoreAsync 完成后的派发里),再叠上杀软实时扫描
    // 就是可感知的抖动。取证需要时开「设置 → 开发模式」即可复现(崩溃弹窗的提示
    // 文案一直就是这么写的),而崩溃现场最要紧的 last-stage.log 与阶段行
    // (probeTrace)不受这里影响,仍然常开。
    if (!ccgsl::CCGSLLogger::instance().enabled()) {
        return;
    }
    const ccgsl::AppBus& bus = ccgsl::AppBus::instance();
    // 行首墙钟:与 CCGSL_*.log / 崩溃报告的 "YYYY-MM-DD HH:MM:SS.mmm" 可直接对齐。
    std::string line = ccgsl::probe_detail::probeWallClockMs()
                       + " [dec] seq=" + std::to_string(seq) + " ev=" + (ev ? ev : "?")
                       + " tid=" + std::to_string(GetCurrentThreadId())
                       + (ccgsl::probeIsUiThread() ? " ui=yes" : " ui=no")
                       + " tick=" + std::to_string(bus.tickGeneration())
                       + " idx=" + std::to_string(bus.batchIndex()) + "/"
                       + std::to_string(bus.batchSize())
                       + " src=" + (src.site ? src.site : "?");
    if (!src.detail.empty()) {
        line += " detail=" + decodeTraceClamp(src.detail);
    }
    // 真实字节编码(见 CardUtils.h 的 DecodeSource::enc):与 detail 分开一列,
    // 因为 detail 是"图的身份"(URL 后缀可能是 .webp 而字节未必是 WebP)。
    if (!src.enc.empty()) {
        line += " enc=" + src.enc;
    }
    if (!extra.empty()) {
        line += " " + extra;
    }
    ccgsl::probeTraceAppend(line);
}

// 存活判定的三态文本:"none"(没给闸门)/ "1"(判活)/ "0"(判死)。
inline const char* decodeGateText(bool hasGate, bool gateAlive)
{
    return hasGate ? (gateAlive ? "1" : "0") : "none";
}

// ── 在飞解码保活表 ────────────────────────────────────────────────────────
//
// 为什么需要它(2026-09-20 实测,不是推测):
//   `bmp.SetSourceAsync(stream).Completed(h)` 里的 operation 投影是**临时量**,
//   整条表达式结束即 Release;而 BitmapImage 也只是局部量,页面切走后同样没人
//   再引用它。于是"页面在解码途中被切走"时,这张图连同它那次解码会被**中途
//   拆掉**:完成回调再也不会触发 —— 实测 1517 次落地里 66 次(4.35%)、另一轮
//   1587 里 46 次(2.90%)永远等不到 DONE,而且**按 Tick 成批消失**(同一批
//   32 个里 31 个一起没了)。崩溃(0xC000027B)恰好出现在这种"成批拆解码"的
//   回合里,而崩的那次 SetSourceAsync 是**页面还活着**(alive=1)时失败的
//   ⇒ 只判页面存活(gate)挡不住它,上一轮已验证。
//
// 表的作用:把 (BitmapImage, IAsyncAction) 保活到完成回调触发之后再释放,
// 让"已经发起的解码"只有一种结局 —— 正常完成。
//
// 释放时机:完成回调里**只标位不析构**(在自己回调里销毁自己的 operation 是
// 典型的自引用析构风险),真正的释放放在下一次发起解码时惰性回收。
struct InFlightDecode {
    winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp{ nullptr };
    winrt::Windows::Foundation::IAsyncAction op{ nullptr };
    bool done = false;
    long long sinceMs = 0; // 进入在飞表的时刻(停滞保护用)
};

// 上限:回收只发生在"下一次发起解码"时,极端情况(解码再也不回来)下会涨。
// 到顶就丢最老的条目(退回旧行为:那次解码可能被拆,但内存有界)。
constexpr size_t kMaxInFlightDecodes = 1024;

inline std::mutex& inFlightMutex()
{
    static std::mutex m;
    return m;
}

inline std::map<unsigned long long, InFlightDecode>& inFlightTable()
{
    static std::map<unsigned long long, InFlightDecode> t;
    return t;
}

inline long long decodeNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ── 解码并发闸门 + 落地排队策略 ──────────────────────────────────────────
// 实测依据(6/6 次崩溃同型):崩的恒定是"同一 Tick 里第 2 个落地"的那一次 ——
// 第 1 个解码还在飞,第 2 个 SetSourceAsync 就进去了;而一个 Tick 会一次排空
// 整批(实测 LAND/tick 中位 10、最大 32),这条路径会被连续踩几十次。
// 所以把并发压到 kMaxConcurrentDecodes:完成一个才放行下一个。
//
// 放行点在"上一次解码终结"的回调里(见 finishBitmapDecode 末尾的 pump);
// 放行时 decodeIntoBitmap 会**重新**求值存活闸门 ⇒ 排队期间页面已死的不再发起。
// 依赖(在**使用方**的全局作用域包含,本头被包含于 namespace ccgsl::ui 之内,
// 若在这里包含自带 namespace 的头会变成 ccgsl::ui::ccgsl::ui 嵌套):
//   ui/CardUtilsDecodePolicy.h(策略)、ui/DecodeQueueStats.h(计数)
constexpr size_t kMaxConcurrentDecodes = ccgsl::decodepolicy::kDefaultLimits.maxConcurrent;
// 停滞保护:某个解码迟迟不回来时不能把队列永久堵死 —— 超过这个时长就不再
// 计入"在飞"(实测单张图标解码 10–30ms,3s 是很宽的余量)。
constexpr long long kDecodeStallMs = 3000;
// 排队上限与"有界等待"上限(数字的来历与内存估算见 ui/CardUtilsDecodePolicy.h):
//   改前 64 条,超了就打一行 "decode dropped" 然后**仍然落地**(旁路并发闸门)——
//   闸门时代 18/18 个闪退现场的肇事落地都是这一支。
//   改后:上限抬到 256;到边进"有界等待"(再 256 条);等待超 maxWaitMs 或撞上
//   字节预算(64MB)才放弃,放弃走 finishBitmapDecode(ok=false),**任何情况都不再旁路**。
constexpr size_t kMaxPendingDecodes = ccgsl::decodepolicy::kDefaultLimits.maxQueued;
constexpr size_t kMaxWaitingDecodes = ccgsl::decodepolicy::kDefaultLimits.maxWaiting;
constexpr size_t kMaxQueuedBytes = ccgsl::decodepolicy::kDefaultLimits.maxBytes;
constexpr long long kPendingWaitMs = ccgsl::decodepolicy::kDefaultLimits.maxWaitMs;

// 在飞表的运行量(判"进程内状态累积"型假设用,见 w42 §4 的取证要求):
//   table  当前表大小(含 done 但还没被惰性回收的条目)
//   peak   表大小峰值(是否曾经接近 kMaxInFlightDecodes)
//   evict  触发"到顶丢最老"的次数 —— 每发生一次就有一次解码可能被中途拆掉
//   reaped 上一次惰性回收拿掉的条数
//   infl   真正还算在飞的条数(排除 done 与停滞)
// 为什么必须有它:w37 的"在飞保活"是本应用唯一一处**随解码次数增长的表**,
// 而第 183 次 WebP 落地才崩(A15)→ "长跑累积到某个上限"是一条可证伪的假设。
struct InFlightStats {
    size_t peak = 0;
    unsigned long long evicted = 0;
    size_t lastReaped = 0;
};

inline InFlightStats& inFlightStats()
{
    static InFlightStats s;
    return s;
}

inline void retainInFlight(unsigned long long seq,
                           const winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage& bmp,
                           const winrt::Windows::Foundation::IAsyncAction& op)
{
    InFlightDecode evicted;
    bool hasEvicted = false;
    std::lock_guard<std::mutex> lock(inFlightMutex());
    auto& t = inFlightTable();
    if (t.size() >= kMaxInFlightDecodes && !t.empty()) {
        evicted = std::move(t.begin()->second);
        hasEvicted = true;
        t.erase(t.begin()); // seq 单调递增 ⇒ begin 即最老
    }
    t[seq] = InFlightDecode{ bmp, op, false, decodeNowMs() };
    auto& st = inFlightStats();
    if (t.size() > st.peak) {
        st.peak = t.size();
    }
    if (hasEvicted) {
        ++st.evicted;
    }
    (void)hasEvicted;
}

// 完成回调里只标位,不析构(见上面的说明)。
inline void markInFlightDone(unsigned long long seq)
{
    std::lock_guard<std::mutex> lock(inFlightMutex());
    const auto it = inFlightTable().find(seq);
    if (it != inFlightTable().end()) {
        it->second.done = true;
    }
}

// 惰性回收:**只在"发起下一次解码"的路径上**调用(or 见 bitmapFromBytes 开头)
// ⇒ 绝不在任何完成回调/派发回调内部析构 BitmapImage 与 IAsyncAction。
inline void reapInFlight()
{
    std::vector<InFlightDecode> dead;
    {
        std::lock_guard<std::mutex> lock(inFlightMutex());
        auto& t = inFlightTable();
        for (auto it = t.begin(); it != t.end();) {
            if (it->second.done) {
                dead.push_back(std::move(it->second));
                it = t.erase(it);
            } else {
                ++it;
            }
        }
        inFlightStats().lastReaped = dead.size();
    }
    // dead 在这里析构:析构会回到 COM,刻意放在锁外。
}

// 落地前那一行(LAND)附带的在飞表快照。
// 为什么钉在 LAND:崩溃恰好发生在 LAND 之后的 SetSourceAsync 内部 ⇒ 肇事那一次
// **写不出 RETAIN**(它写在调用返回之后)。所以"崩溃那一刻的表状态"只能从 LAND 行读。
// 只在 UI 线程调用(与 LAND 同线程),内部只取一把锁。
inline std::string inFlightStatsText()
{
    const long long now = decodeNowMs();
    std::lock_guard<std::mutex> lock(inFlightMutex());
    const auto& t = inFlightTable();
    size_t infl = 0;
    for (const auto& kv : t) {
        if (!kv.second.done && now - kv.second.sinceMs < kDecodeStallMs) {
            ++infl;
        }
    }
    const auto& st = inFlightStats();
    return " table=" + std::to_string(t.size())
           + " peak=" + std::to_string(st.peak)
           + " evict=" + std::to_string(st.evicted)
           + " reaped=" + std::to_string(st.lastReaped)
           + " infl=" + std::to_string(infl);
}

// 在飞表里"真正还算在飞"的条数:排除已完成的和停滞太久的(见 kDecodeStallMs)。
inline size_t effectiveInFlightSize()
{
    const long long now = decodeNowMs();
    size_t n = 0;
    std::lock_guard<std::mutex> lock(inFlightMutex());
    for (const auto& kv : inFlightTable()) {
        if (!kv.second.done && now - kv.second.sinceMs < kDecodeStallMs) {
            ++n;
        }
    }
    return n;
}

inline size_t inFlightSize()
{
    std::lock_guard<std::mutex> lock(inFlightMutex());
    return inFlightTable().size();
}

struct PendingDecode {
    unsigned long long seq = 0;
    winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp{ nullptr };
    winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream{ nullptr };
    std::function<void(bool ok)> onDone;
    DecodeAliveGate alive;
    DecodeSource src;
    size_t bytes = 0;        // 这张图的字节数(字节预算用)
    long long arrivedMs = 0; // 到达时刻(有界等待从**到达**算起,不随层级重置)
};

inline std::deque<PendingDecode>& pendingDecodes()
{
    static std::deque<PendingDecode> q;
    return q;
}

// "有界等待"暂存:待办满时在这里排队等槽位(改前这一支是**直接旁路落地**)。
inline std::deque<PendingDecode>& waitingDecodes()
{
    static std::deque<PendingDecode> q;
    return q;
}

inline void decodeIntoBitmap(winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp,
                             winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream,
                             const std::function<void(bool ok)>& onDone,
                             const DecodeAliveGate& alive, unsigned long long seq,
                             const DecodeSource& src);

// 前置声明:pump 里要把"等待超时被放弃"的那些走同一条收尾路径(定义在本文件后面,
// 默认实参只在定义处给一次 —— 这里刻意不带默认值)。
void finishBitmapDecode(const std::function<void(bool ok)>& onDone, bool ok,
                        const DecodeAliveGate& alive, unsigned long long seq,
                        const DecodeSource& src);

// 把队列往前推一格(只在 UI 线程调用)。顺序:
//   ① 队首等满 kPendingWaitMs ⇒ 放弃(不落地,onDone(false) 收尾);
//   ② 待办有空位 ⇒ 把有界等待里最老的搬进来(等待时长连续,不重置);
//   ③ 槽位空闲 ⇒ 放行队首落地(唯一的落地路径 —— 任何情况下都不旁路)。
inline void pumpPendingDecodes()
{
    std::vector<PendingDecode> expired;
    for (;;) {
        if (!pendingDecodes().empty()
            && decodeNowMs() - pendingDecodes().front().arrivedMs >= kPendingWaitMs) {
            expired.push_back(std::move(pendingDecodes().front()));
            pendingDecodes().pop_front();
            statsNoteDequeued(expired.back().bytes);
            ++decodeQueueStats().droppedExpired;
            decodeTrace(expired.back().seq, "DROPQ", expired.back().src,
                        "wait expired (>= " + std::to_string(kPendingWaitMs)
                            + "ms), decode abandoned");
            continue;
        }
        if (pendingDecodes().size() < kMaxPendingDecodes && !waitingDecodes().empty()) {
            PendingDecode next = std::move(waitingDecodes().front());
            waitingDecodes().pop_front();
            statsNoteUnwaiting(next.bytes);
            ++decodeQueueStats().promoted;
            decodeTrace(next.seq, "PROMOTE", next.src,
                        "queued slot free, moving out of bounded wait (waited "
                            + std::to_string(decodeNowMs() - next.arrivedMs) + "ms)");
            statsNoteQueued(next.bytes);
            pendingDecodes().push_back(std::move(next));
            continue;
        }
        if (pendingDecodes().empty()) {
            break;
        }
        if (effectiveInFlightSize() >= kMaxConcurrentDecodes) {
            break; // 额度还没回来,等下一次终结事件再推
        }
        PendingDecode next = std::move(pendingDecodes().front());
        pendingDecodes().pop_front();
        statsNoteDequeued(next.bytes);
        ++decodeQueueStats().started;
        decodeTrace(next.seq, "PUMP", next.src,
                    "concurrency slot free, starting queued decode (waited "
                        + std::to_string(decodeNowMs() - next.arrivedMs) + "ms)");
        decodeIntoBitmap(next.bmp, next.stream, next.onDone, next.alive, next.seq, next.src);
        break;
    }
    // 放弃的那些在这里统一收尾:照常写 FIN、照常回调(ok=false),并各自推一次队列。
    // 刻意**不在循环里**逐个 finish:那会在 UI 队列上一次性砸下几百条派发。
    for (const auto& dead : expired) {
        finishBitmapDecode(dead.onDone, false, dead.alive, dead.seq, dead.src);
    }
}

// 入队结果:槽位空闲直接落地 / 进待办 / 进有界等待 / 放弃(两级都满或超预算)。
enum class DecodeQueueOutcome { StartNow, Queued, Waiting, NoRoom };

// 准入(StoreAsync 回来、且并发额度已满时调用)。
// 判定用 ui/CardUtilsDecodePolicy.h 的纯函数 —— 与自测/本地探针共用同一份规则。
inline DecodeQueueOutcome enqueuePendingDecode(unsigned long long seq,
                                               const winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage& bmp,
                                               const winrt::Windows::Storage::Streams::InMemoryRandomAccessStream& stream,
                                               std::function<void(bool ok)> onDone,
                                               DecodeAliveGate alive, const DecodeSource& src,
                                               size_t bytes)
{
    const auto& stats = decodeQueueStats();
    const ccgsl::decodepolicy::State st{
        effectiveInFlightSize(),
        pendingDecodes().size(),
        waitingDecodes().size(),
        stats.currentBytes,
        bytes,
        pendingDecodes().empty()
            ? -1
            : (decodeNowMs() - pendingDecodes().front().arrivedMs),
    };
    const auto action = ccgsl::decodepolicy::decideAdmit(
        ccgsl::decodepolicy::kDefaultLimits, st);
    PendingDecode item{ seq, bmp, stream, std::move(onDone), std::move(alive), src, bytes,
                        decodeNowMs() };
    switch (action) {
    case ccgsl::decodepolicy::Action::StartNow:
        return DecodeQueueOutcome::StartNow;
    case ccgsl::decodepolicy::Action::Queue:
        statsNoteQueued(bytes);
        pendingDecodes().push_back(std::move(item));
        return DecodeQueueOutcome::Queued;
    case ccgsl::decodepolicy::Action::Wait:
        statsNoteWaiting(bytes);
        waitingDecodes().push_back(std::move(item));
        return DecodeQueueOutcome::Waiting;
    default:
        break;
    }
    // NoRoom(或策略给了推进动作——那属于调用方错误):放弃这一次,绝不落地。
    ++decodeQueueStats().droppedNoRoom;
    return DecodeQueueOutcome::NoRoom;
}

inline size_t pendingDecodeCount()
{
    return pendingDecodes().size() + waitingDecodes().size();
}

inline bool hasQueuedDecode()
{
    return !pendingDecodes().empty() || !waitingDecodes().empty();
}

// 解码完成回调统一经 UI 线程分发(容错)。
// alive 非空时在**回调真正落地前**再判一次:onDone 是调用方给的,通常会去
// 碰页面元素(切可见性、挂占位),发起页已经析构时不能碰。
void finishBitmapDecode(const std::function<void(bool ok)>& onDone, bool ok,
                        const DecodeAliveGate& alive = {},
                        unsigned long long seq = 0, const DecodeSource& src = {})
{
    const bool gateDead = alive && !alive();
    decodeTrace(seq, "FIN", src, std::string("ok=") + (ok ? "1" : "0")
                                   + " alive=" + (gateDead ? "0" : "1") + " dispatched=1");
    AppBus::instance().dispatch([onDone, ok, alive, seq, src]() {
        if (!(alive && !alive())) {
            // 页面还活着才回调;已切走时回调里没有任何可安全触碰的东西。
            try {
                if (onDone) {
                    onDone(ok);
                }
            } catch (...) {
            }
        }
        // 并发闸门:无论本次是否落地,都要把队列往前推一格 ——
        // 否则"页面已切走"这一支会把队列永久堵住。
        pumpPendingDecodes();
    });
}

// 在 UI 线程执行 SetSourceAsync。
// bmp 按值传入(投影引用计数拷贝),与调用方捕获的 const 副本解耦。
void decodeIntoBitmap(
    winrt::Microsoft::UI::Xaml::Media::Imaging::BitmapImage bmp,
    winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream,
    const std::function<void(bool ok)>& onDone,
    const DecodeAliveGate& alive = {}, unsigned long long seq = 0,
    const DecodeSource& src = {})
{
    // 存活判定必须在**紧挨 SetSourceAsync 之前**做,而且只在 UI 线程做:
    // 从「发起解码」到「真正交给 XAML 解码」之间隔着 StoreAsync 完成与一次
    // AppBus 派发,发起页完全可能在这两步之间被切走/析构。此时 XAML 处理这张
    // BitmapImage 会抛 E_UNEXPECTED 并 fail-fast(见 CardUtils.h 的 DecodeAliveGate)。
    // 闸门只在这里求值一次,结论既用于短路判断,也写进落地日志(不再重复求值)。
    const bool hasGate = static_cast<bool>(alive);
    const bool gateAlive = hasGate ? alive() : true;
    if (!gateAlive) {
        decodeTrace(seq, "GATEDEAD", src, "alive=0 short-circuit (skip XAML)");
        finishBitmapDecode(onDone, false, alive, seq, src);
        return;
    }
    // 落地前一行 + 落地后一行:崩在 SetSourceAsync 内部时,文件里留下的是
    // 只有 LAND 没有 LANDOK 的那一条 ⇒ 直接指定肇事解码。
    // 同时做**不变量检查**:走到这里时并发槽位必须是空的(改前那条"队列满仍落地"
    // 的旁路是唯一会违反它的路径,现在已不存在)—— 违反则计数 + 单独一行报警,
    // 压力实验的判据里要求 over_cap 恒为 0。
    const size_t otherInFlight = effectiveInFlightSize();
    if (otherInFlight >= kMaxConcurrentDecodes) {
        ++decodeQueueStats().landedOverCap;
        decodeTrace(seq, "LANDOVERCAP", src,
                    "invariant broken: landing while " + std::to_string(otherInFlight)
                        + " decode(s) in flight");
    }
    decodeTrace(seq, "LAND", src,
                std::string("alive=") + decodeGateText(hasGate, gateAlive)
                    + inFlightStatsText());
    try {
        stream.Seek(0);
        // ① 先把 operation **接住**(不再对临时量注册回调):
        //    `bmp.SetSourceAsync(stream).Completed(h)` 的临时量在整条表达式结束时
        //    就 Release 了,它的存活完全依赖 XAML 内部是否还持有 —— 实测那条路
        //    会成批丢完成回调(见 InFlightDecode 的注释)。
        const winrt::Windows::Foundation::IAsyncAction op = bmp.SetSourceAsync(stream);
        // ② 注册回调之前先把 (bmp, op) 保活:Completed 可能同步触发(操作已完成)。
        retainInFlight(seq, bmp, op);
        decodeTrace(seq, "RETAIN", src, "in-flight table holds (bmp, op)");
        try {
            // ③ 在**具名** op 上注册(明确持有,不用临时量)。
            op.Completed([onDone, alive, seq, src](auto&& finished, auto&&) {
                bool ok = false;
                std::string hr;
                try {
                    finished.GetResults();
                    ok = true;
                } catch (const winrt::hresult_error& e) {
                    hr = " hr=0x" + ccgsl::hresultHex(static_cast<unsigned>(e.code()));
                    CCGSL_LOG_WARNING("iconbytes: async decode failed hr=0x"
                                      + ccgsl::hresultHex(static_cast<unsigned>(e.code())) + " "
                                      + winrt::to_string(e.message()));
                } catch (...) {
                    hr = " hr=unknown";
                    CCGSL_LOG_WARNING("iconbytes: async decode failed (unknown)");
                }
                decodeTrace(seq, "DONE", src, std::string("ok=") + (ok ? "1" : "0") + hr);
                markInFlightDone(seq);
                finishBitmapDecode(onDone, ok, alive, seq, src);
            });
        } catch (...) {
            markInFlightDone(seq); // 注册失败:别把条目永久留在表里
            throw;                 // 交给外层 catch 统一记 LANDFAIL
        }
        decodeTrace(seq, "LANDOK", src, "SetSourceAsync returned (decode in background)");
    } catch (const winrt::hresult_error& e) {
        decodeTrace(seq, "LANDFAIL", src, "hr=0x"
                        + ccgsl::hresultHex(static_cast<unsigned>(e.code())));
        CCGSL_LOG_WARNING("iconbytes: SetSourceAsync failed hr=0x"
                          + ccgsl::hresultHex(static_cast<unsigned>(e.code())) + " "
                          + winrt::to_string(e.message()));
        finishBitmapDecode(onDone, false, alive, seq, src);
    } catch (...) {
        decodeTrace(seq, "LANDFAIL", src, "hr=unknown");
        CCGSL_LOG_WARNING("iconbytes: SetSourceAsync failed (unknown)");
        finishBitmapDecode(onDone, false, alive, seq, src);
    }
}

struct PathParser {
    PathGeometry geo;
    PathFigure fig{ nullptr };
    bool hasFig = false;
    size_t i = 0;
    // 相对命令基准:当前点 / 子路径起点 / 上一个二次曲线控制点(T 反射)。
    Windows::Foundation::Point cur{};
    Windows::Foundation::Point figStart{};
    Windows::Foundation::Point lastCtrl{};
    bool hasLastCtrl = false;
    double scale;
    std::wstring_view miniLang;
};

void pathSkip(PathParser& ps)
{
    while (ps.i < ps.miniLang.size() && (ps.miniLang[ps.i] == L' ' || ps.miniLang[ps.i] == L',')) {
        ++ps.i;
    }
}

float pathNextNum(PathParser& ps)
{
    pathSkip(ps);
    // 数字 = 可选符号 + 数字/小数点主体;数字后紧跟的符号属于
    // 下一个数字(迷你语言允许 "474.285714-423.428572" 这类粘连),
    // 不能吞进本 token,否则下一个数字被吃掉导致坐标错位。
    const size_t start = ps.i;
    if (ps.i < ps.miniLang.size() && (ps.miniLang[ps.i] == L'-' || ps.miniLang[ps.i] == L'+')) {
        ++ps.i;
    }
    while (ps.i < ps.miniLang.size()
           && (iswdigit(ps.miniLang[ps.i]) || ps.miniLang[ps.i] == L'.')) {
        ++ps.i;
    }
    try {
        // 源数据为 1024 视图盒坐标;PathIcon 不自动拉伸几何,
        // 必须按目标像素尺寸缩放,否则图标在 40px 视口内全在界外。
        return static_cast<float>(std::stof(std::wstring(ps.miniLang.substr(start, ps.i - start))) * ps.scale);
    } catch (...) {
        return 0.0f;
    }
}

Windows::Foundation::Point pathAbsPoint(const PathParser& ps, float x, float y, bool rel)
{
    Windows::Foundation::Point p{ x, y };
    if (rel) {
        p.X += ps.cur.X;
        p.Y += ps.cur.Y;
    }
    return p;
}

void pathBeginFigure(PathParser& ps, const Windows::Foundation::Point& start)
{
    if (ps.hasFig) {
        ps.geo.Figures().Append(ps.fig);
    }
    ps.fig = PathFigure{};
    ps.fig.StartPoint(start);
    ps.hasFig = true;
    ps.figStart = start;
    ps.cur = start;
    ps.hasLastCtrl = false;
}

void applyPathCommand(PathParser& ps, wchar_t up, bool rel)
{
    switch (up) {
    case L'Z': {
        // Z 结束当前子路径:立即入库并复位,后续命令开新子路径;
        // 当前点回到子路径起点(SVG 语义)。
        if (ps.hasFig) {
            ps.fig.IsClosed(true);
            ps.geo.Figures().Append(ps.fig);
            ps.fig = PathFigure{ nullptr };
            ps.hasFig = false;
        }
        ps.cur = ps.figStart;
        ps.hasLastCtrl = false;
        break;
    }
    case L'M': {
        const float x = pathNextNum(ps);
        const float y = pathNextNum(ps);
        pathBeginFigure(ps, pathAbsPoint(ps, x, y, rel));
        break;
    }
    case L'L': {
        const float x = pathNextNum(ps);
        const float y = pathNextNum(ps);
        const auto p = pathAbsPoint(ps, x, y, rel);
        if (!ps.hasFig) {
            // 子路径以 L 开头(转换器产物):当作新子路径起点。
            pathBeginFigure(ps, p);
            break;
        }
        LineSegment seg;
        seg.Point(p);
        ps.fig.Segments().Append(seg);
        ps.cur = p;
        ps.hasLastCtrl = false;
        break;
    }
    case L'H': {
        const float x = pathNextNum(ps);
        const auto p = pathAbsPoint(ps, x, ps.cur.Y, rel);
        if (!ps.hasFig) {
            pathBeginFigure(ps, p);
            break;
        }
        LineSegment seg;
        seg.Point(p);
        ps.fig.Segments().Append(seg);
        ps.cur = p;
        ps.hasLastCtrl = false;
        break;
    }
    case L'V': {
        const float y = pathNextNum(ps);
        const auto p = pathAbsPoint(ps, ps.cur.X, y, rel);
        if (!ps.hasFig) {
            pathBeginFigure(ps, p);
            break;
        }
        LineSegment seg;
        seg.Point(p);
        ps.fig.Segments().Append(seg);
        ps.cur = p;
        ps.hasLastCtrl = false;
        break;
    }
    case L'C': {
        const float x1 = pathNextNum(ps);
        const float y1 = pathNextNum(ps);
        const float x2 = pathNextNum(ps);
        const float y2 = pathNextNum(ps);
        const float x = pathNextNum(ps);
        const float y = pathNextNum(ps);
        const auto c1 = pathAbsPoint(ps, x1, y1, rel);
        const auto c2 = pathAbsPoint(ps, x2, y2, rel);
        const auto p = pathAbsPoint(ps, x, y, rel);
        if (!ps.hasFig) {
            pathBeginFigure(ps, c1);
        }
        BezierSegment seg;
        seg.Point1(c1);
        seg.Point2(c2);
        seg.Point3(p);
        ps.fig.Segments().Append(seg);
        ps.cur = p;
        ps.hasLastCtrl = false;
        break;
    }
    case L'Q': {
        const float x1 = pathNextNum(ps);
        const float y1 = pathNextNum(ps);
        const float x = pathNextNum(ps);
        const float y = pathNextNum(ps);
        const auto ctrl = pathAbsPoint(ps, x1, y1, rel);
        const auto p = pathAbsPoint(ps, x, y, rel);
        if (!ps.hasFig) {
            pathBeginFigure(ps, ctrl);
        }
        QuadraticBezierSegment seg;
        seg.Point1(ctrl);
        seg.Point2(p);
        ps.fig.Segments().Append(seg);
        ps.cur = p;
        ps.lastCtrl = ctrl;
        ps.hasLastCtrl = true;
        break;
    }
    case L'T': {
        // 平滑二次曲线:控制点为上一个控制点关于当前点的反射;
        // 无前序控制点时按直线处理。
        const float x = pathNextNum(ps);
        const float y = pathNextNum(ps);
        const auto p = pathAbsPoint(ps, x, y, rel);
        const auto ctrl = ps.hasLastCtrl
            ? Windows::Foundation::Point{ 2.0f * ps.cur.X - ps.lastCtrl.X,
                                          2.0f * ps.cur.Y - ps.lastCtrl.Y }
            : ps.cur;
        if (!ps.hasFig) {
            pathBeginFigure(ps, p);
            break;
        }
        QuadraticBezierSegment seg;
        seg.Point1(ctrl);
        seg.Point2(p);
        ps.fig.Segments().Append(seg);
        ps.cur = p;
        ps.lastCtrl = ctrl;
        ps.hasLastCtrl = true;
        break;
    }
    default:
        // 不支持的命令(如圆弧 A):现有数据不含圆弧,直接忽略。
        break;
    }
}

// 阴影 + 悬停强调色底线:设置 ThemeShadow/Translation;需要悬停时构建
// 底线并返回 true(调用方继续挂载上浮动画)。失败随 styleCard 兜底。
} // namespace

