#include "pch.h"
#include "App.xaml.h"
#include "MainWindow.xaml.h"
#include "AppCommandLine.h"

#include <microsoft.ui.xaml.window.h>

#include <dbghelp.h>
#include <atomic>
#include <cstdarg>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <fstream>
#include <shellapi.h>
#include <tlhelp32.h>

#include "core/CCGSLAiAccount.h"   // refreshAiCredentialAsync()
#include "core/CCGSLAssetRepo.h"
#include "core/CCGSLCloudConfig.h" // migrateLegacyCloudAddresses()
#include "core/CCGSLCloudParts.h"
#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLDownloadEntries.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLForgeInstaller.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLLocalAgent.h"
#include "core/CCGSLRconClient.h"
#include "core/CCGSLScheduler.h"
#include "core/CCGSLUpdateService.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLServerProcess.h"
#include "ui/AppBus.h"
#include "ui/ActionGuard.h"
#include "ui/IconUtils.h"
#include "ui/WindowLayout.h"

using namespace winrt;
using namespace Microsoft::UI::Xaml;

#include "AppCrashDetail.h"

namespace {

// MCP stdio 启动失败时记录错误并退出，不能用模态弹窗阻塞客户端。
//
// 为什么不能走弹窗:这类模式没有人工点"确定",模态框一弹进程就挂住、输出零字节,
// 自动化看到的只有"超时",比失败本身更难排查。留下 ui-errors.log 与退出码,
// 才是可诊断而不误报的形态。
[[noreturn]] void failHeadlessStartup(const std::wstring& msg)
{
    ccgsl::ui::recordUiFailure("启动失败(无窗口模式,退出码 1): " + ccgsl::wideToUtf8(msg));
    ExitProcess(1);
}

} // namespace

namespace winrt::CCGSL::implementation
{
    App::App()
    {
        initSingleInstanceGuard();
        initCrashReporting();
        InitializeComponent();
        initVectoredCrashCapture();
        initCoreServices();
        // 官方 AI 仅按需请求，不做周期性计费保活。
        // 按配置设置应用主题(窗口创建前才可写;窗口创建后设置会抛
        // 0x80131515):ContentDialog / ComboBox 下拉 / TeachingTip 等弹层
        // 继承 Application.RequestedTheme。放在 initCoreServices 之后以便
        // 记录日志(此时 logger 已按 devMode 初始化)。
        try {
            const ccgsl::ui::ThemeMode mode = ccgsl::ui::themeModeFromConfig();
            Application::Current().RequestedTheme(ccgsl::ui::effectiveDarkTheme(mode)
                                                      ? ApplicationTheme::Dark
                                                      : ApplicationTheme::Light);
            CCGSL_LOG_INFO("app theme set at startup: "
                           + std::to_string(ccgsl::ui::themeModeToInt(mode)));
        } catch (...) {
            CCGSL_LOG_INFO("app theme set failed at startup");
        }
        // 只有单实例 GUI 才能清理更新残留。并行运行的 MCP 进程可能与 GUI 共用目录。
        if (!isHeadlessMode()) {
            ccgsl::CCGSLUpdateService::cleanupStaging();
        }

        // 云存档:回收上次进程崩溃留下的临时件(staging/卷 zip/恢复工作目录)。
        // 只扫 CloudBackupTemp/、只删白名单、绝不删本进程自己的、跑在 detached
        // 线程里(不阻塞启动、不抛异常);细节与安全边界见 core/CCGSLCloudParts.h。
        ccgsl::cloud::sweepCloudBackupTempAsync();

        // 云存档:老配置里存着的**非官方域**地址一次性改写为官方域(用户拍板
        // "ccgsl 只能连官方域",所以地址已不再来自运行期配置;留着旧值只会误导诊断)。
        // 落点在云存档初始化旁、任何云存档请求之前;同步执行但极短(最多两次字符串比较 +
        // 必要时一次写盘),内部 try/catch 兜住一切 —— **绝不阻塞/拖垮启动**。
        try {
            ccgsl::cloud::migrateLegacyCloudAddresses();
        } catch (...) {
            CCGSL_LOG_INFO("cloud address migration threw (ignored)");
        }

        // AI(官方服务换新)存量配置**一次性迁移**:老装机里 AiDirect.baseUrl 存着
        // 已下线的旧官方地址时,AiDirect.apiKey 非空会让 resolveAiEndpoint() 走"自有
        // 服务商"分支、**逐字采用**那个地址 ⇒ 升级后的新客户端会一直打向已下线的旧
        // 后端,而所有静态检查(grep 类)都看不见(值在用户的 CCGSL_Config.json 里,
        // 源码里没有那个字面量)。这里在窗口创建之前中性化;提示由主窗口就绪后弹一次。
        try {
            ccgsl::migrateLegacyAiSettings();
        } catch (...) {
            CCGSL_LOG_INFO("ai settings migration threw (ignored)");
        }

        // 官方 AI 服务:启动时 best-effort 拉一次本用户的 AI 凭据(通行证已登录
        // 才会真的发请求;未登录时**一个字节都不发**)。作用有二:
        //   ① 续期/自愈:上一轮会话留下的凭据仍可用,这里顺手把它刷新到最新余额;
        //   ② 重装/换机/清缓存后,不必等用户点开页面就能恢复官方 AI 通道。
        // 非阻塞(detached worker)、失败只记日志、绝不弹窗、绝不阻塞启动;
        // 凭据本身由 core/CCGSLAiAccount.cpp 用 DPAPI 落在 CCGSL/ai_account.bin。
        ccgsl::ai::refreshAiCredentialAsync();
    }

    void App::OnLaunched([[maybe_unused]] LaunchActivatedEventArgs const& e)
    {
        // 启动路径兜底:窗口创建或桥接抛异常都不得冒泡到 XAML
        // 的消息泵之外(未捕获 C++ 异常 = 0xE06D7363 直接终结进程,用户只
        // 看到闪退、无任何提示)。失败必落日志 + 弹窗,进程随后按正常路径退出。
        try {
            if (ccgsl::runCommandLineMode()) {
                return;
            }
            initWindowAndBridge();
            // WinUI/XAML 在窗口创建/激活期间会安装自带未处理异常过滤器,
            // 覆盖我们在 App 构造函数里装的那个;窗口就绪后必须重新断言,
            // 否则崩溃前错误弹窗不会出现。
            installCrashFilter();
        } catch (const winrt::hresult_error& ex) {
            const std::wstring msg = std::wstring(L"启动失败(HRESULT 0x")
                                     + ccgsl::utf8ToWide(
                                           ccgsl::hresultHex(static_cast<unsigned>(ex.code()))).c_str()
                                     + L"): " + ex.message().c_str();
            CCGSL_LOG_CRITICAL("OnLaunched failed: " + ccgsl::wideToUtf8(msg));
            // 无窗口模式:弹窗没人点确定,会把进程挂住(stdout 零字节)——
            // 那条 CRITICAL 只落日志、按非 0 码退出,不被当成崩溃弹窗处理。
            if (isHeadlessMode()) {
                failHeadlessStartup(msg);
            }
            showCrashDialog({ L"启动失败", 0, nullptr, msg.c_str(), nullptr, 0 });
        } catch (const std::exception& ex) {
            const std::wstring msg = std::wstring(L"启动失败: ") + ccgsl::utf8ToWide(ex.what()).c_str();
            CCGSL_LOG_CRITICAL("OnLaunched failed: " + std::string(ex.what()));
            if (isHeadlessMode()) {
                failHeadlessStartup(msg);
            }
            showCrashDialog({ L"启动失败", 0, nullptr, msg.c_str(), nullptr, 0 });
        } catch (...) {
            CCGSL_LOG_CRITICAL("OnLaunched failed: unknown exception");
            if (isHeadlessMode()) {
                failHeadlessStartup(L"启动流程出现未知异常");
            }
            showCrashDialog({ L"启动失败", 0, nullptr, L"启动流程出现未知异常", nullptr, 0 });
        }
    }

}
