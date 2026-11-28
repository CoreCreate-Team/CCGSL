/*
 * CCGSL - CoreCreateGameServerLauncher
 * CurseForge API Key 解析:用户自填优先,没填时用内置 Key。
 *
 * 为什么内置 Key 不写在仓库里:本仓库是公开的,密钥一旦提交就等于公开 ——
 * 任何人都能拿去刷配额,直到被 CurseForge 封掉。所以真实密钥放在本机
 * **未跟踪**的 core/CCGSLCurseForgeKey.local.h(已在 .gitignore 里),
 * 由 __has_include 引入,随构建编进 exe;仓库里的默认值是空字符串。
 *
 * 需要更换密钥时:改本机那个 local.h 后重新构建,不要提交它。
 */
#pragma once

#include <string>

namespace ccgsl {

// 内置 Key(编译期注入;仓库默认构建为空串)。
std::string builtinCurseForgeKey();

// 实际使用的 Key:设置页填了就用用户的,否则用内置的。所有 CurseForge
// 调用都应走这里,避免各处重复写"取值 + 回退"的逻辑。
std::string curseForgeApiKey();

} // namespace ccgsl
