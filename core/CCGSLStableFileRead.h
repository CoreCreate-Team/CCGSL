#pragma once

#include <string>
#include <utility>

namespace ccgsl::filedetail {

// The I/O stays at the call site. Sharing this consistency decision permits a
// controlled between-read overwrite in tests without an environment hook or a
// file lock in production. A known-inconsistent snapshot is never success.
template <typename Read, typename Exists, typename Pause>
bool readStableSnapshots(std::string& out, int tries, int delayMs, int* attempts,
                         Read read, Exists exists, Pause pause)
{
    out.clear();
    if (attempts) *attempts = 0;
    if (tries < 1) tries = 1;
    for (int attempt = 0; attempt < tries; ++attempt) {
        if (attempts) *attempts = attempt + 1;
        std::string first;
        if (!read(first) || first.empty()) {
            if (!exists()) return false;
        } else {
            std::string second;
            if (read(second) && second == first) {
                out = std::move(second);
                return true;
            }
        }
        if (attempt + 1 < tries && delayMs > 0) pause(delayMs);
    }
    return false;
}

} // namespace ccgsl::filedetail
