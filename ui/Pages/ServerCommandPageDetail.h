#pragma once

// ServerCommandPage 控制台输出小工具(日志翻译/着色/难度读取)。
// 仅在 ServerCommandPage.xaml.cpp 的 implementation 命名空间内包含。


namespace {
    namespace {

    // translate common server log phrases to Chinese.
    std::wstring translateLine(std::wstring line)
    {
        struct Mapping {
            const wchar_t* from;
            const wchar_t* to;
        };
        static const Mapping kMappings[] = {
            { L"Preparing spawn area", L"准备生成点区域中" },
            { L"Done (", L"完成 (" },
            { L"For help, type \"help\"", L"输入 \"help\" 获取帮助" },
            { L"Starting minecraft server version", L"正在启动 Minecraft 服务器版本" },
            { L"Stopping server", L"正在关闭服务器" },
            { L"Saving chunks for level", L"正在保存区块" },
            { L"EULA", L"最终用户许可协议" },
            { L"Starting Minecraft server on", L"正在启动 Minecraft 服务器" },
            { L"Preparing level", L"正在准备世界" },
            { L"Loading properties", L"正在加载配置" },
        };
        for (const auto& m : kMappings) {
            const std::wstring from(m.from);
            const std::wstring to(m.to);
            size_t pos = 0;
            while ((pos = line.find(from, pos)) != std::wstring::npos) {
                line.replace(pos, from.size(), to);
                pos += to.size();
            }
        }
        return line;
    }

    // 控制台日志级别配色(级别分类共用 ServerFilesPageHighlight.h 的
    // logLevelForLine;配色为控制台专用,与编辑器高亮色板独立)。
    constexpr uint32_t kConsoleInfoRgb = 0x34B960;
    constexpr uint32_t kConsoleWarnRgb = 0xC48B21;
    constexpr uint32_t kConsoleErrorRgb = 0xD62715;
    constexpr uint32_t kConsoleDebugRgb = 0x167AE8;

    SolidColorBrush levelBrush(uint32_t rgb)
    {
        SolidColorBrush b;
        b.Color(Windows::UI::Color{ 0xFF,
                                    static_cast<uint8_t>((rgb >> 16) & 0xFF),
                                    static_cast<uint8_t>((rgb >> 8) & 0xFF),
                                    static_cast<uint8_t>(rgb & 0xFF) });
        return b;
    }

    // Map server.properties difficulty= value to the ComboBox index.
    // F-570:改调 core 的 parseKeyValueLines(原来这里手抄了一遍同一套
    // "跳过 #/空行 → split('=') → trim" 规则)。语义按已定决策**接受 core**:
    // 重复键时取**最后**一条(原来是取首个匹配后 break)。
    int readDifficultyIndex(const std::string& serverDir)
    {
        const auto props =
            ccgsl::parseKeyValueLines(ccgsl::readFile(serverDir + "/server.properties"));
        const auto it = props.find("difficulty");
        if (it != props.end()) {
            const std::string value = ccgsl::toLower(it->second);
            if (value == "peaceful") {
                return 0;
            }
            if (value == "easy") {
                return 1;
            }
            if (value == "normal") {
                return 2;
            }
            if (value == "hard") {
                return 3;
            }
        }
        return -1;
    }

    } // namespace
} // namespace

