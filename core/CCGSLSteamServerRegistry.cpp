#include "pch.h"
#include "CCGSLSteamServerRegistry.h"

#include "CCGSLAssetRepo.h"
#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"
#include "CCGSLServerManager.h"
#include "CCGSLServerManagerUtils.h"
#include "CCGSLSchedulerFileTransition.h"
#include "CCGSLSteamEgg.h"

#include <filesystem>
#include <vector>

namespace ccgsl {

namespace {

std::string safeServerName(const std::string &name, const std::string &fallback)
{
    std::string s = trim(name);
    if (s.empty()) {
        s = fallback;
    }
    const std::string illegal = "\\/:*?\"<>|";
    for (const char ch : illegal) {
        std::string from(1, ch);
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, 1, "_");
            pos += 1;
        }
    }
    s = trim(s);
    while (!s.empty() && s[0] == '.') {
        s.erase(0, 1);
    }
    return s.empty() ? fallback : s;
}

std::string readGlobalRaw(json& data)
{
    const std::string content = readFile("CCGSL/CCGSL_ServerList.json");
    if (content.empty()) {
        if (fileExists("CCGSL/CCGSL_ServerList.json")) {
            return "服务器列表为空或无法读取，未修改登记。";
        }
        data = json{{"CCGSLServerList", json::array()}};
        return {};
    }
    try {
        data = json::parse(content);
    } catch (...) {
        return "服务器列表格式错误，未修改登记。";
    }
    if (!data.is_object() || !data.contains("CCGSLServerList")
        || !data["CCGSLServerList"].is_array()) {
        return "服务器列表格式错误，未修改登记。";
    }
    return {};
}

bool writeGlobalRaw(const json& data)
{
    std::error_code ec;
    std::filesystem::create_directories(fsPath("CCGSL"), ec);
    if (ec) return false;
    try { return writeFile("CCGSL/CCGSL_ServerList.json", data.dump(2)); }
    catch (...) { return false; }
}

std::string writeSteamServerConfig(const json& server)
{
    const std::string name = jsonString(server, "name");
    if (name.empty()) return "服务器名称为空，未保存配置。";
    const std::string dir = ccgsl::serverRootDir() + "/" + name;
    std::error_code ec;
    std::filesystem::create_directories(fsPath(dir), ec);
    if (ec) return "无法创建服务器目录，未保存配置。";
    try {
        return writeFile(ccgsl::perServerConfigPath(name), server.dump(2))
            ? std::string() : "保存服务器配置失败。";
    } catch (...) {
        return "服务器配置内容无效，未完成保存。";
    }
}

std::string removeSteamServerConfig(const std::string& name)
{
    // Remove only CCGSL metadata. Game files are deliberately retained.
    std::error_code ec;
    std::filesystem::remove(fsPath(ccgsl::perServerConfigPath(name)), ec);
    if (ec) return "登记已移除，但删除独立配置失败；游戏文件已保留。";
    std::filesystem::remove(fsPath(ccgsl::serverRootDir() + "/" + name + "/"
                                   + serverManagerDetail::kPerServerConfigName), ec);
    return ec ? "登记已移除，但删除旧位置配置失败；游戏文件已保留。" : std::string();
}

} // namespace

CCGSLSteamServerRegistry &CCGSLSteamServerRegistry::instance()
{
    static CCGSLSteamServerRegistry registry;
    return registry;
}

json CCGSLSteamServerRegistry::steamServers() const
{
    json result = json::array();
    const std::string content = readFile("CCGSL/CCGSL_ServerList.json");
    if (content.empty()) {
        return result;
    }
    json list;
    try {
        const json root = json::parse(content);
        list = (root.is_object() && root.contains("CCGSLServerList")
                && root["CCGSLServerList"].is_array())
                   ? root["CCGSLServerList"] : json::array();
    } catch (...) {
        return result;
    }
    for (size_t i = 0; i < list.size(); ++i) {
        const json obj = list[i];
        if (obj.is_object() && jsonString(obj, "server_type") == "steam") {
            result.push_back(json{
                {"global_index", static_cast<int>(i)},
                {"config", obj},
            });
        }
    }
    return result;
}

std::string CCGSLSteamServerRegistry::registerSteamServer(
    const json& server, const ServerInstanceToken& expectedInstance,
    ServerInstanceToken* registeredInstance)
{
    if (registeredInstance) registeredInstance->reset();
    auto& manager = CCGSLServerManager::instance();
    const std::string name = jsonString(server, "name");
    if (!server.is_object() || jsonString(server, "server_type") != "steam")
        return "无效的 Steam 服务器配置。";
    if (const auto error = manager.validateServerName(name); !error.empty()) return error;
    std::unique_lock<std::shared_mutex> lifecycle(manager.m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock()) return "服务器正忙，请等待当前操作完成后重试。";
    std::unique_lock<std::mutex> listLock(manager.m_listMutex);
    json data;
    if (const auto error = readGlobalRaw(data); !error.empty()) return error;
    auto& list = data["CCGSLServerList"];
    int existing = -1;
    for (size_t i = 0; i < list.size(); ++i) {
        if (!iequals(jsonString(list[i], "name"), name)) continue;
        if (existing >= 0) return "服务器名称重复，请先修复列表后重试。";
        existing = static_cast<int>(i);
    }
    if (existing >= 0) {
        if (!expectedInstance || jsonString(list[existing], "name") != name
            || jsonString(list[existing], "server_type") != "steam"
            || !manager.serverInstanceMatches(name, expectedInstance))
            return "同名服务器已存在或目标已变化，请刷新后重试。";
        list[existing] = server;
    } else {
        if (expectedInstance) return "服务器已删除或被替换，请刷新后重试。";
        list.push_back(server);
    }
    if (const auto error = manager.deploymentMutationErrorLocked(name, manager.serverDir(name));
        !error.empty()) return error;
    if (const auto error = manager.deploymentMutationErrorLocked(
            name, manager.deploymentDirectoryForConfig(name, server)); !error.empty()) return error;
    scheduler_files::SchedulerFileTransition taskFiles({
        fsPath(serverManagerDetail::kServersConfigDir),
        fsPath(serverManagerDetail::kLegacyServersConfigDir), fsPath(serverRootDir())});
    const auto rollbackTasks = [&taskFiles](std::string error) {
        if (error.empty()) error = "无法安全隔离旧计划任务，未完成登记变更。";
        std::string rollbackError;
        if (!taskFiles.rollback(rollbackError))
            error += " 计划任务归档回滚失败，文件已保留，请先检查归档。";
        return error;
    };
    if (existing < 0) {
        std::string error;
        if (!taskFiles.retire(fsPath(name), error)) return rollbackTasks(error);
    }
    if (const auto error = writeSteamServerConfig(server); !error.empty()) {
        if (existing < 0) {
            // A failed write may still have created a partial config. Never
            // reattach an orphan's tasks to that newly visible name.
            taskFiles.commit();
            return error + " 旧计划任务已归档；请检查可能残留的服务器配置。";
        }
        return rollbackTasks(error);
    }
    if (!writeGlobalRaw(data)) {
        if (existing < 0) {
            taskFiles.commit();
            return "保存服务器列表失败；部分配置已写入，旧计划任务已归档，请检查后重试。";
        }
        return rollbackTasks("保存服务器列表失败；配置可能已写入，请检查后重试。");
    }
    taskFiles.commit();
    {
        std::lock_guard<std::mutex> identities(manager.m_identityMutex);
        if (existing < 0) manager.m_instanceTokens[name] = std::make_shared<ServerInstanceIdentity>();
        if (registeredInstance) *registeredInstance = manager.m_instanceTokens[name];
    }
    listLock.unlock();
    lifecycle.unlock();
    manager.notifyChanged();
    return {};
}

std::string CCGSLSteamServerRegistry::updateSteamServer(
    int globalIndex, const json& server, const std::string& expectedName,
    const ServerInstanceToken& expectedInstance)
{
    auto& manager = CCGSLServerManager::instance();
    if (!server.is_object() || jsonString(server, "server_type") != "steam"
        || jsonString(server, "name") != expectedName)
        return "编辑目标不匹配；改名请使用服务器设置。";
    std::unique_lock<std::shared_mutex> lifecycle(manager.m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock()) return "服务器正忙，请等待当前操作完成后重试。";
    std::unique_lock<std::mutex> listLock(manager.m_listMutex);
    json data;
    if (const auto error = readGlobalRaw(data); !error.empty()) return error;
    auto& list = data["CCGSLServerList"];
    if (!expectedInstance || expectedName.empty() || globalIndex < 0
        || globalIndex >= static_cast<int>(list.size())
        || jsonString(list[globalIndex], "name") != expectedName
        || jsonString(list[globalIndex], "server_type") != "steam"
        || !manager.serverInstanceMatches(expectedName, expectedInstance))
        return "服务器列表或目标已变化，请刷新后重试。";
    if (const auto error = manager.deploymentMutationErrorLocked(expectedName, manager.serverDir(expectedName));
        !error.empty()) return error;
    if (const auto error = manager.deploymentMutationErrorLocked(
            expectedName, manager.deploymentDirectoryForConfig(expectedName, server)); !error.empty()) return error;
    list[globalIndex] = server;
    if (const auto error = writeSteamServerConfig(server); !error.empty()) return error;
    if (!writeGlobalRaw(data)) return "保存服务器列表失败；配置可能已写入，请检查后重试。";
    listLock.unlock();
    lifecycle.unlock();
    manager.notifyChanged();
    return {};
}

std::string CCGSLSteamServerRegistry::removeSteamServer(
    int globalIndex, const std::string& expectedName, const ServerInstanceToken& expectedInstance)
{
    auto& manager = CCGSLServerManager::instance();
    std::unique_lock<std::shared_mutex> lifecycle(manager.m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock()) return "服务器正忙，请等待当前操作完成后重试。";
    std::unique_lock<std::mutex> listLock(manager.m_listMutex);
    json data;
    if (const auto error = readGlobalRaw(data); !error.empty()) return error;
    auto& list = data["CCGSLServerList"];
    if (!expectedInstance || expectedName.empty() || globalIndex < 0
        || globalIndex >= static_cast<int>(list.size())
        || jsonString(list[globalIndex], "name") != expectedName
        || jsonString(list[globalIndex], "server_type") != "steam"
        || !manager.serverInstanceMatches(expectedName, expectedInstance))
        return "服务器列表或目标已变化，请刷新后重试。";
    if (const auto error = manager.deploymentMutationErrorLocked(expectedName, manager.serverDir(expectedName));
        !error.empty()) return error;
    scheduler_files::SchedulerFileTransition taskFiles({
        fsPath(serverManagerDetail::kServersConfigDir),
        fsPath(serverManagerDetail::kLegacyServersConfigDir), fsPath(serverRootDir())});
    const auto rollbackTasks = [&taskFiles](std::string error) {
        if (error.empty()) error = "无法安全隔离旧计划任务，未完成登记变更。";
        std::string rollbackError;
        if (!taskFiles.rollback(rollbackError))
            error += " 计划任务归档回滚失败，文件已保留，请先检查归档。";
        return error;
    };
    std::string taskError;
    if (!taskFiles.retire(fsPath(expectedName), taskError)) return rollbackTasks(taskError);
    list.erase(static_cast<size_t>(globalIndex));
    if (!writeGlobalRaw(data))
        return rollbackTasks("保存服务器列表失败，未删除服务器配置。");
    taskFiles.commit();
    {
        std::lock_guard<std::mutex> identities(manager.m_identityMutex);
        manager.m_instanceTokens.erase(expectedName);
    }
    const auto cleanupError = removeSteamServerConfig(expectedName);
    listLock.unlock();
    lifecycle.unlock();
    manager.notifyChanged();
    return cleanupError;
}

std::string CCGSLSteamServerRegistry::updateSteamServerIcon(
    const std::string& name, const std::string& icon, const ServerInstanceToken& expectedInstance)
{
    auto& manager = CCGSLServerManager::instance();
    if (name.empty() || icon.empty() || !expectedInstance) return "图标目标无效。";
    std::unique_lock<std::shared_mutex> lifecycle(manager.m_lifecycleMutex, std::try_to_lock);
    if (!lifecycle.owns_lock()) return "服务器正忙，图标尚未保存，请稍后重试。";
    std::unique_lock<std::mutex> listLock(manager.m_listMutex);
    if (!manager.serverInstanceMatches(name, expectedInstance))
        return "服务器已删除或被替换，未保存图标。";
    json data;
    if (const auto error = readGlobalRaw(data); !error.empty()) return error;
    auto& list = data["CCGSLServerList"];
    int index = -1;
    for (size_t i = 0; i < list.size(); ++i) {
        if (jsonString(list[i], "name") != name) continue;
        if (index >= 0 || jsonString(list[i], "server_type") != "steam")
            return "服务器登记不明确，未保存图标。";
        index = static_cast<int>(i);
    }
    if (index < 0) return "服务器已删除，未保存图标。";
    // Do not write the pre-download server snapshot over a newer Settings save.
    const auto loaded = manager.readServerConfigEx(name);
    if (!loaded.allowWriteBack || !loaded.cfg.is_object()
        || jsonString(loaded.cfg, "name") != name
        || jsonString(loaded.cfg, "server_type") != "steam")
        return "服务器配置不可安全读取，未保存图标。";
    json current = loaded.cfg;
    current["icon"] = icon;
    list[index] = current;
    if (const auto error = writeSteamServerConfig(current); !error.empty()) return error;
    if (!writeGlobalRaw(data)) return "保存图标列表失败；配置可能已写入，请检查后重试。";
    listLock.unlock();
    lifecycle.unlock();
    manager.notifyChanged();
    return {};
}

json CCGSLSteamServerRegistry::buildSteamServer(const json &game, const std::string &serverName,
                                                const json &varValues) const
{
    // Total: called from the 部署 button click handler — an exception here
    // (broken egg data) would fail-fast the app.
    try {
    const std::string appid = jsonString(game, "appid");
    const std::string clientAppid = jsonString(game, "client_appid").empty()
        ? appid : jsonString(game, "client_appid");
    const std::string name = safeServerName(serverName, "SteamApp" + appid);

    std::vector<std::string> stopCommands;
    const json sc = game.value("stop_commands", json::array());
    if (sc.is_array()) {
        for (const auto &v : sc) {
            if (v.is_string()) {
                stopCommands.push_back(v.get<std::string>());
            }
        }
    }
    std::string stopMethod = jsonString(game, "stop_method");
    if (stopMethod.empty()) {
        stopMethod = "stdin";
    }
    json startupDone = game.value("startup_done", json());

    // 按变量值重新解析启动命令
    const auto cmd = CCGSLSteamEgg::resolveCommand(game, varValues);
    std::string program = cmd.first;
    std::vector<std::string> args = cmd.second;
    if (program.empty()) {
        program = jsonString(game, "program");
        const json a = game.value("args", json::array());
        if (a.is_array()) {
            for (const auto &v : a) {
                if (v.is_string()) {
                    args.push_back(v.get<std::string>());
                }
            }
        }
    }

    json extra{
        {"appid", appid},
        {"client_appid", clientAppid},
        {"game_key", jsonString(game, "key")},
        {"args", args},
        {"var_values", varValues},
        {"ports", game.value("ports", json::array())},
        {"tip", jsonString(game, "tip")},
        {"branch", jsonString(game, "branch")},
        {"anonymous", game.value("anonymous", true) == true},
        {"stop_commands", stopCommands},
        {"stop_method", stopMethod},
        {"startup_done", startupDone},
        {"rcon", game.value("rcon", json::object())},
        {"windows_install", game.value("windows_install", false) == true},
        {"direct_download", game.value("direct_download", json::object())},
        {"egg_file", jsonString(game, "egg_file")},
    };

    return json{
        {"name", name},
        {"core_file_name", program},
        {"java_path", ""},
        {"min_memory", 0},
        {"max_memory", 0},
        {"memory_unit", "M"},
        {"jvm_arg", json::array()},
        {"output_decoding", "utf-8"},
        {"input_encoding", "utf-8"},
        {"icon", "steam_" + clientAppid + ".jpg"},
        {"server_type", "steam"},
        {"extra_data", extra},
    };
    } catch (const std::exception& e) {
        CCGSL_LOG_ERROR("buildSteamServer 异常: " + std::string(e.what()));
        return json::object();
    } catch (...) {
        CCGSL_LOG_ERROR("buildSteamServer 未知异常");
        return json::object();
    }
}

std::string CCGSLSteamServerRegistry::localIconPath(const std::string &appid, const std::string &key) const
{
    // 资源仓库(Gitee):候选文件名里第一个存在于仓库的返回 raw URL,不落盘。
    // 仓库 SteamIcons 命名规则为 egg-<key>.jpg;key 来自 egg 文件名去前缀。
    std::vector<std::string> candidates;
    if (!key.empty()) {
        candidates.push_back("egg-" + key + ".png");
        candidates.push_back("egg-" + key + ".jpg");
        candidates.push_back(key + ".png");
        candidates.push_back(key + ".jpg");
    }
    if (!appid.empty()) {
        candidates.push_back("egg-" + appid + ".png");
        candidates.push_back("egg-" + appid + ".jpg");
        candidates.push_back(appid + ".png");
        candidates.push_back(appid + ".jpg");
        candidates.push_back("steam_" + appid + ".jpg");
    }
    CCGSLAssetRepo::instance().ensureLoaded();
    const std::string url = CCGSLAssetRepo::instance().iconUrl(candidates);
    if (!url.empty()) {
        return url;
    }
    // 图标清单不可用(gitee API 目录接口被限流/403)时,按固定命名
    // 规则猜测 raw 地址;文件不存在时由图标缓存 404 容错(骨架占位)。
    return CCGSLAssetRepo::instance().guessIconUrl(key);
}

} // namespace ccgsl
