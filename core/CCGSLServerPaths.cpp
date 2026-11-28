#include "pch.h"

#include "CCGSLServerPaths.h"
#include "CCGSLEncoding.h"

#include "CCGSLConfigManager.h"
#include "CCGSLFileUtils.h"

#include <filesystem>
#include <string>

namespace ccgsl {
std::string serverRootDir()
{
    // 设置「服务器设置 → 开服目录」可改;空值回退默认 "Servers"。
    std::string base = CCGSLConfigManager::instance().value("Server", "serverDirectory", "");
    if (base.empty()) {
        base = "Servers";
    }
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    if (base.empty()) {
        base = "Servers";
    }
    // 相对路径锚定到应用数据目录(exe 目录),避免工作目录不同导致
    // 服务器/下载文件被写到别处。
    if (!std::filesystem::path(utf8ToWide(base)).is_absolute()) {
        base = dataPath(base);
    }
    return base;
}

} // namespace ccgsl
