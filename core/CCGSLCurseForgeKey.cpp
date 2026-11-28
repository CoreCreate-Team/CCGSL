#include "pch.h"
#include "CCGSLCurseForgeKey.h"

#include "CCGSLConfigManager.h"

#if __has_include("CCGSLCurseForgeKey.local.h")
#include "CCGSLCurseForgeKey.local.h" // 本机密钥(不进仓库)
#endif

namespace ccgsl {

std::string builtinCurseForgeKey()
{
#ifdef CCGSL_CURSEFORGE_KEY
    return std::string(CCGSL_CURSEFORGE_KEY);
#else
    return std::string();
#endif
}

std::string curseForgeApiKey()
{
    const std::string user = CCGSLConfigManager::instance().value(
        "ModpackConverter", "CurseForgeApiKey", "");
    if (!user.empty()) {
        return user;
    }
    return builtinCurseForgeKey();
}

} // namespace ccgsl
