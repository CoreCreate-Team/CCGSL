/*
 * CCGSL - CoreCreateGameServerLauncher
 * Server instance manager.
 * Storage layout:
 *   serverconfig/<name>/CCGSLServerConfig.json  (per-server config;安装目录下)
 *   CCGSL/CCGSL_ServerList.json                 (global list, key CCGSLServerList)
 */
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "CCGSLJsonSafe.h"
#include "CCGSLDeploymentReservation.h"
#include "CCGSLServerConfigLoad.h" // cloud::ServerConfigLoad(缺口修复:读取来源/可否回写)
#include "CCGSLZipUtils.h"
#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

// Process-local entity identity. Never persisted and never derived from a name,
// PID, optional cloud server_id, or allocator address alone.
struct ServerInstanceIdentity final {};
using ServerInstanceToken = std::shared_ptr<const ServerInstanceIdentity>;

class ServerInstanceReadLease
{
public:
    ServerInstanceReadLease() = default;
    ServerInstanceReadLease(ServerInstanceReadLease&&) = default;
    ServerInstanceReadLease& operator=(ServerInstanceReadLease&&) = default;
    explicit operator bool() const { return m_valid && m_lock.owns_lock(); }
private:
    friend class CCGSLServerManager;
    std::shared_lock<std::shared_mutex> m_lock;
    bool m_valid = false;
};

// --- 每服务器配置的默认值与键名(单一来源)---------------------------------
// 默认图标/内存单位原先散在 ServerConfig 初值、fromJson 兜底、createServer 与
// updateServer 的补默认块里(4 份),加一处漏一处就会出现"创建时有图标、
// 编辑后变空"这类不对称。默认值只留这一份,并由 normalizeServerDefaults 兜底。
inline constexpr auto kDefaultServerIcon = "Grass.png";
inline constexpr auto kDefaultMemoryUnit = "M";
// 外部控制器目录:输入键(createServer 的入参,带下划线前缀,只用于传递)与
// 落盘键(写进 extra_data 的名字,读写都看它)是两个不同约定,集中在这里,
// 避免改名时只改到其中一处(读不到目录 → 服务器目录被当成新建的空目录)。
// --- 内存策略的默认值与钳制区间(单一来源;F-415 / F-561 / F-574)-----------
// 为什么只命名、不归一:内存这里**本来就是两套策略**,不是同一规则的抄本 ——
//   * 新建向导(ConfigurePage)默认给 1024/4096(装整合包/大服);
//   * 设置页表单默认 1024/2048(被 scripts/ui_memunit_windows.ps1 用 UI Automation
//     断言着,改数值 = 改可见行为);
//   * AI/MCP 路径按计划给出的 memory_mb 折算:下限 max(1024, mb/2)、上限 max(2048, mb);
//   * 基岩版/文件夹导入用 0/0 当"交给下游兜底"的哨兵(不是"零内存")。
// 于是这里只给每套策略**各自的名字**,数值一字不动;要合并策略是产品决策。
inline constexpr int kMemoryUseDefaultSentinel = 0;      // 0/0 = 交给下游兜底
inline constexpr int kFormMemoryMinDefaultMb = 1024;     // 新建向导默认下限
inline constexpr int kFormMemoryMaxDefaultMb = 4096;     // 新建向导默认上限
inline constexpr int kSettingsMemoryMinDefaultMb = 1024; // 设置页表单默认下限(UIA 断言)
inline constexpr int kSettingsMemoryMaxDefaultMb = 2048; // 设置页表单默认上限(UIA 断言)
inline constexpr int kMemoryUnitMStepMb = 64;            // M 单位下的下限/步进
inline constexpr int kMemoryUnitGStepGb = 1;             // G 单位下的下限/步进
inline constexpr int kAiMemoryDefaultMb = 4096;          // AI 计划未给 memory_mb 时的缺省
inline constexpr int kAiMemoryMinFloorMb = 1024;         // AI 路径下限=max(1024, mb/2)
inline constexpr int kAiMemoryMaxFloorMb = 2048;         // AI 路径上限=max(2048, mb)

// (min_memory, max_memory, memory_unit) 三件套(F-561):这三个值总是同时读、
// 同时写、共享同一条不变量(max≥min、同一单位),改前每处都手写 "M"/0 缺省值。
// 顺带把 -Xms/-Xmx 的形状收成一处(F-574:概览页导出的启动脚本与 core 真实
// 启动各拼一遍,演进时只改一处就会出现"导出的脚本与真实启动不一致")。
struct MemorySpec {
    int minMb = kMemoryUseDefaultSentinel;
    int maxMb = kMemoryUseDefaultSentinel;
    std::string unit = kDefaultMemoryUnit;

    std::string xms() const { return "-Xms" + std::to_string(minMb) + unit; }
    std::string xmx() const { return "-Xmx" + std::to_string(maxMb) + unit; }
};

inline MemorySpec memorySpecFromJson(const json& cfg)
{
    MemorySpec spec;
    spec.minMb = jget(cfg, "min_memory", kMemoryUseDefaultSentinel);
    spec.maxMb = jget(cfg, "max_memory", kMemoryUseDefaultSentinel);
    spec.unit = jget(cfg, "memory_unit", std::string(kDefaultMemoryUnit));
    return spec;
}

inline constexpr auto kExternalDirInputKey = "_external_dir";
inline constexpr auto kExternalDirKey = "external_dir";

struct ServerConfig {
    std::string name;
    std::string coreFileName;
    std::string javaPath;
    int minMemory = 0;
    int maxMemory = 0;
    std::string memoryUnit;                 // "M" | "G"
    std::vector<std::string> jvmArgs;
    std::string outputDecoding;             // utf-8 | GB18030 | ansi
    std::string inputEncoding;              // follow | utf-8 | GB18030 | ansi
    std::string icon = kDefaultServerIcon;
    std::string serverType;                 // "" | forge | neoforge | bedrock | steam
    long long firstStartTime = 0;           // 首次成功启动的 epoch 秒(概览页已运行时间/日历)
    json extraData = json::object();

    json toJson() const;
    static ServerConfig fromJson(const json& obj);
};

// 补齐缺省的 icon / memory_unit:新建(createServer)与更新(updateServer)
// 必须走同一份,否则两条路径的兜底会各自漂移。
inline void normalizeServerDefaults(ServerConfig& cfg)
{
    if (cfg.icon.empty()) {
        cfg.icon = kDefaultServerIcon;
    }
    if (cfg.memoryUnit.empty()) {
        cfg.memoryUnit = kDefaultMemoryUnit;
    }
}

class CCGSLServerManager
{
public:
    static CCGSLServerManager& instance();

    json serverList() const; // array of server config objects

    // Validate; empty string = OK.
    std::string validate(const json& input) const;

    // **只**校验服务器名(空串 = OK)。为什么单独暴露它:
    //   ① 恢复流程(§B10.4 步骤 1)只需要校验**新名字** —— 名字是用户在这次操作里
    //      唯一能改的东西,而 serverDir() 是字符串拼接,名字规则是唯一防线;
    //   ② validate() 校验的是"新建服务器表单"(还要 java_path/内存/核心),拿一个只有
    //      name 的 json 去调它必然报一堆与本次操作无关的错(实测:恢复当场被
    //      "Java 检查: 出错，缺失" 挡住)。名字规则**只有这一份**(validate() 也调它),
    //      不许在别处再抄一遍非法字符/保留名表。
    std::string validateServerName(const std::string& name) const;

    // Create server: mkdir -> global list -> per-server config -> copy core -> (optional) EULA.
    std::string createServer(const json& input, const std::string& corePath, bool acceptEula);

    std::string deleteServer(const std::string& name);
    bool serverExists(const std::string& name) const;
    std::string serverDir(const std::string& name) const;
    // Resolve the effective install directory, including imports saved only in the global list.
    std::string registeredInstallDirectory(const json& registered, std::string& error) const;
    // 外部控制器模式:服务器目录指向用户原文件夹(不复制、不写入)。
    bool isExternalServer(const std::string& name) const;
    json readServerConfig(const std::string& name) const;

    // A lease covers validation AND the caller's IO. CRUD takes the exclusive
    // side before m_listMutex. Do not recursively acquire or upgrade a lease.
    ServerInstanceToken serverInstanceToken(const std::string& name) const;
    ServerInstanceReadLease acquireServerInstance(
        const std::string& name, const ServerInstanceToken& token) const;
    // Legacy restore into an existing folder with no server registration.
    ServerInstanceReadLease acquireUnregisteredServerDirectory(const std::string& name) const;
    bool serverInstanceMatches(const std::string& name,
                               const ServerInstanceToken& token) const;

    // Publish exact-entity/path writer ownership under a SHORT lifecycle/list
    // transaction. The returned handle does not retain either Manager lock.
    DeploymentWriterReservation reserveDeploymentWriter(
        const std::string& name, const ServerInstanceToken& expectedInstance,
        const std::string& installDirectory, std::string& error);

    // ★ 缺口修复(2026-09-22):带**读取来源**的版本。readServerConfig() 保留旧签名
    // (历史回退链一字不变),但它会**静默**回退到全局列表里的同一份拷贝 ——
    // 真机实测:把该服务器配置写成非法 JSON 时,卡片照样正常显示、没有只读提示,
    // 而且下一次保存会把回退内容写回磁盘(覆盖用户那份文件)。
    // 这个版本把"读的是哪一份 / 能不能回写 / 为什么读不出来"一起交出来,
    // 判定在纯逻辑层(core/CCGSLServerConfigLoad.h)⇒ macOS 上可判。
    cloud::ServerConfigLoad readServerConfigEx(const std::string& name) const;

    // Persist a raw per-server config json (per-server file + global list entry).
    bool writeServerConfig(const std::string& name, const json& cfgJson);

    // Edit server: rename -> core change copy -> global list (prepend) -> per-config write.
    std::string updateServer(const std::string& oldName, const json& input,
                             const std::string& newCorePath, bool deleteOldCore,
                             const ServerInstanceToken& expectedInstance = {});

    // Copy core (corePath -> Servers/<name>/<coreFileName>); fromZipDir = extracted modpack dir.
    static bool copyCore(const std::string& corePath, const std::string& coreFileName,
                         const std::string& serverName, const std::string& fromZipDir);

    void setChangeCallback(std::function<void()> cb);
    void notifyChanged();

private:
    friend class CCGSLSteamServerRegistry; // Same lifecycle/list/identity transaction for Steam registrations.
    CCGSLServerManager() = default;

    json readGlobalList() const;
    bool writeGlobalList(const json& list) const;
    std::string deploymentDirectoryForConfig(const std::string& name, const json& config) const;
    // Caller already owns unique lifecycle + list locks; never call this by
    // first taking a shared entity lease and then upgrading it.
    std::string deploymentMutationErrorLocked(const std::string& name,
                                              const std::string& directory) const;

    // 全局列表读改写串行化:UI/后台线程(基岩版创建、MCP/AI 工具)并发
    // 读写 CCGSL_ServerList.json 会造成丢条目(创建基岩版后 Java 服务器
    // 从列表消失的根因)。所有 read-modify-write 入口统一持此锁。
    mutable std::mutex m_listMutex;
    mutable std::shared_mutex m_lifecycleMutex;
    mutable std::mutex m_identityMutex;
    mutable std::map<std::string, ServerInstanceToken> m_instanceTokens;
    DeploymentWriterReservations m_deploymentWriters;

    std::function<void()> m_changeCb;
};

} // namespace ccgsl

namespace ccgsl {

// 存档备份结果(backupWorldSaves 用)。
struct WorldBackupResult
{
    bool ok = false;
    std::string error; // 失败原因;成功为空
    std::string level; // 备份的 level-name(worlds 列表用)
};

// 备份服务器存档(单一实现:MCP backup_server_saves 与概览页共用):
// 读 server.properties 的 level-name,把 level/level_nether/level_the_end
// 复制到临时目录后打包为 destZip(父目录自动创建)。失败返回错误信息。
// progress 为打包进度回调(可为空)。
WorldBackupResult backupWorldSaves(const std::string& serverDir,
                                   const std::string& serverName,
                                   const std::string& destZip,
                                   const ZipProgress& progress = nullptr);

} // namespace ccgsl
