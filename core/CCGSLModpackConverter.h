/*
 * CCGSL - CoreCreateGameServerLauncher
 * 整合包转服务端引擎。
 */
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nlohmann/json.hpp"

namespace ccgsl {

// Fabric 安装器版本(**不是** loader 版本!)。整合包侧下载安装器时传给
// ModpackConvertDownloads.h 的 downloadFabricInstaller。
// 依据(2026-09-18 maven 实测):URL 里的版本号是**安装器**自身的版本;
// 传 loader 版本拼出来的 .../fabric-installer-0.15.11/fabric-installer-0.15.11.jar
// 返回 **404**,而旧代码的回退链里藏着 0.11.2 —— 于是每次安装都白打一次 404
// 请求,真正生效的版本只写在回退链里、对调用方不可见(改 loader 版本也改不动它),
// 而且"版本写错"表现成"成功"。
// 取值:与收敛前**实际生效**的那份一致(0.11.2)→ 安装器行为不变。
// maven 上还有更新的 1.1.1(实测 200),换版本会改变对老 MC 的兼容面,
// 属独立的产品决策,不在本次范围内。
constexpr auto kFabricInstallerVersion = "0.11.2";

using json = nlohmann::json;

// 整合包清单元信息(manifest.json / modrinth.index.json 解析结果)。
struct ModpackMeta {
    std::string kind;         // "curseforge" | "modrinth"
    std::string packName;
    std::string mcVersion;
    std::string loaderType;   // forge | neoforge | fabric
    std::string loaderVersion;
    std::string overridesDir;
};

class CCGSLModpackConverter {
public:
    static CCGSLModpackConverter& instance();

    // 目标名称/模式不再作为参数:两者在实现里都被显式丢弃((void)…),
    // 留着只会让调用方以为"填了就生效"。转换固定按 server 方式产出,
    // 名称取自整合包清单(meta.packName)。
    void startConversion(const std::string& zipPath); // 重入时忽略
    void cancel();                                        // 取消当前任务
    bool active() const;
    double percent() const;            // -1 = 不确定
    std::string statusText() const;
    std::string logBuffer() const;
    bool succeeded() const;
    std::string errorText() const;
    std::string installPath() const;   // 完成后 = CCGSL/ConvertTemp/<packName>
    std::string modpackName() const;
    std::string loaderType() const;    // forge|neoforge|fabric
    std::string mcVersion() const;
    std::string loaderVersion() const;

    using FinishCallback = std::function<void(bool ok, const std::string& error)>;
    void setFinishCallback(FinishCallback cb); // 工作线程回调

private:
    CCGSLModpackConverter() = default;

    void runPipeline(const std::string& zipPath);
    // runPipeline 阶段拆分(每阶段失败时已调用 finish 并返回 false)
    bool phaseValidate(const std::string& zipPath, std::string& sourceZip, std::string& stagingZip);
    bool phaseManifest(std::string& sourceZip, std::string& manifestText, std::string& kind,
                       std::string& tmpMrpack);
    bool phaseParse(const std::string& kind, const std::string& manifestText,
                    const std::string& sourceZip, ModpackMeta& meta, json& cfFiles, json& mrFiles);
    void phaseWorkDir(const std::string& workDir);
    bool phaseOverrides(const std::string& sourceZip, const std::string& workDir,
                        const std::string& overridesDir);
    bool phaseDownloadMods(const ModpackMeta& meta, const json& cfFiles, const json& mrFiles,
                           const std::string& workDir);
    bool phaseFilterMods(const std::string& workDir);
    bool phaseCoreAndLoader(const ModpackMeta& meta, const std::string& workDir);
    bool installFabricLoader(const ModpackMeta& meta, const std::string& workDir,
                             const std::string& javaExe);
    bool installForgeLoader(const ModpackMeta& meta, const std::string& workDir,
                            const std::string& javaExe);
    void finish(bool ok, const std::string& error);
    void log(const std::string& msg);
    void setStatus(double percent, const std::string& status);

    std::thread m_worker;
    std::atomic<bool> m_active{ false };
    std::atomic<bool> m_cancel{ false };
    std::atomic<bool> m_success{ false };
    mutable std::mutex m_mutex;
    std::string m_log, m_status, m_error, m_installPath, m_modpackName, m_loader,
        m_mcVersion, m_loaderVersion;
    double m_percent = -1.0;
    FinishCallback m_finishCb;
};

} // namespace ccgsl
