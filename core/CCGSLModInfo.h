/*
 * CCGSL - CoreCreateGameServerLauncher
 * 服务器已安装资源(模组/插件)概览:枚举 mods/plugins 目录,
 * 从 jar 内元数据(plugin.yml / fabric.mod.json / mods.toml)读取名字与版本。
 */
#pragma once

#include <string>
#include <vector>

namespace ccgsl {

struct ModInfoEntry {
    std::wstring fileName; // 磁盘上的文件名(含 .lock 后缀,重命名时直接用)
    std::wstring name;     // 资源名(元数据优先,否则文件名去 .jar)
    std::wstring version;  // 资源版本(元数据,可能为空)
    bool isMod = false;    // true=模组 false=插件
    // 已禁用:x.jar 被改名为 x.jar.lock。这是"禁用"的唯一事实来源 ——
    // 服务端加载器只认 .jar,改名即等于不加载,不依赖任何外部配置。
    bool disabled = false;
};

// 读取服务器 mods/plugins 目录中的资源概览(mods 在前,plugins 在后;
// 同组内启用的在前、已禁用的在后)。
std::vector<ModInfoEntry> enumerateServerResources(const std::string& serverDir);

// 启用/禁用单个资源:禁用 = 追加 .lock,启用 = 去掉 .lock。
// 失败时 errorOut 带可直接展示给用户的原因(文件被占用/重名/无权限)。
bool setResourceDisabled(const std::string& serverDir, const std::wstring& fileName,
                         bool disabled, std::string& errorOut);

} // namespace ccgsl
