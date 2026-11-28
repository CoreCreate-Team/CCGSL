#pragma once

#include <cstdint>
#include <vector>

namespace ccgsl {

// Decode untrusted still WebP icons without requiring a system WIC extension.
// Output is a bounded RGBA PNG suitable for the existing guarded XAML queue.
bool iconWebpToPng(const std::vector<uint8_t>& source,
                   std::vector<uint8_t>& png) noexcept;

} // namespace ccgsl
