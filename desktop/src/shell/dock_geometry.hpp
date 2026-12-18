#pragma once

#include <algorithm>
#include <cmath>

namespace shell_internal {

constexpr double kDockHeight = 124.0;
constexpr double kDockBottomPad = 6.0;
constexpr double kDockPillHeight = 66.0;
constexpr int kDockExclusiveZone = 74;
constexpr int kDockAutohideTriggerHeight = 6;

struct DockInputRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    bool operator==(const DockInputRect &other) const {
        return x == other.x && y == other.y && width == other.width && height == other.height;
    }
    bool operator!=(const DockInputRect &other) const {
        return !(*this == other);
    }
};

inline DockInputRect compute_dock_input_rect(int surface_w,
                                             int surface_h,
                                             double pill_x,
                                             double pill_w,
                                             bool autohide_collapsed) {
    if (surface_w <= 0 || surface_h <= 0) {
        return {0, 0, 0, 0};
    }

    if (autohide_collapsed) {
        const int x = std::clamp(static_cast<int>(std::floor(pill_x)) - 6, 0, std::max(0, surface_w - 1));
        const int desired_w = std::clamp(
            static_cast<int>(std::ceil(pill_w)) + 12,
            std::min(120, surface_w),
            surface_w);
        const int rect_w = std::max(1, std::min(desired_w, surface_w - x));
        const int y = std::max(0, surface_h - kDockAutohideTriggerHeight);
        const int rect_h = std::max(1, surface_h - y);
        return {x, y, rect_w, rect_h};
    }

    const double pill_y = static_cast<double>(surface_h) - kDockBottomPad - kDockPillHeight;
    const int left = std::clamp(static_cast<int>(std::floor(pill_x)), 0, std::max(0, surface_w - 1));
    const int right = std::clamp(static_cast<int>(std::ceil(pill_x + pill_w)), left + 1, surface_w);
    const int top = std::clamp(static_cast<int>(std::floor(pill_y)), 0, std::max(0, surface_h - 1));
    const int rect_w = std::max(1, right - left);
    const int rect_h = std::max(1, surface_h - top);
    return {left, top, rect_w, rect_h};
}

}  // namespace shell_internal
