/*
 * CCGSL - CoreCreateGameServerLauncher
 * F-76:从 core/CCGSLCommon.h 按变更轴拆出的「核心家族目录」——核心类型
 * 识别、图标键、Modrinth/CurseForge loader 映射、核心文件名解析、Mod 平台源。
 * 这是业务知识:原先埋在一个叫 Common utilities 的模块里,难以被发现。
 * 规则表本体仍在 core/CCGSLCoreRules.h,这里只放面向调用方的门面。
 */
#pragma once

#include <string>
#include <vector>

namespace ccgsl {

// 返回规范小写类型(paper/purpur/pufferfish/leaves/spigot/folia/canvas/
// velocity/waterfall/bungeecord/waterdog/forge/neoforge/fabric/quilt/
// mohist/arclight/catserver/banner),识别失败返回空。
std::string detectCoreTypeByName(const std::string& coreFileName);
// jar 内部元数据识别(MANIFEST / plugin.yml / mods.toml / fabric.mod.json)。
std::string detectCoreTypeFromJar(const std::string& corePath);
// 综合识别:文件名优先,其次 jar 元数据(corePath 为 jar 路径)。
std::string detectCoreType(const std::string& corePath);

// 核心类型规范名清单(单一实现:图标匹配与核心识别共用,按匹配优先级
// 排序:插件/混合/模组/代理)。
const std::vector<std::string>& coreLogoKeys();

// 核心文件名/类型 → Logo 键(单一实现:IconUtils 与服务器管理页卡片
// 共用):serverType 精确命中或文件名字干前缀命中,返回规范名
// (调用方拼 CCGSL/CoreLogos/<key>.png);未命中返回空。
std::string matchCoreLogoKey(const std::string& coreFileName,
                             const std::string& serverType);

// 核心/加载器类型 → 规范键(单一实现:规则表在 core/CCGSLCoreRules.h,
// 与 coreProfileFor 共用同一张表):识别 paper/purpur/pufferfish/spigot/
// folia/leaves/canvas/forge/neoforge/fabric/quilt/mohist/arclight/
// catserver/banner/sponge/velocity/waterfall/bungeecord/waterdog/
// bedrock/pocketmine/nukkit,识别失败返回空。
std::string canonicalCoreType(const std::string& nameOrType);

// 规范类型 → Modrinth loader 名(空 = 不限加载器):mod 页搜索与 MCP
// facet 共用(纸面家族 → paper,mohist/arclight/catserver/banner → forge)。
std::string modrinthLoaderFor(const std::string& canonicalType);

// 规范类型 → CurseForge modLoaderType:1=Forge 4=Fabric 5=Quilt 6=NeoForge 0=any。
int cfLoaderFor(const std::string& canonicalType);

// 规范类型 → 插件平台(true:plugins/,false:mods/;含代理端)。
bool isPluginFamily(const std::string& canonicalType);

// 规范类型 → 是否插件平台**服务端**(不含代理端;MCP 推荐理由按它判定,
// 改前那两处各自列字面量、已经漂移:pufferfish/leaves 只在推荐列表里出现)。
bool isPluginServerCore(const std::string& canonicalType);

// 规范类型 → MCP 附加包推荐分组(paper/folia/forge/fabric/proxy;空 = 无推荐)。
std::string coreRecommendGroupOf(const std::string& canonicalType);

// 已下载核心条目字段兜底解析(单一实现:下载页卡片与新建页选择对话框
// 共用):type/mc/build 为空时按文件名兜底(detectCoreTypeByName/
// parseCoreMcVersion/parseCoreBuild)。
void resolveCoreFieldsFromName(const std::string& fileName,
                               std::string& type, std::string& mc, std::string& build);

// Mod 平台源(单一实现:来源下拉框索引 ↔ 源名映射,ModPage 各分支共用):
constexpr const char* kModSourceModrinth = "modrinth";
constexpr const char* kModSourceCurseforge = "curseforge";
constexpr const char* kModSourceHangar = "hangar";

// 索引 → 源名:0=modrinth 1=curseforge 2=hangar,未知索引回退 modrinth。
std::string modSourceName(int index);

// 源名 → 索引(未知回退 0=modrinth)。
int modSourceIndex(const std::string& source);

// 从核心文件名解析 MC 版本(单一实现:下载页已下载卡片与新建服务器页共用):
// 匹配 1-2 段数字版本(如 26.2 / 1.21.11),失败返回空。
std::string parseCoreMcVersion(const std::string& fileName);

// 从核心文件名解析构建号(单一实现,同上):版本号之后的段,
// 去掉 -/_ 前缀,纯数字时加 "#" 前缀;失败返回空。
std::string parseCoreBuild(const std::string& fileName, const std::string& mcVersion);

} // namespace ccgsl
