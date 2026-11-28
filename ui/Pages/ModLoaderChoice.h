#pragma once
/*
 * CCGSL - CoreCreateGameServerLauncher
 * Mod 页「加载器」选项的单一来源(F-511)。
 *
 * 改前的问题:同一个 UI 下拉框在三个平台上装的是**三套词表**,值却是同一个
 * 裸 std::string(`ModDownloadSpec::customLoader`),含义由 project.source 隐式决定:
 *   * modrinth   → loader 名("fabric"/"forge"/…)
 *   * curseforge → 数字 modLoaderType 的字符串形式("1"/"4"/"5"/"6",0=any)
 *   * hangar     → 平台 id("PAPER"/"WATERFALL"/"VELOCITY")
 * 于是:三份选项表在 `ModPageDetailDialogs.h` 里各写一遍、默认项判定又是三组裸
 * 字符串比较、CurseForge 的数字含义只写在注释里,下游还要
 * `std::atoi(customLoader.c_str())` 反解回整数(ModPageInstall.cpp)。
 * 把 Hangar 的 "PAPER" 或空串带进 CurseForge 分支不会有任何提示:
 * `atoi("PAPER") == 0` → 查询串里少一个 modLoaderType → 服务端返回空列表 →
 * 安装**静默失败**。
 *
 * 现在:选项行是 `LoaderOption{vocab, value, label}`,三份表合成
 * `loaderOptionsForSource()` 一份;默认项判定是 `isDefaultFor()`;下游换算走
 * `curseForgeLoaderType()`(词表不符 → -1,而不是静默 0)。
 *
 * 刻意保留的既有事实(不要顺手"改好"):
 *   * `value` 仍是**平台原样字符串** —— 查询串与版本列表缓存键直接用它,
 *     改成枚举再拼串会改变请求与缓存键;
 *   * 各平台选项的**顺序与显示名**逐字保持改前(界面可见)。
 */
#include <string>
#include <vector>

namespace ccgsl::ui {

// 加载器选项值装在**哪套词表**里。
enum class LoaderVocab {
    Modrinth,   // loader 名
    CurseForge, // 数字 modLoaderType 的字符串形式
    Hangar,     // 平台 id
};

// API 源 → 词表(modrinth 与其它来源都归 Modrinth:词表 = loader 名)。
inline LoaderVocab loaderVocabForSource(const std::string& source)
{
    if (source == "curseforge") {
        return LoaderVocab::CurseForge;
    }
    if (source == "hangar") {
        return LoaderVocab::Hangar;
    }
    return LoaderVocab::Modrinth;
}

// 一行加载器选项:词表 + 平台原样值 + 下拉显示名。
// 同一个类型既是选项表的一行,也是 `ModDownloadSpec::customLoader` 的类型
// (spec 侧只用得到 vocab/value,label 留给下拉框)。
struct LoaderOption {
    LoaderVocab vocab = LoaderVocab::Modrinth;
    std::string value;      // 平台原样值(空 = 用户没选,调用方按核心分型兜底)
    std::wstring label;     // 下拉框显示名

    bool empty() const { return value.empty(); }

    // CurseForge modLoaderType:只有 CurseForge 词表且值为纯数字时给 >=0,
    // 其它一律 -1。取代改前的 `std::atoi(value.c_str())` —— 后者对
    // "PAPER"(Hangar 词表)会静默返回 0,于是查询串里悄悄少一个参数。
    int curseForgeLoaderType() const
    {
        if (vocab != LoaderVocab::CurseForge || value.empty()) {
            return -1;
        }
        int n = 0;
        for (const char c : value) {
            if (c < '0' || c > '9') {
                return -1;
            }
            n = n * 10 + (c - '0');
            if (n > 1000) { // modLoaderType 值域极小;越界即视为非法
                return -1;
            }
        }
        return n;
    }

    // 该行是不是"检测到的那个"默认项 —— 三条判定规则从
    // ModPageDetailDialogs.h 原样搬来(按词表分派,不再由调用方各写一遍):
    //   curseforge: cfDetected > 0 且值等于它;hangar: 平台 id == PAPER;
    //   modrinth: 非空 loaderDetected 且值等于它。
    bool isDefaultFor(int cfDetected, const std::string& modrinthLoader) const
    {
        switch (vocab) {
        case LoaderVocab::CurseForge:
            return cfDetected > 0 && std::to_string(cfDetected) == value;
        case LoaderVocab::Hangar:
            return value == "PAPER";
        case LoaderVocab::Modrinth:
            return !modrinthLoader.empty() && value == modrinthLoader;
        }
        return false;
    }
};

// 某个 API 源的完整加载器选项表(**唯一一份**;顺序与显示名 = 界面历史顺序)。
inline std::vector<LoaderOption> loaderOptionsForSource(const std::string& source)
{
    const LoaderVocab vocab = loaderVocabForSource(source);
    if (vocab == LoaderVocab::CurseForge) {
        // modLoaderType:1=Forge 4=Fabric 5=Quilt 6=NeoForge(0=any,无对应选项)。
        return {
            { vocab, "1", L"Forge" },
            { vocab, "4", L"Fabric" },
            { vocab, "5", L"Quilt" },
            { vocab, "6", L"NeoForge" },
        };
    }
    if (vocab == LoaderVocab::Hangar) {
        return {
            { vocab, "PAPER", L"Paper" },
            { vocab, "WATERFALL", L"Waterfall" },
            { vocab, "VELOCITY", L"Velocity" },
        };
    }
    return {
        { vocab, "fabric", L"Fabric" },
        { vocab, "quilt", L"Quilt" },
        { vocab, "forge", L"Forge" },
        { vocab, "neoforge", L"NeoForge" },
        { vocab, "paper", L"Paper" },
        { vocab, "spigot", L"Spigot" },
        { vocab, "purpur", L"Purpur" },
        { vocab, "bukkit", L"Bukkit" },
        { vocab, "folia", L"Folia" },
    };
}

} // namespace ccgsl::ui
