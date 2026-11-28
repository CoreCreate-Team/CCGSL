#pragma once
#include "nlohmann/json.hpp"
#include <algorithm>
#include <cctype>
#include <functional>
#include <regex>
#include <string>

namespace ccgsl::java_install {
inline std::string registrationPathKey(std::string value)
{
    for (auto& c : value) { if (c == '\\') c = '/'; c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return value;
}
inline bool checkedRegistration(const nlohmann::json& before, const std::string& executable,
                                const std::string& actualVersion,
                                const std::function<bool(const nlohmann::json&)>& saveAtomically,
                                std::string& error)
{
    error.clear();
    static const std::regex version("^[0-9]+(?:\\.[0-9]+){0,3}(?:_[0-9]+)?(?:[+\\-][A-Za-z0-9.\\-]+)?$");
    if (!before.is_array() || executable.empty() || !std::regex_match(actualVersion, version)) {
        error = "Java 登记数据无效"; return false;
    }
    auto after = before;
    const auto key = registrationPathKey(executable);
    auto found = std::find_if(after.begin(), after.end(), [&](const auto& entry) {
        return entry.is_object() && entry.contains("path") && entry["path"].is_string()
            && registrationPathKey(entry["path"].template get<std::string>()) == key;
    });
    if (found == after.end()) after.push_back({{"path", executable}, {"version", actualVersion}});
    else { (*found)["path"] = executable; (*found)["version"] = actualVersion; }
    if (after == before) return true;
    if (!saveAtomically(after)) { error = "无法保存 Java 检测列表"; return false; }
    return true;
}
} // namespace ccgsl::java_install
