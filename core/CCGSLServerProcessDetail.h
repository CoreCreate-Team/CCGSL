#pragma once

// ServerProcess 内部小工具(首次启动时间戳/错误行喂入/玩家进出解析)。
// 仅在 CCGSLServerProcess 相关 cpp 的 namespace ccgsl 内包含。

namespace {
// 首次成功启动时在服务器配置中记录时间戳(概览页已运行时间/日历使用)。
void stampFirstStart(const std::string& name, const json& cfg)
{
    if (jget(cfg, "first_start_time", 0LL) != 0) {
        return;
    }
    json stamped = cfg;
    stamped["first_start_time"] = static_cast<long long>(std::time(nullptr));
    CCGSLServerManager::instance().writeServerConfig(name, stamped);
}

// Feed a text block line-by-line to the error handler; return the incremental explanations.
std::wstring feedErrorHandler(CCGSLServerErrorHandler* handler, std::string& pending,
                              const std::wstring& text)
{
    std::wstring result;
    if (!handler) {
        return result;
    }
    const std::string utf8 = wideToUtf8(text);
    size_t start = 0;
    for (size_t i = 0; i < utf8.size(); ++i) {
        if (utf8[i] == '\n') {
            const std::string line = pending + utf8.substr(start, i - start);
            pending.clear();
            start = i + 1;
            result += utf8ToWide(handler->detect(line));
        }
    }
    pending += utf8.substr(start);
    return result;
}

bool envFlag(const char* name)
{
    char buf[16] = {};
    return GetEnvironmentVariableA(name, buf, 16) > 0 && buf[0] == '1';
}

// extract join/leave events from the decoded output.
void updatePlayers(RunningServer& rs, const std::wstring& text)
{
    size_t pos = 0;
    while ((pos = text.find(L"logged in with entity id", pos)) != std::wstring::npos) {
        const size_t bracket = text.rfind(L"]: ", pos);
        if (bracket != std::wstring::npos) {
            const size_t nameStart = bracket + 3;
            const size_t nameEnd = text.find(L"[/", nameStart);
            if (nameEnd != std::wstring::npos && nameEnd > nameStart) {
                rs.players.insert(text.substr(nameStart, nameEnd - nameStart));
            }
        }
        pos += 1;
    }
    // 基岩版 BDS:Player connected: <名字>, xuid: ... / Player disconnected: ...
    pos = 0;
    while ((pos = text.find(L"Player connected: ", pos)) != std::wstring::npos) {
        const size_t start = pos + 18;
        const size_t end = text.find(L',', start);
        if (end != std::wstring::npos && end > start) {
            rs.players.insert(text.substr(start, end - start));
        }
        pos = start;
    }
    pos = 0;
    while ((pos = text.find(L"Player disconnected: ", pos)) != std::wstring::npos) {
        const size_t start = pos + 21;
        const size_t end = text.find(L',', start);
        if (end != std::wstring::npos && end > start) {
            rs.players.erase(text.substr(start, end - start));
        }
        pos = start;
    }
    pos = 0;
    while ((pos = text.find(L" left the game", pos)) != std::wstring::npos) {
        const size_t bracket = text.rfind(L"]: ", pos);
        if (bracket != std::wstring::npos && pos > bracket + 3) {
            std::wstring name = text.substr(bracket + 3, pos - (bracket + 3));
            while (!name.empty() && (name.back() == L' ' || name.back() == L'\r')) {
                name.pop_back();
            }
            if (!name.empty()) {
                rs.players.erase(name);
            }
        }
        pos += 1;
    }
}

} // namespace

