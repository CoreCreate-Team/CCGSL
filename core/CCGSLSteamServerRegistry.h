/*
 * CCGSL - CoreCreateGameServerLauncher
 * Steam 服务器注册表:全局列表里 server_type=="steam" 条目的 CRUD 与
 * 服务器条目构建(与 SteamCMD 安装/部署解耦)。
 */
#pragma once

#include <string>

#include "nlohmann/json.hpp"
#include "CCGSLServerManager.h"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLSteamServerRegistry
{
public:
    static CCGSLSteamServerRegistry &instance();

    json steamServers() const;   // [{global_index, config}]
    // Empty error = committed. Existing registrations require the captured
    // instance token; list indices alone never authorize editing/removal.
    // Active deployment ownership rejects structural writes to the same
    // entity or overlapping canonical install path; unrelated servers work.
    std::string registerSteamServer(const json &server,
                                   const ServerInstanceToken& expectedInstance = {},
                                   ServerInstanceToken* registeredInstance = nullptr);
    std::string updateSteamServer(int globalIndex, const json &server,
                                 const std::string& expectedName,
                                 const ServerInstanceToken& expectedInstance);
    std::string removeSteamServer(int globalIndex, const std::string& expectedName,
                                 const ServerInstanceToken& expectedInstance);
    std::string updateSteamServerIcon(const std::string& name, const std::string& icon,
                                     const ServerInstanceToken& expectedInstance);
    json buildSteamServer(const json &game, const std::string &serverName,
                          const json &varValues = json::object()) const;
    std::string localIconPath(const std::string &appid, const std::string &key) const;

private:
    CCGSLSteamServerRegistry() = default;
};

} // namespace ccgsl
