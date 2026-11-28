#pragma once

// ModPage 内部小工具(镜像/解析)。
// 仅在 ModPage 相关 cpp 的 implementation 命名空间内、
// ModPageDetailDialogs.h 之前包含。
// 注:服务器 MC 版本探测原在本头里(F-505),现已移到
// ui/Pages/ModPageVersionDetect.h/.cpp 的**单一定义**(匿名命名空间会让每个
// 包含者各持一份函数与缓存),调用方需在**文件作用域**包含该头。

namespace {

    // 搜索/列表每页条数(单一来源)。
    // 三个上游的参数名**各不相同**,不能统一成一个名字:
    //   Modrinth   /v2/search?limit=<n>&offset=<offset>
    //   CurseForge /v1/mods/search?pageSize=<n>&index=<offset>
    //   Hangar     /api/v1/projects?limit=<n>&offset=<offset>
    // 页数换算(totalCount → pages)与翻页偏移也必须用同一个值。
    constexpr int kSearchPageSize = 24;

    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    std::string urlEncode(const std::string& s)
    {
        static const char* kHex = "0123456789ABCDEF";
        std::string out;
        out.reserve(s.size() * 3);
        for (const unsigned char c : s) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                || c == '-' || c == '_' || c == '.' || c == '~') {
                out += static_cast<char>(c);
            } else {
                out += '%';
                out += kHex[c / 16];
                out += kHex[c % 16];
            }
        }
        return out;
    }

    // 服务器类型 → Modrinth loader 名(空 = 不限加载器)。
    // 分类一律派生自 ccgsl::canonicalCoreType + modrinthLoaderFor(单一实现)。
    std::string modrinthLoaderFor(const std::string& t, const std::string& coreName)
    {
        const std::string canonical = ccgsl::canonicalCoreType(t);
        if (canonical.empty()) {
            return ccgsl::modrinthLoaderFor(ccgsl::canonicalCoreType(coreName));
        }
        return ccgsl::modrinthLoaderFor(canonical);
    }

    // CurseForge modLoaderType:1=Forge 4=Fabric 5=Quilt 6=NeoForge 0=any。
    // 分类派生自 ccgsl::cfLoaderFor(单一实现)。
    int cfLoaderFor(const std::string& t)
    {
        return ccgsl::cfLoaderFor(ccgsl::canonicalCoreType(t));
    }

    bool hasError(const json& v)
    {
        return v.is_object() && v.contains("__error");
    }

    std::string releaseListKey(const std::string& source, const std::string& projectId,
                               const std::string& mc, const std::string& loader)
    {
        return source + "|" + projectId + "|" + mc + "|" + loader;
    }

    // MCIM 镜像加速(mcimirror.top):开启「翻译/加速」时替换官方 API 域名。
    std::string mcimModrinthBase() { return "https://mod.mcimirror.top/modrinth"; }
    std::string mcimCfBase() { return "https://mod.mcimirror.top/curseforge"; }

    // 文件下载镜像映射(MCIM 官方文档):
    //   cdn.modrinth.com / edge.forgecdn.net / mediafilez.forgecdn.net → mod.mcimirror.top(路径不变)。
    std::string mirrorFileUrl(const std::string& url)
    {
        auto replaceHost = [](std::string u, const std::string& host, const std::string& newHost) {
            const std::string marker = "://" + host;
            const size_t pos = u.find(marker);
            if (pos != std::string::npos) {
                u.replace(pos + 3, host.size(), newHost);
            }
            return u;
        };
        std::string u = url;
        u = replaceHost(u, "cdn.modrinth.com", "mod.mcimirror.top");
        u = replaceHost(u, "edge.forgecdn.net", "mod.mcimirror.top");
        u = replaceHost(u, "mediafilez.forgecdn.net", "mod.mcimirror.top");
        return u;
    }

    // 资源类型:0=全部 1=模组 2=插件
    int currentType(const ComboBox& box)
    {
        return (std::max)(0, box.SelectedIndex());
    }

    // MCIM 翻译/加速开关(CheckBox)。
    bool mcimOn(const CheckBox& box)
    {
        return box.IsChecked().GetBoolean();
    }

    // 安装选项弹窗的共享控件与状态(异步回填跨 lambda 共享)。
    struct InstallDialogState {
        ComboBox modeBox{ nullptr };
        ComboBox gvBox{ nullptr };
        ComboBox loaderBox{ nullptr };
        ComboBox verBox{ nullptr };
        TextBlock rvHint{ nullptr };
        StackPanel custom{ nullptr };
        // F-511:下拉框每一项的**值 + 词表**(不再只存裸字符串 —— 下游要靠词表
        // 决定怎么拼查询串/怎么反解 modLoaderType)。
        std::shared_ptr<std::vector<ccgsl::ui::LoaderOption>> loaderValues;
        std::shared_ptr<std::vector<std::string>> verKeys;
        std::shared_ptr<std::string> loadedKey;
    };

} // namespace

