#pragma once

#include <string>
#include <string_view>

namespace ccgsl {

inline constexpr std::string_view kCoreMirrorsOrigin = "https://www.coremirrors.com";
inline constexpr auto kCoreMirrorsHost = kCoreMirrorsOrigin.substr(std::string_view("https://").size());

inline std::string coreMirrorsApiBase()
{
    return std::string(kCoreMirrorsOrigin) + "/api/v1";
}

} // namespace ccgsl
