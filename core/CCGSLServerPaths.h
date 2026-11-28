/*
 * CCGSL - CoreCreateGameServerLauncher
 * F-76:从 core/CCGSLCommon.h 按变更轴拆出的「开服目录」业务规则。
 */
#pragma once

#include <string>

namespace ccgsl {

// 服务器开服目录根(设置「服务器设置 → 开服目录」可改,默认 "Servers")。
std::string serverRootDir();

} // namespace ccgsl
