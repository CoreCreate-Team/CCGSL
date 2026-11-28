#pragma once

#include "CCGSLJsonSafe.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace ccgsl {

struct SteamIntegerValidationError {
    enum class Kind { None, Required, Integer, Range, Rule };
    Kind kind = Kind::None;
    std::string label;
    bool hasMinimum = false;
    bool hasMaximum = false;
    std::int64_t minimum = 0;
    std::int64_t maximum = 0;
};

inline std::string steamIntegerTrim(const std::string &value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

inline bool steamIntegerParse(const std::string &text, std::int64_t &value)
{
    const auto clean = steamIntegerTrim(text);
    if (clean.empty()) return false;
    const char *first = clean.data();
    const char *last = first + clean.size();
    if (*first == '+') {
        ++first;
        if (first == last || *first == '-' || *first == '+') return false;
    }
    const auto result = std::from_chars(first, last, value, 10);
    return result.ec == std::errc() && result.ptr == last;
}

// This is deliberately only the integer + numeric-bound subset of egg rules.
// Regex/conditional/string validation is left unchanged, not emulated here.
inline bool validateSteamEggIntegerValues(const json &variables, const json &values,
                                         const std::vector<std::string> &editableFields,
                                         SteamIntegerValidationError &error)
{
    error = {};
    if (!variables.is_array()) return true;
    for (const auto &variable : variables) {
        if (!variable.is_object()) continue;
        const auto env = jget(variable, "env_variable", std::string());
        // The GUI supplies fields from its actual visible, non-read-only editors.
        // Hidden/upstream read-only defaults retain their previous behavior.
        if (env.empty() || std::find(editableFields.begin(), editableFields.end(), env) == editableFields.end() ||
            !variable.contains("rules")) continue;
        std::vector<std::string> rules;
        const auto &rawRules = variable.at("rules");
        bool complexRegex = false;
        if (rawRules.is_string()) {
            const auto raw = rawRules.get<std::string>();
            // A pipe can belong to a regex, so never split such a rule string.
            if (raw.find("regex:") != std::string::npos) continue;
            size_t offset = 0;
            do {
                const auto end = raw.find('|', offset);
                rules.push_back(steamIntegerTrim(raw.substr(offset, end == std::string::npos ? end : end - offset)));
                if (end == std::string::npos) break;
                offset = end + 1;
            } while (offset <= raw.size());
        } else if (rawRules.is_array()) {
            for (const auto &rule : rawRules) {
                if (!rule.is_string()) continue;
                const auto token = steamIntegerTrim(rule.get<std::string>());
                if (token.find("regex:") == 0 || token.find("not_regex:") == 0) complexRegex = true;
                rules.push_back(token);
            }
        }
        if (complexRegex) continue;
        bool integer = false, required = false, nullable = false, bounded = false, badRule = false;
        bool lower = false, upper = false;
        std::int64_t minimum = 0, maximum = 0;
        auto addMinimum = [&](std::int64_t number) {
            if (!lower || number > minimum) minimum = number;
            lower = true;
        };
        auto addMaximum = [&](std::int64_t number) {
            if (!upper || number < maximum) maximum = number;
            upper = true;
        };
        for (const auto &rule : rules) {
            integer = integer || rule == "integer";
            required = required || rule == "required";
            nullable = nullable || rule == "nullable";
            if (rule.compare(0, 4, "min:") == 0 || rule.compare(0, 4, "max:") == 0) {
                bounded = true;
                std::int64_t number = 0;
                if (!steamIntegerParse(rule.substr(4), number)) badRule = true;
                else if (rule[1] == 'i') addMinimum(number);
                else addMaximum(number);
            } else if (rule.compare(0, 8, "between:") == 0) {
                bounded = true;
                const auto range = rule.substr(8);
                const auto comma = range.find(',');
                std::int64_t first = 0, last = 0;
                if (comma == std::string::npos || range.find(',', comma + 1) != std::string::npos ||
                    !steamIntegerParse(range.substr(0, comma), first) ||
                    !steamIntegerParse(range.substr(comma + 1), last) || first > last) badRule = true;
                else { addMinimum(first); addMaximum(last); }
            }
        }
        if (!integer || !bounded) continue;
        error.label = jget(variable, "name", std::string());
        if (error.label.empty() || error.label.size() > 192 || error.label.find_first_of("\r\n\t") != std::string::npos)
            error.label = "数字设置";
        error.hasMinimum = lower; error.hasMaximum = upper;
        error.minimum = minimum; error.maximum = maximum;
        if (badRule || (lower && upper && minimum > maximum)) {
            error.kind = SteamIntegerValidationError::Kind::Rule;
            return false;
        }
        std::string text;
        if (values.is_object() && values.contains(env)) {
            const auto &value = values.at(env);
            if (value.is_string()) text = value.get<std::string>();
            else if (value.is_number_integer() || value.is_number_unsigned()) text = value.dump();
            else if (!value.is_null()) {
                error.kind = SteamIntegerValidationError::Kind::Integer;
                return false;
            }
        } else {
            text = jget(variable, "default_value", std::string());
        }
        if (steamIntegerTrim(text).empty()) {
            if (nullable || !required) continue;
            error.kind = SteamIntegerValidationError::Kind::Required;
            return false;
        }
        std::int64_t number = 0;
        if (!steamIntegerParse(text, number)) {
            error.kind = SteamIntegerValidationError::Kind::Integer;
            return false;
        }
        if ((lower && number < minimum) || (upper && number > maximum)) {
            error.kind = SteamIntegerValidationError::Kind::Range;
            return false;
        }
    }
    error = {};
    return true;
}

inline std::string steamEggIntegerValidationMessage(const SteamIntegerValidationError &error)
{
    const std::string field = "“" + error.label + "”";
    switch (error.kind) {
    case SteamIntegerValidationError::Kind::Required: return "请填写" + field + "。";
    case SteamIntegerValidationError::Kind::Integer: return field + "请填写整数。";
    case SteamIntegerValidationError::Kind::Range:
        if (error.hasMinimum && error.hasMaximum)
            return field + "请填写 " + std::to_string(error.minimum) + "～" + std::to_string(error.maximum) + " 的整数。";
        if (error.hasMinimum) return field + "不能小于 " + std::to_string(error.minimum) + "。";
        return field + "不能大于 " + std::to_string(error.maximum) + "。";
    case SteamIntegerValidationError::Kind::Rule: return "数字设置的范围无效，请刷新游戏目录后重试。";
    default: return {};
    }
}

} // namespace ccgsl
