#include "pch.h"
#include "CCGSLServerManager.h"
#include "CCGSLRestoreFlow.h" // P8:改名记账曾用名(纯逻辑单一来源)

#include "CCGSLCommon.h"
#include "CCGSLBackupFilter.h" // cloud::extraDataPreserved:extra_data 不变量的判定(纯逻辑)
#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLServerProcess.h"
#include "CCGSLSchedulerFileTransition.h"
#include "CCGSLZipUtils.h"

#include <filesystem>

namespace ccgsl {

using namespace serverManagerDetail;

json ServerConfig::toJson() const
{
    return json{
        {"name", name},
        {"core_file_name", coreFileName},
        {"java_path", javaPath},
        {"min_memory", minMemory},
        {"max_memory", maxMemory},
        {"memory_unit", memoryUnit},
        {"jvm_arg", jvmArgs},
        {"output_decoding", outputDecoding},
        {"input_encoding", inputEncoding},
        {"icon", icon},
        {"server_type", serverType},
        {"first_start_time", firstStartTime},
        {"extra_data", extraData},
    };
}

ServerConfig ServerConfig::fromJson(const json& obj)
{
    ServerConfig c;
    // Total reads: mismatched field types in real configs must never throw
    // (a throw here propagates into detached threads -> std::terminate).
    c.name = ccgsl::jget(obj, "name", std::string());
    c.coreFileName = ccgsl::jget(obj, "core_file_name", std::string());
    c.javaPath = ccgsl::jget(obj, "java_path", std::string());
    c.minMemory = static_cast<int>(ccgsl::jget(obj, "min_memory", 0LL));
    c.maxMemory = static_cast<int>(ccgsl::jget(obj, "max_memory", 0LL));
    c.memoryUnit = ccgsl::jget(obj, "memory_unit", std::string());
    if (obj.is_object() && obj.contains("jvm_arg") && obj["jvm_arg"].is_array()) {
        for (const auto& v : obj["jvm_arg"]) {
            if (v.is_string()) {
                c.jvmArgs.push_back(v.get<std::string>());
            }
        }
    }
    c.outputDecoding = ccgsl::jget(obj, "output_decoding", std::string());
    c.inputEncoding = ccgsl::jget(obj, "input_encoding", std::string());
    c.icon = ccgsl::jget(obj, "icon", std::string(kDefaultServerIcon));
    c.serverType = ccgsl::jget(obj, "server_type", std::string());
    c.firstStartTime = ccgsl::jget(obj, "first_start_time", 0LL);
    if (obj.is_object() && obj.contains("extra_data") && obj["extra_data"].is_object()) {
        c.extraData = obj["extra_data"];
    }
    return c;
}

CCGSLServerManager& CCGSLServerManager::instance()
{
    static CCGSLServerManager manager;
    return manager;
}

json CCGSLServerManager::readGlobalList() const
{
    const std::string content = readFile(kGlobalListPath);
    if (content.empty()) {
        return json::array();
    }
    try {
        auto root = json::parse(content);
        if (root.is_object() && root.contains(kGlobalListKey) && root[kGlobalListKey].is_array()) {
            return root[kGlobalListKey];
        }
    } catch (...) {
    }
    return json::array();
}

bool CCGSLServerManager::writeGlobalList(const json& list) const
{
    json root;
    root[kGlobalListKey] = list;
    return writeFile(kGlobalListPath, root.dump(2));
}

json CCGSLServerManager::serverList() const
{
    return readGlobalList();
}

bool CCGSLServerManager::serverExists(const std::string& name) const
{
    std::error_code ec;
    // A directory alone is NOT an existing server: the Fabric installer
    // pre-creates the server dir before createServer runs, and a half-made
    // dir must not block creation. Require the per-server config file.
    // 配置存于 serverconfig/<name>/(服务器目录保持纯净);也认历史布局
    // ServersConfig/<name>/ 与服务器目录内的 CCGSLServerConfig.json。
    // 路径必须经 UTF-8 → 宽字符构造:窄字符串直转 filesystem::path 会按
    // ANSI 码页解码,中文服务器名可能直接抛 codepage 异常。
    const std::filesystem::path cfgPath = std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::perServerConfigPath(name)));
    if (std::filesystem::exists(cfgPath, ec)) {
        return true;
    }
    const std::filesystem::path legacyCfgPath = std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::legacyPerServerConfigPath(name)));
    if (std::filesystem::exists(legacyCfgPath, ec)) {
        return true;
    }
    const std::filesystem::path legacyPath = std::filesystem::path(
        ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + name + "/" + kPerServerConfigName));
    if (std::filesystem::exists(legacyPath, ec)) {
        return true;
    }
    // Also treat a stale global-list entry as an existing server so the
    // list cannot accumulate duplicates.
    const json list = readGlobalList();
    if (list.is_array()) {
        for (const auto& entry : list) {
            if (entry.is_object() && jget(entry, "name", std::string()) == name) {
                return true;
            }
        }
    }
    return false;
}

std::string CCGSLServerManager::serverDir(const std::string& name) const
{
    // 外部控制器模式:配置里记录 external_dir 时,服务器目录 = 用户原文件夹
    // (CCGSL 不复制、不写入,仅负责启动/停止/终端转发)。
    // 注意:此处直接读元配置,不能经 readServerConfig(其历史布局回退分支会
    // 反过来调 serverDir,形成递归)。
    const std::string metaContent = readFile(ccgsl::perServerConfigPath(name));
    if (!metaContent.empty()) {
        try {
            const auto cfg = json::parse(metaContent);
            if (cfg.is_object() && cfg.contains("extra_data") && cfg["extra_data"].is_object()) {
                const std::string ext = jget(cfg["extra_data"], kExternalDirKey, std::string());
                if (!ext.empty()) {
                    return ext;
                }
            }
        } catch (...) {
        }
    }
    return ccgsl::serverRootDir() + "/" + name;
}

std::string CCGSLServerManager::registeredInstallDirectory(const json& registered,
                                                          std::string& error) const
{
    error.clear();
    const std::string name = jget(registered, "name", std::string());
    const auto config = readServerConfig(name);
    const auto localExtra = jget(config, "extra_data", json::object());
    const auto listedExtra = jget(registered, "extra_data", json::object());
    for (const auto* extra : {&localExtra, &listedExtra}) {
        if (extra->contains(kExternalDirKey) && !extra->at(kExternalDirKey).is_string()) {
            error = "服务器目录设置无效，请重新选择服务器文件夹。";
            return {};
        }
    }
    const auto local = jget(localExtra, kExternalDirKey, std::string());
    if (!local.empty()) return local;
    const auto listed = jget(listedExtra, kExternalDirKey, std::string());
    return listed.empty() ? serverDir(name) : listed;
}

bool CCGSLServerManager::isExternalServer(const std::string& name) const
{
    const json cfg = readServerConfig(name);
    if (!cfg.is_object() || !cfg.contains("extra_data") || !cfg["extra_data"].is_object()) {
        return false;
    }
    return !jget(cfg["extra_data"], kExternalDirKey, std::string()).empty();
}

cloud::ServerConfigLoad CCGSLServerManager::readServerConfigEx(const std::string& name) const
{
    // 三条磁盘候选 + 全局列表条目:判定全在纯逻辑层(core/CCGSLServerConfigLoad.h),
    // 这里只负责把三份**原文**取出来、把同名全局条目找出来。
    // 为什么用 readFile(而不是 readFileEx):历史 readServerConfig 就是这么读的
    // (打不开与空文件都返回空串)⇒ 行为逐字不变,只有"静默 vs 说出来 + 禁止回写"变了。
    const std::string perServerText = readFile(ccgsl::perServerConfigPath(name));
    const std::string legacyText = readFile(ccgsl::legacyPerServerConfigPath(name));
    const std::string serverDirText = readFile(serverDir(name) + "/" + kPerServerConfigName);
    json globalEntry = json::object();
    const json list = readGlobalList();
    if (list.is_array()) {
        for (const auto& entry : list) {
            if (entry.is_object() && jget(entry, "name", std::string()) == name) {
                globalEntry = entry;
                break;
            }
        }
    }
    return cloud::resolveServerConfigLoad(perServerText, legacyText, serverDirText, globalEntry,
                                          ccgsl::perServerConfigPath(name));
}

json CCGSLServerManager::readServerConfig(const std::string& name) const
{
    // 旧签名保留(30 处调用点不动):回退链与从前逐字一致 —— 新位置 → 旧位置
    // → 服务器目录 → 全局列表里的同名条目 → 空对象。
    // 需要"这份是从哪来的 / 能不能回写"的调用方走 readServerConfigEx()
    // (卡片只读提示与写入闸门都在那里,见方法头的缺口修复说明)。
    return readServerConfigEx(name).cfg;
}

ServerInstanceToken CCGSLServerManager::serverInstanceToken(const std::string& name) const
{
    {
        std::lock_guard<std::mutex> identities(m_identityMutex);
        const auto it = m_instanceTokens.find(name);
        if (it != m_instanceTokens.end()) return it->second;
    }
    std::shared_lock<std::shared_mutex> lifecycle(m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock() || name.empty() || !serverExists(name)) return {};
    std::lock_guard<std::mutex> identities(m_identityMutex);
    auto& token = m_instanceTokens[name];
    if (!token) token = std::make_shared<ServerInstanceIdentity>();
    return token;
}

bool CCGSLServerManager::serverInstanceMatches(
    const std::string& name, const ServerInstanceToken& token) const
{
    std::lock_guard<std::mutex> identities(m_identityMutex);
    const auto it = m_instanceTokens.find(name);
    return token && it != m_instanceTokens.end() && it->second == token;
}

std::string CCGSLServerManager::deploymentDirectoryForConfig(
    const std::string& name, const json& config) const
{
    const auto externalInput = jget(config, kExternalDirInputKey, std::string());
    if (!externalInput.empty()) return externalInput;
    const auto extra = jget(config, "extra_data", json::object());
    const auto external = jget(extra, kExternalDirKey, std::string());
    return external.empty() ? serverRootDir() + "/" + name : external;
}

std::string CCGSLServerManager::deploymentMutationErrorLocked(
    const std::string& name, const std::string& directory) const
{
    return m_deploymentWriters.mutationError(name, fsPath(directory));
}

DeploymentWriterReservation CCGSLServerManager::reserveDeploymentWriter(
    const std::string& name, const ServerInstanceToken& expectedInstance,
    const std::string& installDirectory, std::string& error)
{
    error.clear();
    std::unique_lock<std::shared_mutex> lifecycle(m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock()) {
        error = "服务器正忙，请等待当前操作完成后重试。"; return {};
    }
    std::lock_guard<std::mutex> listLock(m_listMutex);
    if (!expectedInstance || !serverExists(name) || !serverInstanceMatches(name, expectedInstance)) {
        error = "服务器登记已变化，未开始部署，请刷新后重试。"; return {};
    }
    std::filesystem::path actual, requested;
    json registered = {{"name", name}};
    for (const auto& entry : readGlobalList()) {
        if (jget(entry, "name", std::string()) == name) { registered = entry; break; }
    }
    const auto directory = registeredInstallDirectory(registered, error);
    if (directory.empty()
        || !deploymentReservationDetail::canonicalPath(fsPath(directory), actual, error)
        || !deploymentReservationDetail::canonicalPath(fsPath(installDirectory), requested, error)) return {};
    if (!deploymentReservationDetail::containsPath(actual, requested)
        || !deploymentReservationDetail::containsPath(requested, actual)) {
        error = "部署目录与服务器登记不一致，未开始部署。"; return {};
    }
    return m_deploymentWriters.reserve(name, expectedInstance, requested, error);
}

ServerInstanceReadLease CCGSLServerManager::acquireServerInstance(
    const std::string& name, const ServerInstanceToken& token) const
{
    ServerInstanceReadLease lease;
    lease.m_lock = std::shared_lock<std::shared_mutex>(m_lifecycleMutex, std::try_to_lock);
    if (lease.m_lock.owns_lock()) lease.m_valid = serverInstanceMatches(name, token);
    return lease;
}

ServerInstanceReadLease CCGSLServerManager::acquireUnregisteredServerDirectory(
    const std::string& name) const
{
    ServerInstanceReadLease lease;
    lease.m_lock = std::shared_lock<std::shared_mutex>(m_lifecycleMutex, std::try_to_lock);
    if (lease.m_lock.owns_lock()) lease.m_valid = !serverExists(name);
    return lease;
}

bool CCGSLServerManager::writeServerConfig(const std::string& name, const json& cfgJson)
{
    // 全局列表读改写与 createServer/deleteServer/updateServer 串行化,
    // 防止并发写丢失条目(数据丢失根因修复)。
    std::lock_guard<std::mutex> lock(m_listMutex);

    // ★ 缺口修复:磁盘上那份每服务器配置**读不出来**时**拒绝写入**。
    //   为什么必须在这里拦:读路径会回退到全局列表里的同一份拷贝,于是
    //   "read → 改 → write" 的 write 会把**回退内容**写到用户那份(损坏的)文件上
    //   —— 用户原始的字节被静默覆盖。要求原话:"不许在这种情况下用回退内容去
    //   覆盖用户的磁盘文件"。响亮地说出来 + 一个字节都不写。
    //   注意边界:文件**不存在**是正常的新建/导入路径 ⇒ allowWriteBack 仍为 true。
    {
        const cloud::ServerConfigLoad load = readServerConfigEx(name);
        if (!load.allowWriteBack) {
            CCGSLLogger::instance().warning("writeServerConfig 拒绝写入(磁盘配置读不出来,"
                                            "拒绝用回退内容覆盖用户文件): " + name + " detail="
                                            + load.detail);
            return false;
        }
    }

    // ★ 不变量(SPEC §B8.3 点名的唯一风险;判据 = cloud::extraDataPreserved):
    //   "改服务器设置"必须 read → 改 → write。**从零构造 ServerConfig 再写**会把整份
    //   extra_data 静默换掉 —— 丢的不只是每服务器备份内容选择(extra_data.backup_content),
    //   还有 external_dir(外部控制器目录,丢了服务器会指到别处)、server_id、
    //   server_names(改名归类)、stop_command……用户完全看不到。
    //   当天全仓的写者都合规(ConfigurePageDetail.h 与 CCGSLServerProcessDetail.h:15
    //   都是"读出来改"),所以这里正常路径零输出。
    //   为什么只告警不拒绝:整份替换在"新建/导入"等场景是合法的,拦会把那些路径打挂;
    //   而 extraDataPreserved() 能精确说出丢了哪几个键 —— 让它响亮可查就够了。
    {
        const json onDisk = readServerConfig(name);
        std::string lost;
        if (!cloud::extraDataPreserved(onDisk, cfgJson, lost)) {
            CCGSLLogger::instance().warning(
                "writeServerConfig 丢了 extra_data 的键(必须 read → 改 → write): " + name
                + " lost=" + lost);
        }
    }

    // 1. global list entry (same name → replace in place)
    json globalList = readGlobalList();
    bool found = false;
    for (auto& entry : globalList) {
        if (entry.is_object() && jget(entry, "name", std::string()) == name) {
            entry = cfgJson;
            found = true;
            break;
        }
    }
    if (found && !writeGlobalList(globalList)) {
        return false;
    }
    // 2. per-server config(serverconfig/<name>/,服务器目录保持纯净;
    //    only-global 模式跳过)。
    const std::string singlePath = ccgsl::perServerConfigPath(name);
    if (!onlyGlobalConfig() && !writeFile(singlePath, cfgJson.dump(2))) {
        return false;
    }
    return true;
}

std::string CCGSLServerManager::validate(const json& input) const
{
    std::vector<std::string> errors;
    const bool isSteam = jget(input, "server_type", std::string()) == "steam";
    const bool isCustom = jget(input, "server_type", std::string()) == "custom";
    const bool skipJavaMem = isSteam || isCustom;
    const std::string javaPath = jget(input, "java_path", std::string());
    if (!skipJavaMem && javaPath.empty()) {
        errors.push_back("Java 检查: 出错，缺失");
    }
    const long long minV = jget(input, "min_memory", 0LL);
    const long long maxV = jget(input, "max_memory", 0LL);
    if (!skipJavaMem) {
        const bool hasMin = input.is_object() && input.contains("min_memory");
        const bool hasMax = input.is_object() && input.contains("max_memory");
        if (!hasMin || !hasMax) {
            errors.push_back("内存检查: 出错, 内容为空");
        } else if (minV > maxV) {
            errors.push_back("内存检查: 出错, 最小内存必须小于等于最大内存");
        }
    }
    if (!isSteam && jget(input, "core_file_name", std::string()).empty()) {
        errors.push_back("核心检查: 出错，缺失");
    }
    const std::string nameError = validateServerName(jget(input, "name", std::string()));
    if (!nameError.empty()) {
        errors.push_back(nameError);
    }
    std::string result;
    for (const auto& e : errors) {
        if (!result.empty()) {
            result += "\n";
        }
        result += e;
    }
    return result;
}

bool CCGSLServerManager::copyCore(const std::string& corePath, const std::string& coreFileName,
                                  const std::string& serverName, const std::string& fromZipDir)
{
    const std::string targetDir = ccgsl::serverRootDir() + "/" + serverName;
    // 宽路径:中文服务器名下窄字符串构造 path 会按 ANSI 码页解码而抛异常。
    const std::filesystem::path targetDirW = std::filesystem::path(ccgsl::utf8ToWide(targetDir));
    if (!fromZipDir.empty()) {
        // Modpack: recursively copy extracted directory content.
        std::error_code ec;
        std::filesystem::create_directories(targetDirW, ec);
        for (const auto& entry : std::filesystem::directory_iterator(ccgsl::fsPath(fromZipDir), ec)) {
            if (ec) {
                return false;
            }
            const std::string dst = targetDir + "/" + ccgsl::fsFileNameUtf8(entry.path());
            if (entry.is_directory()) {
                // UTF-8/宽路径步进:path::string() 是 ANSI 转换,emoji 等字符抛 1113。
                if (!copyDirRecursive(ccgsl::fsPathUtf8(entry.path()), dst)) {
                    return false;
                }
            } else {
                std::filesystem::copy_file(entry.path(),
                                           std::filesystem::path(ccgsl::utf8ToWide(dst)),
                                           std::filesystem::copy_options::overwrite_existing, ec);
                if (ec) {
                    return false;
                }
            }
        }
        return true;
    }
    // Single file copy.
    std::error_code ec;
    std::filesystem::create_directories(targetDirW, ec);
    const std::string dst = targetDir + "/" + coreFileName;
    std::filesystem::copy_file(ccgsl::utf8ToWide(corePath),
                               std::filesystem::path(ccgsl::utf8ToWide(dst)),
                               std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

std::string CCGSLServerManager::createServer(const json& input, const std::string& corePath,
                                             bool acceptEula)
{
    const std::string name = jget(input, "name", std::string());
    // 列表读改写串行化:基岩版创建跑在工作线程,与 UI 线程并发写
    // 全局列表会互相覆盖(丢服务器条目)。
    std::unique_lock<std::shared_mutex> lifecycle(m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock()) return "服务器正忙，请等待当前操作完成后重试。";
    std::unique_lock<std::mutex> listLock(m_listMutex);
    if (const auto error = deploymentMutationErrorLocked(name, deploymentDirectoryForConfig(name, input));
        !error.empty()) return error;
    if (serverExists(name)) {
        return "已存在同名服务器！请更改服务器名。";
    }
    // 外部控制器模式:服务器目录即用户原文件夹,不创建/不写入/不删除。
    const bool external =
        input.is_object() && input.contains(kExternalDirInputKey)
        && input[kExternalDirInputKey].is_string()
        && !input[kExternalDirInputKey].get<std::string>().empty();

    scheduler_files::SchedulerFileTransition schedulerFiles({
        fsPath(kServersConfigDir), fsPath(kLegacyServersConfigDir), fsPath(serverRootDir())});
    std::string schedulerError;
    if (!schedulerFiles.retire(fsPath(name), schedulerError))
        return schedulerError.empty() ? "计划任务归档失败，服务器未创建。" : schedulerError;
    bool registrationWriteAttempted = false;
    const auto taskFailure = [&](const std::string& reason) {
        // A failed write may already have published a partial new record.
        // Never put an old entity's commands back beneath that record.
        if (registrationWriteAttempted) {
            schedulerFiles.commit();
            return reason + "；部分服务器配置可能保留，旧计划任务已归档，未附加到新服务器。";
        }
        std::string restoreError;
        return schedulerFiles.rollback(restoreError) ? reason
            : reason + "；计划任务未能自动还原，原始归档已保留。";
    };

    // 失败回滚:从全局列表移除该条目;外部模式绝不触碰用户文件夹。
    const auto rollback = [&]() {
        std::error_code ec;
        json list = readGlobalList();
        if (list.is_array()) {
            for (size_t i = 0; i < list.size(); ++i) {
                if (jget(list[i], "name", std::string()) == name) {
                    list.erase(i);
                    break;
                }
            }
            writeGlobalList(list);
        }
        if (!external) {
            std::filesystem::remove_all(
                std::filesystem::path(ccgsl::utf8ToWide(serverDir(name))), ec);
        } else {
            const std::filesystem::path cfgPath(
                ccgsl::utf8ToWide(ccgsl::perServerConfigPath(name)));
            std::filesystem::remove(cfgPath, ec);
            std::filesystem::remove(cfgPath.parent_path(), ec);
            ec.clear();
        }
    };

    ServerConfig cfg = ServerConfig::fromJson(input);
    cfg.name = name;
    normalizeServerDefaults(cfg);

    // 1. mkdir(宽路径:中文服务器名不能经窄字符串直转 path);外部模式跳过。
    std::error_code ec;
    if (!external) {
        std::filesystem::create_directories(
            std::filesystem::path(ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + name)), ec);
        if (ec) {
            return taskFailure("创建服务器文件夹失败");
        }
    }

    // 2. global list (upsert: replace any stale same-name entry)
    json globalList = readGlobalList();
    if (globalList.is_array()) {
        for (size_t i = 0; i < globalList.size();) {
            if (globalList[i].is_object() && jget(globalList[i], "name", std::string()) == name) {
                globalList.erase(i);
            } else {
                ++i;
            }
        }
    } else {
        globalList = json::array();
    }
    globalList.push_back(cfg.toJson());
    registrationWriteAttempted = true;
    if (!writeGlobalList(globalList)) {
        if (!external) {
            std::filesystem::remove_all(
                std::filesystem::path(ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + name)), ec);
        }
        return taskFailure("写入全局配置失败");
    }

    // 3. per-server config (skipped in only-global mode)
    const std::string singlePath = ccgsl::perServerConfigPath(name);
    if (!onlyGlobalConfig() && !writeFile(singlePath, cfg.toJson().dump(2))) {
        rollback();
        return taskFailure("写入服务器配置失败");
    }

    // 4. copy core (skipped when the core already lives in the server dir,
    // e.g. after a Fabric vanilla-jar pre-download).
    // Guard: a 0-byte/partial core (failed download that looked successful)
    // would make the server die instantly on launch.
    const std::string fromZipDir = jget(input, "_from_zip_dir", std::string());
    if (!corePath.empty() && fromZipDir.empty() && fileSize(corePath) <= 0) {
        rollback();
        return taskFailure("核心文件为空（下载不完整），请重新下载后再导入");
    }
    if (!corePath.empty() && !copyCore(corePath, cfg.coreFileName, name, fromZipDir)) {
        rollback();
        return taskFailure("复制服务器核心失败");
    }

    // 5. auto-accept EULA(外部模式绝不写入用户文件夹)。
    if (acceptEula && !external) {
        writeFile(serverDir(name) + "/eula.txt", "eula=true\n");
    }

    schedulerFiles.commit();
    {
        std::lock_guard<std::mutex> identities(m_identityMutex);
        m_instanceTokens[name] = std::make_shared<ServerInstanceIdentity>();
    }
    listLock.unlock();
    lifecycle.unlock();
    CCGSL_LOG_INFO("服务器已创建: " + name);
    notifyChanged();
    return std::string();
}

std::string CCGSLServerManager::deleteServer(const std::string& name)
{
    std::unique_lock<std::shared_mutex> lifecycle(m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock()) return "服务器正忙，请等待当前操作完成后重试。";
    std::unique_lock<std::mutex> listLock(m_listMutex);
    if (!serverExists(name)) {
        return "服务器不存在";
    }
    if (const auto error = deploymentMutationErrorLocked(name, serverDir(name)); !error.empty()) return error;
    const bool external = isExternalServer(name);
    const std::string directory = serverDir(name);
    scheduler_files::SchedulerFileTransition schedulerFiles({
        fsPath(kServersConfigDir), fsPath(kLegacyServersConfigDir), fsPath(serverRootDir())});
    std::string schedulerError;
    if (!schedulerFiles.retire(fsPath(name), schedulerError))
        return schedulerError.empty() ? "计划任务归档失败，服务器未删除。" : schedulerError;
    json globalList = readGlobalList();
    for (size_t i = 0; i < globalList.size(); ++i) {
        if (jget(globalList[i], "name", std::string()) == name) {
            globalList.erase(i);
            break;
        }
    }
    if (!writeGlobalList(globalList)) {
        std::string restoreError;
        return schedulerFiles.rollback(restoreError) ? "写入全局配置失败，服务器未删除。"
            : "写入全局配置失败，服务器未删除；计划任务未能自动还原，原始归档已保留。";
    }
    schedulerFiles.commit();
    {
        std::lock_guard<std::mutex> identities(m_identityMutex);
        m_instanceTokens.erase(name); // Invalidate the removed entity before IO.
    }
    std::error_code ec;
    // 外部控制器模式绝不删除用户文件夹:仅移除 CCGSL 自己的记录。
    if (!external) {
        std::filesystem::remove_all(
            std::filesystem::path(ccgsl::utf8ToWide(directory)), ec);
    }
    // 每服务器配置存于 serverconfig/<name>/(受保护目录;旧位置在服务器目录内,随目录一并删除)。
    {
        const std::filesystem::path cfgPath(
            ccgsl::utf8ToWide(ccgsl::perServerConfigPath(name)));
        std::filesystem::remove(cfgPath, ec);
        ec.clear();
        // 配置删除后清理空的 serverconfig/<name>/ 目录(失败静默)。
        std::filesystem::remove(cfgPath.parent_path(), ec);
        ec.clear();
    }
    listLock.unlock();
    lifecycle.unlock();
    CCGSL_LOG_INFO("服务器已删除: " + name);
    notifyChanged();
    return std::string();
}

std::string CCGSLServerManager::validateServerName(const std::string& name) const
{
    // 这条判定原来是 validate() 里内嵌的一段;抽出来是为了让"恢复为新服务器"的定名步骤
    // 只校验名字(判据:名字规则只有这一份 —— validate() 也走它)。
    std::string nameError = "服务器名称检查: 出错";
    if (name.empty()) {
        nameError += "，未填写";
        return nameError;
    }
    if (std::find(kIllegalNames.begin(), kIllegalNames.end(), toLower(name)) != kIllegalNames.end()) {
        nameError += "，名称与操作系统冲突";
        return nameError;
    }
    for (const auto& ch : kIllegalChars) {
        if (name.find(ch) != std::string::npos) {
            nameError += "，名称含有不合法字符";
            return nameError;
        }
    }
    return std::string();
}

std::string CCGSLServerManager::updateServer(const std::string& oldName, const json& input,
                                             const std::string& newCorePath, bool deleteOldCore,
                                             const ServerInstanceToken& expectedInstance)
{
    std::unique_lock<std::shared_mutex> lifecycle(m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock()) return "服务器正忙，请等待当前操作完成后重试。";
    if (expectedInstance && !serverInstanceMatches(oldName, expectedInstance))
        return "服务器已删除或被替换，请重新打开详情。";
    // Query the process before taking the list lock: launch may hold its
    // process mutex while persisting configuration under that list lock.
    const std::string requestedName = jget(input, "name", std::string());
    if (requestedName != oldName && CCGSLServerProcess::instance().isRunning(oldName))
        return "请先停止服务器，再修改名称。";
    std::unique_lock<std::mutex> listLock(m_listMutex);
    ServerConfig cfg = ServerConfig::fromJson(input);
    normalizeServerDefaults(cfg);

    if (!serverExists(oldName)) {
        return "服务器不存在";
    }
    if (cfg.name != oldName && serverExists(cfg.name)) {
        return "已存在同名服务器！请更改服务器名。";
    }
    if (const auto error = deploymentMutationErrorLocked(oldName, serverDir(oldName)); !error.empty()) return error;
    if (const auto error = deploymentMutationErrorLocked(cfg.name, deploymentDirectoryForConfig(cfg.name, input));
        !error.empty()) return error;

    const json oldCfg = readServerConfig(oldName);
    const std::string oldCoreFileName = jget(oldCfg, "core_file_name", std::string());
    const bool external = isExternalServer(oldName);

    const bool renameRequested = cfg.name != oldName;
    ServerInstanceToken previousToken;
    {
        std::lock_guard<std::mutex> identities(m_identityMutex);
        const auto tokenIt = m_instanceTokens.find(oldName);
        if (tokenIt != m_instanceTokens.end()) previousToken = tokenIt->second;
    }
    bool updateSucceeded = false;
    bool renameMutationStarted = false;
    // The pre-existing update path can fail after a physical rename. Preserve
    // the draft but fail closed on its old entity handle in that case.
    struct RenameIdentityGuard {
        std::function<void()> finish;
        ~RenameIdentityGuard() { finish(); }
    } identityGuard{[&]() {
        if (renameRequested && renameMutationStarted && !updateSucceeded) {
            std::lock_guard<std::mutex> identities(m_identityMutex);
            m_instanceTokens.erase(oldName);
        }
    }};

    scheduler_files::SchedulerFileTransition schedulerFiles({
        fsPath(kServersConfigDir), fsPath(kLegacyServersConfigDir), fsPath(serverRootDir())});
    if (renameRequested) {
        std::string schedulerError;
        if (!schedulerFiles.migrate(fsPath(oldName), fsPath(cfg.name), schedulerError))
            return schedulerError.empty() ? "计划任务迁移失败，未完成改名。" : schedulerError;
    }

    // 1. rename first(宽路径:中文服务器名不能经窄字符串直转 path)。
    // 外部控制器模式绝不重命名用户文件夹:仅改 CCGSL 记录名。
    std::error_code ec;
    if (cfg.name != oldName) {
        if (!external) {
            std::filesystem::rename(
                std::filesystem::path(ccgsl::utf8ToWide(serverDir(oldName))),
                std::filesystem::path(ccgsl::utf8ToWide(ccgsl::serverRootDir() + "/" + cfg.name)), ec);
            if (ec) {
                std::string restoreError;
                if (schedulerFiles.rollback(restoreError)) return "重命名服务器文件夹失败";
                renameMutationStarted = true;
                return "重命名服务器文件夹失败；计划任务未能自动还原，原始归档已保留。";
            }
            renameMutationStarted = true;
        }
        // External folders stay untouched, but the following metadata rename
        // can still leave a partially moved record on an IO failure.
        renameMutationStarted = true;
        // 元配置同步改名(serverconfig/<old>/ → serverconfig/<new>/)。
        const std::filesystem::path newCfgPath(
            ccgsl::utf8ToWide(ccgsl::perServerConfigPath(cfg.name)));
        std::filesystem::create_directories(newCfgPath.parent_path(), ec);
        ec.clear();
        std::filesystem::rename(
            std::filesystem::path(ccgsl::utf8ToWide(ccgsl::perServerConfigPath(oldName))),
            newCfgPath, ec);
        ec.clear();
    }

    // ★ P8(改名归属,SPEC §B12.6 第 3 条 / §B11 判据 9a-9f):
    //   改名时**必须**在 extra_data 里留两样东西,否则云端那份旧备份会变成
    //   "没有归属"的孤儿(用户看到的是"我的备份不见了"):
    //     ① server_id:稳定身份,不随显示名变化(判据 9f:改名前后的包 serverId 相同);
    //        调用方(各页面的"读出来改"路径)通常会带着它,但历史/导入路径可能丢
    //        ⇒ 从旧配置里**继承**过来。**绝不新造**:没有就是没有。
    //     ② server_names[]:曾用名表,append 旧名(幂等;卡片按 当前名 ∪ 曾用名 分组,
    //        判据 9a/9d)。改名时对旧备份**什么都不做**(不改云端、不改本地记录)。
    if (cfg.name != oldName) {
        const json oldExtra = (oldCfg.contains("extra_data") && oldCfg["extra_data"].is_object())
            ? oldCfg["extra_data"]
            : json::object();
        if (!cfg.extraData.is_object()) {
            cfg.extraData = json::object();
        }
        if (jget(cfg.extraData, "server_id", std::string()).empty()) {
            const std::string inherited = jget(oldExtra, "server_id", std::string());
            if (!inherited.empty()) {
                cfg.extraData["server_id"] = inherited;
                CCGSL_LOG_INFO("改名继承 server_id: " + oldName + " -> " + cfg.name);
            }
        }
        if (cloud::appendFormerServerNameInExtraData(cfg.extraData, oldName, cfg.name)) {
            CCGSL_LOG_INFO("改名记账曾用名: " + oldName + " -> " + cfg.name);
        }
    }

    // 2. core change copy. Forge/NeoForge 自动安装会把新核心(shim)直接
    // 写入服务器目录,此时 newCorePath 为空;目标文件已存在则无需复制。    // 外部模式不改动核心文件(换核心走核心复制分支,但外部目录只读处理:
    // 与改名同理,保持用户文件夹原样)。
    if (!external && cfg.coreFileName != oldCoreFileName) {
        const std::string dst = serverDir(cfg.name) + "/" + cfg.coreFileName;
        if (!fileExists(dst)) {
            if (newCorePath.empty() || !fileExists(newCorePath)) {
                return "新的核心文件不存在";
            }
            std::filesystem::copy_file(std::filesystem::path(ccgsl::utf8ToWide(newCorePath)),
                                       std::filesystem::path(ccgsl::utf8ToWide(dst)),
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                return "复制新核心失败";
            }
        }
        if (deleteOldCore) {
            std::filesystem::remove(
                std::filesystem::path(ccgsl::utf8ToWide(serverDir(cfg.name) + "/" + oldCoreFileName)),
                ec);
        }
    }

    // 3. global list: remove old entry, prepend new config
    json globalList = readGlobalList();
    for (size_t i = 0; i < globalList.size(); ++i) {
        if (jget(globalList[i], "name", std::string()) == oldName) {
            globalList.erase(i);
            break;
        }
    }
    globalList.insert(globalList.begin(), cfg.toJson());
    if (!writeGlobalList(globalList)) {
        return "写入全局配置失败";
    }

    // 4. per-server config (skipped in only-global mode)
    const std::string singlePath = ccgsl::perServerConfigPath(cfg.name);
    if (!onlyGlobalConfig() && !writeFile(singlePath, cfg.toJson().dump(2))) {
        return "写入服务器配置失败";
    }

    if (renameRequested) {
        schedulerFiles.commit();
        std::lock_guard<std::mutex> identities(m_identityMutex);
        m_instanceTokens.erase(oldName);
        if (previousToken) m_instanceTokens[cfg.name] = previousToken;
    }
    updateSucceeded = true;
    listLock.unlock();
    lifecycle.unlock();
    CCGSL_LOG_INFO("服务器已更新: " + cfg.name);
    notifyChanged();
    return std::string();
}

void CCGSLServerManager::setChangeCallback(std::function<void()> cb)
{
    m_changeCb = std::move(cb);
}

void CCGSLServerManager::notifyChanged()
{
    if (m_changeCb) {
        m_changeCb();
    }
}

} // namespace ccgsl

namespace ccgsl {

WorldBackupResult backupWorldSaves(const std::string& serverDir,
                                   const std::string& serverName,
                                   const std::string& destZip,
                                   const ZipProgress& progress)
{
    WorldBackupResult r;
    // 存档目录:server.properties 的 level-name + 地狱/末地。
    std::string level = "world";
    {
        const auto props =
            ccgsl::parseKeyValueLines(readFile(serverDir + "/server.properties"));
        const auto it = props.find("level-name");
        if (it != props.end() && !it->second.empty()) {
            level = it->second;
        }
    }
    r.level = level;

    const std::string tempDir = dataPath("CCGSL/BackupTemp_" + serverName);
    removePath(tempDir);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8ToWide(tempDir)), ec);
    bool copied = true;
    for (const auto& sub : {level, level + "_nether", level + "_the_end"}) {
        const std::string from = serverDir + "/" + sub;
        if (fileExists(from) && !copyPath(from, tempDir + "/" + sub)) {
            copied = false;
            break;
        }
    }
    if (!copied) {
        removePath(tempDir);
        r.error = "复制存档目录失败";
        return r;
    }
    std::filesystem::create_directories(
        std::filesystem::path(utf8ToWide(destZip)).parent_path(), ec);
    if (!zipDirectoryEx(tempDir, destZip, progress)) {
        removePath(tempDir);
        r.error = "压缩存档失败";
        return r;
    }
    removePath(tempDir);
    r.ok = true;
    return r;
}

} // namespace ccgsl
