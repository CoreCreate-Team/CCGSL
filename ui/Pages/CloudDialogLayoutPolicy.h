#pragma once

#include <algorithm>
#include <cmath>

namespace ccgsl::ui {

struct CloudDialogWidth {
    double card = 0;
    double content = 0;
};

// Every cloud step uses the same card width. Only the host window can narrow
// it; filenames, messages and expanded sections never choose a new width.
inline CloudDialogWidth cloudDialogWidthForRoot(double rootWidth)
{
    if (!std::isfinite(rootWidth) || rootWidth <= 0) return {};
    constexpr double preferred = 548;
    constexpr double outerMargin = 24;
    // Default ContentDialog has 24-DIP content padding and a 1-DIP border.
    constexpr double contentInset = 50;
    const double margin = std::min(outerMargin, rootWidth / 4);
    const double available = rootWidth - margin * 2;
    const double card = std::min(preferred, available);
    return {card, std::max(0.0, card - contentInset)};
}

} // namespace ccgsl::ui
