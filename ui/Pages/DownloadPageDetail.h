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
            {"paper", "PaperMC 出品的高性能服务器核心，支持 Bukkit/Spigot 插件，性能远超原版，是目前使用最广泛的插件服核心。"},
            {"purpur", "基于 Paper 的深度可配置核心，内置大量有趣的游戏机制开关（飞行、鞘翅等），可玩性与性能兼得。"},
            {"pufferfish", "Paper 的性能特化分支，针对实体与区块处理进一步优化，适合高负载生存服务器。"},
            {"spigot", "经典插件服务器核心，Bukkit 的官方优化分支，插件兼容性最广，教程资料最多。"},
            {"folia", "Paper 的多线程区域化分支，把不同区块分散到多核并行处理，专为大型服务器设计。"},
            {"leaves", "基于 Paper 修复原版特性的高性能核心，面向生电玩家做了大量原版向修复与优化。"},
            {"canvas", "Folia 的性能特化分支，在区域化多线程基础上进一步优化，追求极致性能。"},
            {"vanilla", "Minecraft 官方原版服务器，无插件、无模组，纯净原版体验。"},
            {"forge", "历史最悠久的模组加载器，模组生态最丰富，覆盖 1.8 至今的全部版本。"},
            {"neoforge", "Forge 的社区主导分支，1.20.1 起的主力模组加载器，开发活跃、更新迅速。"},
            {"fabric", "轻量级模组加载器，启动快、更新快，现代模组服的热门选择。"},
            {"quilt", "基于 Fabric 的社区分支，完全兼容 Fabric 模组生态。"},
            {"mohist", "混合核心：同时支持 Forge/NeoForge 模组与 Bukkit/Spigot 插件，适合模组+插件服。"},
            {"arclight", "基于 Mixin 的混合核心，支持多种模组加载器与插件并存。"},
            {"sponge", "面向模组服的 API 平台，数据驱动设计，跨版本兼容。"},
            {"banner", "基于 Mohist 的高性能混合核心，同时支持模组与插件。"},
            {"catserver", "国产混合核心，支持 Forge 模组与 Bukkit 插件，曾广泛使用。"},
            {"bungeecord", "群组服代理核心，将多个子服务器连接成一个网络。"},
            {"waterfall", "BungeeCord 的性能优化分支，群组服代理核心。"},
            {"velocity", "现代高性能群组服代理，支持更好的安全性与转发功能。"},
        };
        const auto it = kDesc.find(ccgsl::ui::coreKeyOf(coreName));
        const std::string zh = it != kDesc.end()
            ? it->second
            : "高性能 Minecraft 服务器核心，点击卡片选择版本并下载。";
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
