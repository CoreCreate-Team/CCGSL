#pragma once
// NOTE: this header deliberately contains NO #include lines.
// It must be #included INSIDE `namespace winrt::CCGSL::implementation`,
// AFTER `#include "pch.h"`, `#include "DownloadPage.xaml.h"`, and the global
// using-directives (using namespace winrt; using namespace Microsoft::UI::Xaml;
//  using namespace Microsoft::UI::Xaml::Controls;
//  using namespace Microsoft::UI::Xaml::Media;), because its code relies on
// those names being in scope.

    namespace {

    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    std::string fileNameFromUrl(const std::string& url)
    {
        std::string path = url;
        const size_t q = path.find('?');
        if (q != std::string::npos) {
            path = path.substr(0, q);
        }
        const size_t slash = path.find_last_of('/');
        return slash == std::string::npos ? path : path.substr(slash + 1);
    }

    // 中文简介 (mcjars.app 的英文简介作为回退)。
    std::string coreDescriptionZh(const std::string& coreName)
    {
        static const std::map<std::string, std::string> kDesc = {
            {"paper", "PaperMC 的服务端核心，支持 Bukkit 和 Spigot 插件。"},
            {"purpur", "基于 Paper，可调整飞行、鞘翅等游戏机制。"},
            {"pufferfish", "基于 Paper，优化实体和区块处理，适合高负载生存服。"},
            {"spigot", "支持 Bukkit 和 Spigot 插件的服务端核心。"},
            {"folia", "基于 Paper，可在多个 CPU 核心上并行处理不同区域。"},
            {"leaves", "基于 Paper，针对原版机制和生电玩法进行优化。"},
            {"canvas", "基于 Folia，针对多线程区域处理进行优化。"},
            {"vanilla", "Minecraft 官方服务端，适合原版玩法。"},
            {"forge", "用于加载 Forge 模组的 Minecraft 服务端。"},
            {"neoforge", "源自 Forge，用于加载 NeoForge 模组。"},
            {"fabric", "用于加载 Fabric 模组的轻量级服务端。"},
            {"quilt", "基于 Fabric，支持 Quilt 和兼容的 Fabric 模组。"},
            {"mohist", "可同时运行 Forge 或 NeoForge 模组与 Bukkit 或 Spigot 插件，具体取决于核心版本。"},
            {"arclight", "基于 Mixin，可在同一服务器上运行模组和插件。"},
            {"sponge", "为模组服务器提供 Sponge API。"},
            {"banner", "基于 Mohist，可同时运行模组和插件。"},
            {"catserver", "可同时运行 Forge 模组和 Bukkit 插件。"},
            {"bungeecord", "连接多台 Minecraft 服务器的代理。"},
            {"waterfall", "基于 BungeeCord 的群组服代理。"},
            {"velocity", "连接多台 Minecraft 服务器，支持玩家信息转发。"},
        };
        const auto it = kDesc.find(ccgsl::ui::coreKeyOf(coreName));
        const std::string zh = it != kDesc.end()
            ? it->second
            : "选择核心版本后即可下载。";
        // 简介是应用内置文案:英文模式走翻译表,未命中回退中文。
        return ccgsl::wideToUtf8(ccgsl::trs(ccgsl::utf8ToWide(zh).c_str()));
    }

    std::string coreLogoPath(const std::string& coreName)
    {
        const std::string p = ccgsl::assetPath(
            "CCGSL/CoreLogos/" + ccgsl::ui::coreKeyOf(coreName) + ".png");
        return ccgsl::fileExists(p) ? p : std::string();
    }

    // MC 版本 → 最低 Java 大版本:统一走 core 的 CCGSLJavaDetector
    // (单一实现,避免与 MCP/AI 判断漂移)。
    int minJavaForVersion(const std::string& v)
    {
        return ccgsl::CCGSLJavaDetector::minJavaMajorForMcVersion(v);
    }

    // Java 版本字符串("21.0.11"/"1.8.0_402")→ 大版本号。
    int javaMajorOf(const std::string& ver)
    {
        const size_t dot = ver.find('.');
        const std::string first = dot == std::string::npos ? ver : ver.substr(0, dot);
        try {
            const int m = std::stoi(first);
            return m == 1 ? 8 : m;
        } catch (...) {
            return 0;
        }
    }

    } // namespace
