#pragma once

#include <optional>
#include <vector>

namespace dg::magnify {

inline constexpr double BASE_SIZE = 48.0;
inline constexpr double MIN_ICON_SIZE = 32.0;
inline constexpr double MAX_SCALE = 1.75;
inline constexpr double GAP = 6.0;
inline constexpr double PADDING = 12.0;
inline constexpr double DIVIDER_EXTRA = 15.0;
inline constexpr double DOCK_BORDER_TOTAL = 2.0;
inline constexpr double DOCK_MAX_SPAN_RATIO = 0.68;
inline constexpr double DEFAULT_RADIUS = 120.0;

struct FittedMetrics {
    double baseSize = BASE_SIZE;
    double maxScale = MAX_SCALE;
};

std::vector<double> CentersFromSizes(
    const std::vector<double>& sizes,
    double centerCoord,
    const std::vector<int>& dividerBeforeIndices = {});

double DockOuterSpan(
    const std::vector<double>& sizes,
    const std::vector<int>& dividerBeforeIndices = {});

std::vector<double> LayoutSizes(
    int n,
    std::optional<double> mouseCoord,
    double centerCoord,
    const std::vector<int>& dividerBeforeIndices = {},
    double baseSize = BASE_SIZE,
    double maxScale = MAX_SCALE,
    double maxOuterSpan = 0.0);

FittedMetrics FitDockMetrics(
    int totalSlots,
    double preferredSize,
    double preferredScale,
    double maxOuterSpan,
    const std::vector<int>& dividerBeforeIndices = {},
    double hoverMaxOuterSpan = 0.0);

int NearestIndex(
    const std::vector<double>& sizes,
    double mouseCoord,
    double centerCoord,
    const std::vector<int>& dividerBeforeIndices = {});

} // namespace dg::magnify
