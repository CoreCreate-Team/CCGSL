/*
 * CCGSL - CoreCreateGameServerLauncher
 * Type-safe JSON accessors. nlohmann's value(key, default) throws
 * type_error.302 when the stored value's type differs from the default's
 * type; real-world config files (imports, hand edits, older versions)
 * frequently contain such mismatches. These helpers never throw and make
 * every config read total.
 */
#pragma once

#include "nlohmann/json.hpp"

#include <string>
#include <type_traits>

namespace ccgsl {

using json = nlohmann::json;

inline std::string jget(const json& obj, const char* key, const std::string& def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_number()) {
        return v.dump();
    }
    return def;
}

inline int jget(const json& obj, const char* key, int def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_number_integer()) {
        return v.get<int>();
    }
    if (v.is_number_unsigned()) {
        const auto u = v.get<uint64_t>();
        return u > static_cast<uint64_t>(INT32_MAX) ? def : static_cast<int>(u);
    }
    if (v.is_string()) {
        try {
            return std::stoi(v.get<std::string>());
        } catch (...) {
            return def;
        }
    }
    return def;
}

inline long long jget(const json& obj, const char* key, long long def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_number_integer()) {
        return v.get<long long>();
    }
    if (v.is_number_unsigned()) {
        const auto u = v.get<uint64_t>();
        return u > static_cast<uint64_t>(INT64_MAX) ? def : static_cast<long long>(u);
    }
    if (v.is_string()) {
        try {
            return std::stoll(v.get<std::string>());
        } catch (...) {
            return def;
        }
    }
    return def;
}

inline double jget(const json& obj, const char* key, double def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_number()) {
        return v.get<double>();
    }
    if (v.is_string()) {
        try {
            return std::stod(v.get<std::string>());
        } catch (...) {
            return def;
        }
    }
    return def;
}

inline json jget(const json& obj, const char* key, const json& def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    return obj[key];
}

inline bool jget(const json& obj, const char* key, bool def)
{
    if (!obj.is_object() || !obj.contains(key)) {
        return def;
    }
    const auto& v = obj[key];
    if (v.is_boolean()) {
        return v.get<bool>();
    }
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        if (s == "true" || s == "1") {
            return true;
        }
        if (s == "false" || s == "0") {
            return false;
        }
    }
    if (v.is_number()) {
        return v.get<int>() != 0;
    }
    return def;
}

inline std::string jsonString(const json& obj, const std::string& key)
{
    if (!obj.is_object()) {
        return std::string();
    }
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) {
        return std::string();
    }
    return it->get<std::string>();
}

inline json jsonObject(const json& obj, const std::string& key)
{
    if (!obj.is_object()) {
        return json::object();
    }
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_object()) {
        return json::object();
    }
    return *it;
}

inline json jsonArray(const json& obj, const std::string& key)
{
    if (!obj.is_object()) {
        return json::array();
    }
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_array()) {
        return json::array();
    }
    return *it;
}

inline std::string jsonValueToString(const json& v)
{
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_null()) {
        return std::string();
    }
    return v.dump();
}

// ===== 解析失败文案的**消毒**(P4 收尾:凭据值不许进错误文本)=================
//
// 事实(实测,nlohmann 3.12.0;版本以 third-party/nlohmann/json.hpp 的 NLOHMANN_JSON_VERSION_{MAJOR,MINOR,PATCH} 宏为准):
//   json::parse 抛出的 parse_error::what() 形如
//     "[json.exception.parse_error.101] parse error at line 1, column 13:
//      syntax error while parsing value - invalid literal; last read: 'abc'"
//   —— **它把输入里出错位置前的那几个字符原样回显出来**(`last read: '…'`)。
//   用户的每服务器配置 / 包内清单里本来就可能出现明文口令(server.properties 的
//   RCON 密码不进这里,但 extra_data 里的历史键、导入来的第三方配置都会),
//   一旦那段片段正好落在凭据值上,"拒绝/读不出来"的**用户可见文案里就出现了值的原文**。
//
// 纪律:凡是会显示给用户或写进日志的解析失败文案,**不许**直接拼 e.what()。
// 只保留**位置**(line/column)与"不是合法 JSON"这个事实 —— 位置信息足以排查,
// 且与输入内容无关。本函数是这件事的**单一实现**(不许各处再写一遍截断逻辑)。
inline std::string jsonParseErrorSummaryFromText(const std::string& what)
{
    const std::string lineTag = "at line ";
    const std::string colTag = ", column ";
    const std::size_t lp = what.find(lineTag);
    const std::size_t cp = (lp == std::string::npos) ? std::string::npos
                                                     : what.find(colTag, lp + lineTag.size());
    auto digits = [&what](std::size_t pos, std::size_t skip) -> std::string {
        std::string out;
        for (std::size_t i = pos + skip; i < what.size(); ++i) {
            const char c = what[i];
            if (c < '0' || c > '9') {
                break;
            }
            out.push_back(c);
        }
        return out;
    };
    if (lp != std::string::npos && cp != std::string::npos) {
        const std::string line = digits(lp, lineTag.size());
        const std::string col = digits(cp, colTag.size());
        if (!line.empty() && !col.empty()) {
            return "输入不是合法 JSON(位置:第 " + line + " 行第 " + col + " 列)";
        }
    }
    return "输入不是合法 JSON(位置未给出)";
}

inline std::string jsonParseErrorSummary(const std::exception& e)
{
    return jsonParseErrorSummaryFromText(e.what());
}

// 服务器配置输入 JSON 构造(单一实现):所有创建入口(新建/基岩/导入/
// 整合包/自测)共用同一键集合与默认值;新增键只改这一处。
inline json buildServerInputJson(
    const std::string& name, const std::string& javaPath,
    long long minMemory, long long maxMemory, const std::string& memoryUnit,
    const json& jvmArgs, const std::string& outputDecoding,
    const std::string& inputEncoding, const std::string& icon,
    const std::string& serverType, const std::string& coreFileName,
    const json& extraData)
{
    return json{
        {"name", name},
        {"java_path", javaPath},
        {"min_memory", minMemory},
        {"max_memory", maxMemory},
        {"memory_unit", memoryUnit},
        {"jvm_arg", jvmArgs},
        {"output_decoding", outputDecoding},
        {"input_encoding", inputEncoding},
        {"icon", icon},
        {"server_type", serverType},
        {"core_file_name", coreFileName},
        {"extra_data", extraData},
    };
}

} // namespace ccgsl
