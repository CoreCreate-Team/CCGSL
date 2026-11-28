/*
 * CCGSL - CoreCreateGameServerLauncher
 * UI 动作异常隔离(单一实现)。任何页面动作、派发到 UI 线程的延迟回调、
 * 网络/JSON 客户端回调,都必须经这里执行:
 *   1) 分类捕获 C++ 异常 → 写日志(页面 + 动作 + 原因,stderr 兜底,进程被
 *      终结时也不丢证据);
 *   2) 把原因交给当前可用的错误出口(主窗口 InfoBar / 页面状态文本),
 *      UI 不静默、不退化;
 *   3) 绝不把异常抛出到 XAML/WinRT 回调边界之外(未捕获的 C++ 异常会
 *      以 0xE06D7363 终结整个进程,生产环境表现即“闪退”)。
 * 严重错误额外落盘 CCGSL/Logs/ui-errors.log,便于事后定位。
 */
#pragma once

#include <functional>
#include <string>

#include "core/CCGSLProbe.h"

namespace ccgsl::ui {

// 转发 core/CCGSLProbe.h 的取证埋点接口(单一实现,ui 调用点沿用 ui:: 前缀)。
using ccgsl::ProbeScope;
using ccgsl::kProbeSlowMs;
using ccgsl::probeIsUiThread;
using ccgsl::probeLastStage;
using ccgsl::probeMarkUiThread;
using ccgsl::probeStage;

// 错误出口:显示一行中文错误(可多次调用,重复内容由实现方去重)。
using UiFailureSink = std::function<void(std::wstring const&)>;

// 注册错误出口(主窗口构造时注册;窗口销毁前传空)。
void setUiFailureSink(UiFailureSink sink);
// 有出口时调用之。
void notifyUiFailure(std::wstring const& message);

// 异常 → 单行原因文本(含 HRESULT 码)。
std::wstring describeCurrentException();

// 无条件追写一行证据到 CCGSL/Logs/ui-errors.log(只受文件系统影响,
// 不受「开发模式」开关影响)。供 runUiAction 以及「进程即将被框架终结」
// 的出口(如 XAML UnhandledException / fail-fast 前的最后机会)共用,
// 保证崩溃前的原因不留白。
void recordUiFailure(std::string const& report);

// 执行一个 UI 动作并隔离所有异常:
//   page   页面/子系统标识(如 "DownloadPage")
//   action 动作标识(如 "ApplyCoreyunBuilds"),与 page 一起进日志
// 返回 true 表示动作正常完成;false 表示已捕获异常并记录/上报。
// 动作抛异常时调用 sink 通报;onFailure 非空时优先由调用方自行展示。
bool runUiAction(std::string const& page, std::string const& action,
                 std::function<void()> const& body,
                 std::function<void(std::wstring const&)> const& onFailure = nullptr);

// ======================= 取证埋点(诊断) =======================
// 成对阶段计时/全局"最后阶段"标记的单一实现见 core/CCGSLProbe.h
// (放 core 是因为网络拉取、已下载核心清单与整文件 MD5 都在 core 层,
//  这些点同样需要"耗时 + 线程 id + 是否 UI 线程")。
// 这里只做命名空间转发,避免 ui 调用点出现两套名字。
// 用它在用户卡死/闪退后,直接从磁盘日志读出卡在哪一步、卡了多久、哪个线程。

} // namespace ccgsl::ui
