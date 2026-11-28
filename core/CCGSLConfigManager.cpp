#include "pch.h"
#include "CCGSLConfigManager.h"
#include "CCGSLConfigDefaults.h"   // F-82:默认键表(独立 TU)

#include "CCGSLFileUtils.h"
#include "CCGSLCommon.h"
#include "CCGSLLogger.h"

namespace ccgsl {

CCGSLConfigManager& CCGSLConfigManager::instance()
{
    static CCGSLConfigManager manager;
    return manager;
}

void CCGSLConfigManager::load()
{
    const std::string content = readFile(dataPath("CCGSL/CCGSL_Config.json"));
    if (content.empty()) {
        m_root = json::object();
        return;
    }
    try {
        auto parsed = json::parse(content);
        m_root = parsed.is_object() ? parsed : json::object();
    } catch (...) {
        m_root = json::object();
    }
}

void CCGSLConfigManager::save()
{
    writeFile(dataPath("CCGSL/CCGSL_Config.json"), m_root.dump(2));
}

void CCGSLConfigManager::initialize()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    load();

    // default key table: group -> {key: default}
    // F-82:默认键表(75 行纯数据)在 core/CCGSLConfigDefaults.cpp 的
    // configdetail::defaultConfigTable();这里只取一份。
    const json defaults = configdetail::defaultConfigTable();

    bool changed = false;
    for (auto& [group, keys] : defaults.items()) {
        json& groupObj = m_root[group];
        if (!groupObj.is_object()) {
            groupObj = json::object();
        }
        for (auto& [key, def] : keys.items()) {
            if (!groupObj.contains(key)) {
                groupObj[key] = def;
                changed = true;
            }
        }
    }

    // 迁移规则:配置里的「AI 分析器」(AIAnalyzer 组)并入「AI 服务器助手」(AiDirect 组)。
    // AiDirect 已有值时不动,避免覆盖用户新配置。
    {
        const json old = (m_root.contains("AIAnalyzer") && m_root["AIAnalyzer"].is_object())
                             ? m_root["AIAnalyzer"]
                             : json::object();
        json& direct = m_root["AiDirect"];
        if (old.is_object() && direct.is_object()) {
            const auto strOf = [](const json& obj, const char* key) {
                return (obj.is_object() && obj.contains(key) && obj[key].is_string())
                           ? obj[key].get<std::string>()
                           : std::string();
            };
            const bool directEmpty = trim(strOf(direct, "baseUrl")).empty()
                                     && trim(strOf(direct, "model")).empty()
                                     && trim(strOf(direct, "apiKey")).empty();
            if (directEmpty) {
                std::string apiKey = strOf(old, "apiKey");
                if (apiKey.empty()) {
                    // AIAnalyzer 组的 Key 可能只存在于按模型索引的 apiKeys 表里:迁移时取对应模型的那条。
                    try {
                        const json apiKeys = json::parse(strOf(old, "apiKeys"));
                        if (apiKeys.is_object()) {
                            const std::string model = strOf(old, "model");
                            auto it = apiKeys.find(model);
                            if (it != apiKeys.end() && it->is_string()) {
                                apiKey = it->get<std::string>();
                            }
                        }
                    } catch (...) {
                    }
                }
                const std::string baseUrl = strOf(old, "baseUrl");
                const std::string model = strOf(old, "model");
                if (!baseUrl.empty() || !model.empty() || !apiKey.empty()) {
                    direct["baseUrl"] = baseUrl;
                    direct["model"] = model;
                    direct["apiKey"] = apiKey;
                    changed = true;
                }
            }
            if (trim(strOf(direct, "prompt")).empty() && !trim(strOf(old, "prompt")).empty()) {
                direct["prompt"] = strOf(old, "prompt");
                changed = true;
            }
        }
    }

    if (changed) {
        save();
    }
}

json jsonValueOrDefault(const json& root, const std::string& group, const std::string& key, const json& def)
{
    auto g = root.find(group);
    if (g == root.end() || !g->is_object()) {
        return def;
    }
    auto k = g->find(key);
    if (k == g->end()) {
        return def;
    }
    return *k;
}

std::string CCGSLConfigManager::value(const std::string& group, const std::string& key, const std::string& defaultValue) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json v = jsonValueOrDefault(m_root, group, key, json(defaultValue));
    if (v.is_string()) {
        return v.get<std::string>();
    }
    return v.dump();
}

bool CCGSLConfigManager::boolValue(const std::string& group, const std::string& key, bool defaultValue) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json v = jsonValueOrDefault(m_root, group, key, json(defaultValue));
    return v.is_boolean() ? v.get<bool>() : defaultValue;
}

int CCGSLConfigManager::intValue(const std::string& group, const std::string& key, int defaultValue) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json v = jsonValueOrDefault(m_root, group, key, json(defaultValue));
    return v.is_number_integer() ? v.get<int>() : defaultValue;
}

double CCGSLConfigManager::doubleValue(const std::string& group, const std::string& key, double defaultValue) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const json v = jsonValueOrDefault(m_root, group, key, json(defaultValue));
    return v.is_number() ? v.get<double>() : defaultValue;
}

void CCGSLConfigManager::setValue(const std::string& group, const std::string& key, const json& value)
{
    std::function<void(const std::string&, const std::string&, const json&)> cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        json& groupObj = m_root[group];
        if (!groupObj.is_object()) {
            groupObj = json::object();
        }
        groupObj[key] = value;
        save();
        cb = m_changeCb;
    }
    if (cb) {
        cb(group, key, value);
    }
}

void CCGSLConfigManager::setString(const std::string& group, const std::string& key, const std::string& value)
{
    setValue(group, key, json(value));
}

void CCGSLConfigManager::setBool(const std::string& group, const std::string& key, bool value)
{
    setValue(group, key, json(value));
}

void CCGSLConfigManager::setInt(const std::string& group, const std::string& key, int value)
{
    setValue(group, key, json(value));
}

void CCGSLConfigManager::sync()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    save();
}

void CCGSLConfigManager::setChangeCallback(std::function<void(const std::string&, const std::string&, const json&)> cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_changeCb = std::move(cb);
}

} // namespace ccgsl
