#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace ccgsl {

struct CryofallRuntimeResult {
    bool ok = false;
    std::string error;
};

bool cryofallRuntimeReady(const std::string& serverRoot);
// Called on the reserved deployment worker, after Steam's writers exited and
// before deployment completion. No global installation, PATH or registry edits.
CryofallRuntimeResult prepareCryofallRuntime(
    const std::string& serverRoot, const std::function<bool()>& cancelled,
    const std::function<void(int64_t, int64_t)>& progress);

} // namespace ccgsl
