#pragma once

// ServerOverviewPage 的全局匿名命名空间工具块:H / fmtMb / fmtRate / accentColor /
// configLabelZh / collectSteamConnPorts / applySteamRconPort。
// 本头文件不含 #include:使用前必须已包含 pch.h 与相关头文件,并已声明
// `using json = nlohmann::json;`、`using namespace winrt;`、
// `using namespace Microsoft::UI::Xaml;`、
// `using namespace Microsoft::UI::Xaml::Controls;` 等,
// 再于 `namespace winrt::CCGSL::implementation` 内部(与原匿名块位置一致)包含本文件。

    namespace {
    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    // 配置概览"文件在、却读成空"时的自动重读上限(约 3×150ms):
    // 够覆盖服务端重写 server.properties 的窗口,又不至于读不到时一直重读。
    constexpr int kMaxConfigRetry = 3;

    // 内存大小人性化: MB -> "1.5 GB" / "512 MB"
    std::wstring fmtMb(double mb)
    {
        std::wostringstream oss;
        if (mb >= 1024.0) {
            oss << std::fixed << std::setprecision(1) << (mb / 1024.0) << L" GB";
        } else {
            oss << std::fixed << std::setprecision(0) << mb << L" MB";
        }
        return oss.str();
    }

    // 速率人性化: B/s -> "1.5 MB/s" / "800 KB/s" / "96 B/s"
    std::wstring fmtRate(double bps)
    {
        std::wostringstream oss;
        if (bps >= 1024.0 * 1024.0) {
            oss << std::fixed << std::setprecision(1) << (bps / (1024.0 * 1024.0)) << L" MB/s";
        } else if (bps >= 1024.0) {
            oss << std::fixed << std::setprecision(0) << (bps / 1024.0) << L" KB/s";
        } else {
            oss << std::fixed << std::setprecision(0) << bps << L" B/s";
        }
        return oss.str();
    }

    // 主题强调色(折线图配色),取不到时用默认蓝色。
    winrt::Windows::UI::Color accentColor()
    {
        return winrt::unbox_value_or<winrt::Windows::UI::Color>(
            Application::Current().Resources().Lookup(box_value(L"SystemAccentColor")),
            winrt::Windows::UI::Color{ 0xFF, 0x00, 0x78, 0xD4 });
    }

    // server.properties 键名的功能性中文说明(说明用途,非字面直译);
    // 未收录的键回退显示原键名。静态表,返回指针长期有效。
    const wchar_t* configLabelZh(const std::string& key)
    {
        static const std::map<std::string, std::wstring> kLabels = {
            { "server-port", L"服务器端口" },
            { "server-portv6", L"服务器端口(IPv6)" },
            { "server-name", L"服务器名称" },
            { "allow-cheats", L"允许作弊" },
            { "allow-list", L"启用白名单(allowlist.json)" },
            { "default-player-permission-level", L"默认玩家权限" },
            { "player-idle-timeout", L"挂机踢出时间(分钟)" },
            { "tick-distance", L"刻距(区块)" },
            { "max-threads", L"最大工作线程数" },
            { "server-authoritative-movement", L"服务端权威移动" },
            { "texturepack-required", L"强制使用材质包" },
            { "content-log-file-enabled", L"内容日志写入文件" },
            { "compression-threshold", L"网络压缩阈值" },
            { "correct-player-movement", L"修正玩家移动" },
            { "server-authoritative-block-breaking", L"服务端权威破坏方块" },
            { "server-ip", L"绑定 IP(留空监听全部)" },
            { "motd", L"服务器描述(MOTD)" },
            { "gamemode", L"默认游戏模式" },
            { "force-gamemode", L"强制游戏模式" },
            { "difficulty", L"游戏难度" },
            { "hardcore", L"极限模式(死亡封禁)" },
            { "pvp", L"允许玩家互斗(PVP)" },
            { "online-mode", L"正版验证" },
            { "white-list", L"白名单" },
            { "enforce-whitelist", L"强制白名单" },
            { "max-players", L"最大玩家数" },
            { "view-distance", L"视距(区块)" },
            { "simulation-distance", L"模拟距离(区块)" },
            { "spawn-protection", L"出生点保护范围(格)" },
            { "level-name", L"世界存档名称" },
            { "level-seed", L"世界种子" },
            { "level-type", L"世界类型" },
            { "generate-structures", L"生成结构(村庄/要塞等)" },
            { "allow-nether", L"允许下界" },
            { "allow-end", L"允许末地" },
            { "allow-flight", L"允许飞行" },
            { "spawn-monsters", L"生成怪物" },
            { "spawn-animals", L"生成动物" },
            { "spawn-npcs", L"生成村民" },
            { "enable-command-block", L"允许命令方块" },
            { "max-world-size", L"最大世界半径(格)" },
            { "max-build-height", L"最大建筑高度" },
            { "op-permission-level", L"OP 权限等级" },
            { "function-permission-level", L"函数权限等级" },
            { "player-idle-timeout", L"挂机踢出时间(分钟)" },
            { "enable-rcon", L"启用 RCON 远程控制" },
            { "rcon.port", L"RCON 端口" },
            { "rcon.password", L"RCON 密码" },
            { "broadcast-rcon-to-ops", L"RCON 消息发给管理员" },
            { "broadcast-console-to-ops", L"控制台消息发给管理员" },
            { "enable-query", L"启用 Query 查询协议" },
            { "query.port", L"Query 端口" },
            { "enable-status", L"在服务器列表显示状态" },
            { "hide-online-players", L"隐藏在线玩家" },
            { "resource-pack", L"资源包下载地址" },
            { "resource-pack-prompt", L"资源包提示语" },
            { "resource-pack-sha1", L"资源包 SHA1 校验" },
            { "require-resource-pack", L"强制使用资源包" },
            { "text-filtering-config", L"聊天文本过滤配置" },
            { "network-compression-threshold", L"网络压缩阈值" },
            { "max-tick-time", L"单 Tick 最大耗时(毫秒)" },
            { "sync-chunk-writes", L"同步区块写入" },
            { "entity-broadcast-range-percentage", L"实体广播范围(%)" },
            { "rate-limit", L"连接频率限制" },
            { "prevent-proxy-connections", L"拦截代理连接" },
            { "use-native-transport", L"原生传输(Linux 优化)" },
            { "enforce-secure-profile", L"强制聊天签名" },
            { "snooper-enabled", L"允许统计数据上报" },
            { "enable-jmx-monitoring", L"启用 JMX 监控" },
            { "max-chained-neighbor-updates", L"连锁方块更新上限" },
            { "log-ips", L"记录玩家 IP" },
            { "initial-enabled-packs", L"初始启用数据包" },
            { "initial-disabled-packs", L"初始禁用数据包" },
            { "bug-report-link", L"BUG 反馈链接" },
        };
        const auto it = kLabels.find(key);
        return it == kLabels.end() ? nullptr : it->second.c_str();
    }

    // 收集 Steam 服务器的连接端口(启动参数 → var_values → egg ports 依次兜底)。
    std::vector<std::string> collectSteamConnPorts(const json& extra)
    {
        std::vector<std::string> conn;
        const auto addPort = [&conn](const std::string& v) {
            if (v.empty()) {
                return;
            }
            try {
                const int p = std::stoi(v);
                if (p >= 1 && p <= 65535
                    && std::find(conn.begin(), conn.end(), v) == conn.end()) {
                    conn.push_back(v);
                }
            } catch (...) {
            }
        };
        // --- 连接端口:优先启动参数中的 -port= / ?Port= 形式 ---
        const json args = ccgsl::jget(extra, "args", json::array());
        if (args.is_array()) {
            std::string prev;
            for (const auto& a : args) {
                if (!a.is_string()) {
                    continue;
                }
                const std::string t = a.get<std::string>();
                const std::string low = ccgsl::toLower(t);
                const size_t eq = t.find('=');
                const std::string key = eq == std::string::npos ? low : low.substr(0, eq);
                if (key.find("port") != std::string::npos
                    && key.find("rcon") == std::string::npos) {
                    if (eq != std::string::npos) {
                        addPort(t.substr(eq + 1));
                    }
                } else if (ccgsl::toLower(prev).find("port") != std::string::npos
                           && t.find_first_not_of("0123456789") == std::string::npos) {
                    addPort(t);
                }
                prev = t;
            }
        }
        // 兜底:var_values 中的 SERVER_PORT / GAME_PORT 等连接端口变量。
        const json varValues = ccgsl::jget(extra, "var_values", json::object());
        if (conn.empty() && varValues.is_object()) {
            for (const auto& [k, v] : varValues.items()) {
                const std::string env = ccgsl::toLower(k);
                if (env.find("rcon") != std::string::npos
                    || env.find("port") == std::string::npos) {
                    continue;
                }
                if (v.is_string()) {
                    addPort(v.get<std::string>());
                } else if (v.is_number_integer()) {
                    addPort(std::to_string(v.get<int>()));
                }
            }
        }
        // 最后兜底:egg 记录的 ports(内置游戏为连接端口数组)。
        if (conn.empty()) {
            const json ports = ccgsl::jget(extra, "ports", json::array());
            if (ports.is_array()) {
                for (const auto& p : ports) {
                    if (p.is_number_integer()) {
                        addPort(std::to_string(p.get<int>()));
                    } else if (p.is_string()) {
                        addPort(p.get<std::string>());
                    }
                }
            }
        }
        return conn;
    }

    // 刷新 RCON 端口文本与显隐(读取实际配置文件,未启用时提示,不显示 egg 默认值)。
    void applySteamRconPort(const json& extra, const std::string& name, const TextBlock& rconTb)
    {
        // --- RCON 端口:读取实际配置文件,未启用时提示,不显示 egg 默认值 ---
        json rcon = ccgsl::jget(extra, "rcon", json::object());
        if (rcon.empty()) {
            // 配置里可能没有 rcon 字段:按 AppID 回退游戏定义。
            rcon = ccgsl::CCGSLSteamEgg::rconFallback(ccgsl::jget(extra, "appid", std::string()));
        }
        if (rcon.is_object() && !rcon.empty()) {
            const std::string host = ccgsl::jget(rcon, "host", std::string("127.0.0.1"));
            const int defaultPort = ccgsl::jget(rcon, "default_port", 0);
            const std::string cfgFile = ccgsl::jget(rcon, "config_file", std::string());
            std::string actual;
            if (!cfgFile.empty()) {
                const std::string iniText = ccgsl::readFile(
                    ccgsl::CCGSLServerManager::instance().serverDir(name) + "/" + cfgFile);
                const auto resolved = ccgsl::CCGSLRconClient::parsePalworldRcon(
                    iniText, host, defaultPort > 0 ? defaultPort : 25575);
                if (resolved) {
                    actual = std::to_string(resolved->port);
                }
            }
            if (!actual.empty()) {
                rconTb.Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"RCON 端口: ")) + actual));
            } else if (defaultPort > 0) {
                rconTb.Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"RCON 端口: "))
                              + ccgsl::wideToUtf8(ccgsl::trs(L"启动后自动开启 ("))
                              + std::to_string(defaultPort) + ")"));
            } else {
                rconTb.Text(ccgsl::tr(L"RCON 端口: 启动后自动开启"));
            }
            rconTb.Visibility(Visibility::Visible);
        } else {
            rconTb.Visibility(Visibility::Collapsed);
        }
    }
    } // namespace
