/*
 * CCGSL - CoreCreateGameServerLauncher
 * Global configuration manager. Stores CCGSL/CCGSL_Config.json as
 * group -> key -> value (nlohmann::json).
 */
#pragma once

#include <functional>
#include <mutex>
#include <string>

#include "nlohmann/json.hpp"

namespace ccgsl {

using json = nlohmann::json;

class CCGSLConfigManager
{
public:
    static CCGSLConfigManager& instance();

    // Write missing default keys (first run) and (re)load the file.
    void initialize();

    std::string value(const std::string& group, const std::string& key, const std::string& defaultValue = "") const;
    bool boolValue(const std::string& group, const std::string& key, bool defaultValue = false) const;
    int intValue(const std::string& group, const std::string& key, int defaultValue = 0) const;
    double doubleValue(const std::string& group, const std::string& key, double defaultValue = 0) const;

    // Sets and persists; fires the change callback.
    void setValue(const std::string& group, const std::string& key, const json& value);
    void setString(const std::string& group, const std::string& key, const std::string& value);
    void setBool(const std::string& group, const std::string& key, bool value);
    void setInt(const std::string& group, const std::string& key, int value);

    void sync();

    // Thread-safe change notification (group, key, new value).
    void setChangeCallback(std::function<void(const std::string&, const std::string&, const json&)> cb);

private:
    CCGSLConfigManager() = default;
    void load();
    void save();

    json m_root = json::object();
    mutable std::mutex m_mutex;
    std::function<void(const std::string&, const std::string&, const json&)> m_changeCb;
};

} // namespace ccgsl
