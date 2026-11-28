#pragma once

// SteamEgg 内部小工具(正则/端口解析/GameDef 等)。
// 仅在 CCGSLSteamEgg.cpp 的 namespace ccgsl 内包含。



namespace {

const std::regex kContainerPrefix("^(/home/container/|/mnt/server/|\\./)+");

const std::vector<std::string> kShellStopwords = {
    "tail", "grep", "sed",
    "awk",  "sleep", "echo",
    "wait", "trap",  "cat",
    "until", "while", "done",
    "do",   "if",    "fi",
    "then", "else",  "elif",
    "coproc", "rmv", "mv",
    "cp",   "chown", "chmod",
    "mkdir", "cd",   "export",
    "stty", "apt",   "apt-get",
    "curl", "wget",  "tar",
    "touch", "printf", "rm",
};

const std::vector<std::string> kWrapperPrograms = {
    "wine", "wine64", "xvfb-run",
    "proton", "mono",
};

// --- string helpers -------------------------------------------------------
std::string toUpper(std::string s)
{
    for (auto &c : s) {
        c = static_cast<char>(::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

void replaceAll(std::string &s, const std::string &from, const std::string &to)
{
    if (from.empty()) {
        return;
    }
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

bool containsCI(const std::string &s, const std::string &sub)
{
    return toLower(s).find(toLower(sub)) != std::string::npos;
}

bool endsWithCI(const std::string &s, const std::string &suffix)
{
    return endsWith(toLower(s), suffix);
}

// 收集游戏连接端口(跳过 RCON/QUERY 等通讯端口),去重。
json collectGamePorts(const json &variables)
{
    json ports = json::array();
    for (const auto &v : variables) {
        const std::string env = toUpper(jsonString(v, "env_variable"));
        if (env.empty() || env.find("PORT") == std::string::npos) {
            continue;
        }
        if (env.find("RCON") != std::string::npos || env.find("QUERY") != std::string::npos) {
            continue;
        }
        bool ok = false;
        int val = 0;
        try {
            const std::string ds = trim(jsonString(v, "default_value"));
            if (!ds.empty()) {
                val = std::stoi(ds);
                ok = true;
            }
        } catch (...) {
            ok = false;
        }
        if (ok && val >= 1 && val <= 65535) {
            bool found = false;
            for (const auto &p : ports) {
                if (p.is_number_integer() && p.get<int>() == val) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                ports.push_back(val);
            }
        }
    }
    return ports;
}

// 由 RCON_PORT 端口值构造 RCON 信息;无效/缺失返回空对象。
json rconFromPort(const std::string &rconPort)
{
    if (rconPort.empty()) {
        return json::object();
    }
    try {
        const int p = std::stoi(trim(rconPort));
        if (p >= 1 && p <= 65535) {
            return json{{"protocol", "source"},
                        {"host", "127.0.0.1"},
                        {"default_port", p}};
        }
    } catch (...) {
    }
    return json::object();
}

// 兼容块中的程序名是相对文件路径,不是 shell 命令或任意绝对路径。
bool safeRelativeWindowsProgram(const std::string &program, bool exeOnly = false)
{
    if (program.empty() || program.size() > 1024 || program.front() == '/' || program.front() == '\\'
        || trim(program) != program) {
        return false;
    }
    for (const unsigned char c : program) {
        if (c < 32 || c == 127 || std::string(":*?\"<>|{}&;^%!").find(static_cast<char>(c)) != std::string::npos) {
            return false;
        }
    }
    size_t start = 0;
    for (size_t i = 0; i <= program.size(); ++i) {
        if (i == program.size() || program[i] == '/' || program[i] == '\\') {
            const std::string part = program.substr(start, i - start);
            if (part.empty() || part == "." || part == ".." || part.back() == ' ' || part.back() == '.') {
                return false;
            }
            start = i + 1;
        }
    }
    return endsWithCI(program, ".exe")
        || (!exeOnly && (endsWithCI(program, ".bat") || endsWithCI(program, ".cmd")));
}

bool validWindowsOverrideArgs(const json &args)
{
    if (!args.is_array() || args.size() > 128) {
        return false;
    }
    for (const auto &a : args) {
        if (!a.is_string()) {
            return false;
        }
        const auto text = a.get<std::string>();
        if (text.size() > 4096 || text.find('\0') != std::string::npos
            || text.find_first_of("\r\n") != std::string::npos) {
            return false;
        }
    }
    return true;
}

// 解析 ccgsl 兼容块,同时保留覆盖来源,避免部署时重算 startup 丢掉 Windows 程序。
json parseCcglBlock(const json &ccgslBlock, CCGSLSteamEgg::Command &cmd, json &commandOverride)
{
    commandOverride = json::object();
    json directDownload = json::object();
    if (!ccgslBlock.is_object()) {
        return directDownload;
    }
    const std::string dlUrl = jsonString(ccgslBlock, "download_url");
    if (!dlUrl.empty()) {
        directDownload = json{
            {"url", dlUrl},
            {"flatten_suffix", jsonString(ccgslBlock, "flatten_suffix")},
            {"expected", jsonString(ccgslBlock, "expected")},
        };
    }
    // 启动程序/参数覆盖(例如 tModLoader 的 start-tModLoaderServer.bat)。
    const std::string ccgslProgram = jsonString(ccgslBlock, "program");
    const json ccgslArgs = ccgslBlock.contains("args") ? ccgslBlock["args"] : json::array();
    if (safeRelativeWindowsProgram(ccgslProgram) && validWindowsOverrideArgs(ccgslArgs)) {
        cmd.first = ccgslProgram;
        cmd.second.clear();
        for (const auto &a : ccgslArgs) {
            cmd.second.push_back(a.get<std::string>());
        }
        commandOverride = json{{"program", ccgslProgram}, {"args", ccgslArgs}, {"use_startup_args", false}};
    } else if (ccgslProgram.empty() && !dlUrl.empty()) {
        // direct.expected 已是安装后必须存在的文件;只接受明确安全的 Windows EXE。
        // 参数仍来自 startup 并在部署时按当前表单值重新代入。
        const std::string expected = jsonString(ccgslBlock, "expected");
        if (safeRelativeWindowsProgram(expected, true)) {
            cmd.first = expected;
            commandOverride = json{{"program", expected}, {"use_startup_args", true}};
        }
    }
    return directDownload;
}

// 已核对的 Source 系列 egg 引用了 SERVER_PORT 却未声明变量。
// 仅匹配这些确定的文件/AppID;默认 27015 可由用户修改,不覆盖已有声明。
void augmentKnownEggVariables(const std::string &filename, const std::string &appid,
                             const std::string &startup, json &variables)
{
    const std::string egg = toLower(filename);
    const bool knownSource =
        (egg == "egg-32.json" && appid == "346680") ||
        (egg == "egg-2.json" && appid == "730") ||
        (egg == "egg-40.json" && appid == "232330") ||
        (egg == "egg-open-fortress.json" && appid == "244310") ||
        (egg == "egg-sourcecoop.json" && appid == "346680") ||
        (egg == "egg-sven-co-op.json" && appid == "276060") ||
        (egg == "egg-team-fortress-2-classic.json" && appid == "244310");
    const bool knownFof = egg == "egg-fof.json" && appid == "295230";
    if (!knownSource && !knownFof) {
        return;
    }
    bool fof = false;
    for (const auto &v : variables) {
        const auto env = jsonString(v, "env_variable");
        if (iequals(env, "SERVER_PORT")) {
            return;
        }
        if (iequals(env, "SRCDS_GAME") && jsonString(v, "default_value") == "fof") {
            fof = true;
        }
    }
    static const std::regex portPlaceholder("\\{\\{\\s*SERVER_PORT\\s*\\}\\}");
    if ((knownSource || fof) && std::regex_search(startup, portPlaceholder)) {
        variables.push_back(json{{"name", "服务器端口"}, {"description", "默认 27015,可修改。"},
            {"env_variable", "SERVER_PORT"}, {"default_value", "27015"},
            {"user_viewable", true}, {"user_editable", true}, {"rules", "required|integer|between:1,65535"}});
    }
}

// std::filesystem::path::stem() drives the collate facet (LCMapStringW);
// with a pathological file name it can throw std::runtime_error out of the
// CRT, which in a XAML event handler means fail-fast. Never let that escape.
std::string safeStem(const std::string& filename)
{
    try {
        // 先按 UTF-8 转宽 path 再回 UTF-8(直接 path(std::string).string()
        // 两端都按 CP_ACP,非 GBK 字符会抛 1113 或被替换)。
        return fsPathUtf8(fsPath(filename).stem());
    } catch (...) {
        // Manual fallback: strip the last extension.
        std::string s = filename;
        const size_t slash = s.find_last_of("/\\");
        const size_t dot = s.find_last_of('.');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
            s = s.substr(0, dot);
        }
        if (slash != std::string::npos) {
            s = s.substr(slash + 1);
        }
        return s;
    }
}

// 幻兽帕鲁/幸福工厂的 Windows 路径特例
json pathOverride(const std::string &appid)
{
    if (appid == "2394010") {
        return json{
            {"program", "Pal\\Binaries\\Win64\\PalServer-Win64-Shipping-Cmd.exe"},
            {"args", json::array({"-port=8211", "-players=32"})},
            {"client_appid", "1623730"},
            {"rcon", json{{"protocol", "source"},
                           {"host", "127.0.0.1"},
                           {"default_port", 25575},
                           {"config_file", "Pal/Saved/Config/WindowsServer/PalWorldSettings.ini"}}},
        };
    }
    if (appid == "1690800") {
        return json{
            {"program", "Engine\\Binaries\\Win64\\FactoryServer-Win64-Shipping-Cmd.exe"},
            {"args", json::array({"FactoryGame", "-unattended"})},
            {"stop_method", "ctrl_c"},
            {"startup_done", "Game Engine Initialized"},
            {"client_appid", "526870"},
        };
    }
    return json::object();
}

// 简易 shlex: 支持 "…"/'…' 引用与反斜杠转义(可处理 Linux egg 的启动命令)
std::vector<std::string> shlexSplit(const std::string &text)
{
    std::vector<std::string> tokens;
    std::string cur;
    char quote = 0;
    bool escaped = false;
    for (const char c : text) {
        if (escaped) {
            cur += c;
            escaped = false;
            continue;
        }
        if (c == '\\' && quote != '\'') {
            escaped = true;
            continue;
        }
        if (quote != 0) {
            if (c == quote) {
                quote = 0;
            } else {
                cur += c;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!cur.empty()) {
                tokens.push_back(cur);
                cur.clear();
            }
            continue;
        }
        cur += c;
    }
    if (escaped) {
        cur += '\\';
    }
    if (!cur.empty()) {
        tokens.push_back(cur);
    }
    return tokens;
}

} // namespace

