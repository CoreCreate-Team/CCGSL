#include "pch.h"
#include "CCGSLSteamService.h"

#include "CCGSLAssetRepo.h"
#include "CCGSLCommon.h"
#include "CCGSLChildProcess.h"
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLSteamEgg.h"
#include "CCGSLSteamServerRegistry.h"
#include "CCGSLThreading.h"
#include "CCGSLZipUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <thread>
#include <tlhelp32.h>

namespace ccgsl {

#include "CCGSLSteamServiceDetail.h"

CCGSLSteamService &CCGSLSteamService::instance()
{
    static CCGSLSteamService service;
    return service;
}


// steamcmd 部署两阶段(在部署线程内执行):
// 1) 自更新检查:空运行 +quit,输出经管道实时显示,90 秒超时后终止进程树;
// 2) 部署主运行:最多 3 次尝试(Steam 匿名 appinfo 临时拒绝会偶发失败),
//    按输出判定失败并校验安装产物。
// 返回 (ok, lastError);取消/启动失败等状态经 m_deployCancelled /
// m_deployErrorReported 表达,结果回调与状态复位由 deploy() 统一收尾。


} // namespace ccgsl
