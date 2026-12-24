#include "ui/dock_magnify.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <unordered_set>

namespace dg::magnify {

namespace {

constexpr double kPi = 3.14159265358979323846;

std::unordered_set<int> NormalizeDividers(const std::vector<int>& raw, int length) {
    std::unordered_set<int> out;
    for (int idx : raw) {
        if (idx > 0 && idx < length) {
            out.insert(idx);
        }
    }
    return out;
}

double Influence(double dist, double radius = DEFAULT_RADIUS) {
    if (dist >= radius) return 0.0;
    return (std::cos((dist / radius) * kPi) + 1.0) * 0.5;
}

} // namespace

std::vector<double> CentersFromSizes(
    const std::vector<double>& sizes,
    double centerCoord,
    const std::vector<int>& dividerBeforeIndices) {
    if (sizes.empty()) return {};
    const auto dividers = NormalizeDividers(dividerBeforeIndices, static_cast<int>(sizes.size()));
    const double sum = std::accumulate(sizes.begin(), sizes.end(), 0.0);
    const double total = sum + GAP * static_cast<double>(sizes.size() - 1)
                       + static_cast<double>(dividers.size()) * DIVIDER_EXTRA;

    double pos = centerCoord - total * 0.5;
    std::vector<double> centers(sizes.size());
    for (size_t i = 0; i < sizes.size(); ++i) {
        if (dividers.find(static_cast<int>(i)) != dividers.end()) {
            pos += DIVIDER_EXTRA;
        }
        centers[i] = pos + sizes[i] * 0.5;
        pos += sizes[i] + GAP;
    }
    return centers;
}

double DockOuterSpan(
    const std::vector<double>& sizes,
    const std::vector<int>& dividerBeforeIndices) {
    if (sizes.empty()) return 0.0;
    const auto dividers = NormalizeDividers(dividerBeforeIndices, static_cast<int>(sizes.size()));
    const double sum = std::accumulate(sizes.begin(), sizes.end(), 0.0);
    return sum + GAP * static_cast<double>(sizes.size() - 1)
         + static_cast<double>(dividers.size()) * DIVIDER_EXTRA
         + PADDING * 2.0 + DOCK_BORDER_TOTAL;
}

std::vector<double> LayoutSizes(
    int n,
    std::optional<double> mouseCoord,
    double centerCoord,
    const std::vector<int>& dividerBeforeIndices,
    double baseSize,
    double maxScale,
    double maxOuterSpan) {
    if (n <= 0) return {};
    std::vector<double> base(static_cast<size_t>(n), baseSize);
    std::vector<double> sizes = base;

    if (mouseCoord.has_value() && maxScale > 1.001) {
        const double radius = (std::max)(96.0, baseSize * 2.5);
        for (int k = 0; k < 4; ++k) {
            const auto centers = CentersFromSizes(sizes, centerCoord, dividerBeforeIndices);
            for (int i = 0; i < n; ++i) {
                const double w = Influence(std::abs(*mouseCoord - centers[static_cast<size_t>(i)]), radius);
                sizes[static_cast<size_t>(i)] = baseSize * (1.0 + (maxScale - 1.0) * w);
            }
        }
    }

    if (maxOuterSpan > 0.0) {
        const double actual = DockOuterSpan(sizes, dividerBeforeIndices);
        if (actual > maxOuterSpan) {
            const double staticSpan = DockOuterSpan(base, dividerBeforeIndices);
            if (staticSpan < maxOuterSpan && actual > staticSpan) {
                const double ratio = (maxOuterSpan - staticSpan) / (actual - staticSpan);
                for (double& s : sizes) {
                    s = baseSize + (s - baseSize) * ratio;
                }
            } else {
                const std::vector<double> zeros(static_cast<size_t>(n), 0.0);
                const double fixedChrome = DockOuterSpan(zeros, dividerBeforeIndices);
                const double targetSum = (std::max)(0.0, maxOuterSpan - fixedChrome);
                const double curSum = std::accumulate(sizes.begin(), sizes.end(), 0.0);
                if (curSum > 0.0) {
                    const double factor = targetSum / curSum;
                    for (double& s : sizes) {
                        s *= factor;
                    }
                }
            }
        }
    }

    return sizes;
}

FittedMetrics FitDockMetrics(
    int totalSlots,
    double preferredSize,
    double preferredScale,
    double maxOuterSpan,
    const std::vector<int>& dividerBeforeIndices) {
    if (totalSlots <= 0 || maxOuterSpan <= 0.0) {
        return {preferredSize, preferredScale};
    }

    auto peakSpan = [&](double b, double s) {
        return DockOuterSpan(
            LayoutSizes(totalSlots, 0.0, 0.0, dividerBeforeIndices, b, s, 0.0),
            dividerBeforeIndices);
    };

    if (peakSpan(preferredSize, preferredScale) <= maxOuterSpan) {
        return {preferredSize, preferredScale};
    }

    const std::vector<double> zeros(static_cast<size_t>(totalSlots), 0.0);
    const double fixedChrome = DockOuterSpan(zeros, dividerBeforeIndices);
    const double maxStaticBase = (std::max)(16.0, (maxOuterSpan - fixedChrome) / static_cast<double>(totalSlots));
    if (maxStaticBase < MIN_ICON_SIZE) {
        return {std::floor(maxStaticBase * 10.0) / 10.0, 1.0};
    }

    if (peakSpan(MIN_ICON_SIZE, preferredScale) <= maxOuterSpan) {
        double lo = MIN_ICON_SIZE;
        double hi = (std::min)(preferredSize, maxStaticBase);
        for (int i = 0; i < 14; ++i) {
            const double mid = (lo + hi) * 0.5;
            if (peakSpan(mid, preferredScale) <= maxOuterSpan) lo = mid;
            else hi = mid;
        }
        return {std::floor(lo * 10.0) / 10.0, preferredScale};
    }

    double lo = 1.0;
    double hi = (std::max)(1.0, preferredScale);
    for (int i = 0; i < 14; ++i) {
        const double mid = (lo + hi) * 0.5;
        if (peakSpan(MIN_ICON_SIZE, mid) <= maxOuterSpan) lo = mid;
        else hi = mid;
    }
    return {MIN_ICON_SIZE, std::floor(lo * 100.0) / 100.0};
}

int NearestIndex(
    const std::vector<double>& sizes,
    double mouseCoord,
    double centerCoord,
    const std::vector<int>& dividerBeforeIndices) {
    const auto centers = CentersFromSizes(sizes, centerCoord, dividerBeforeIndices);
    int best = -1;
    double bestDist = 1e18;
    for (size_t i = 0; i < centers.size(); ++i) {
        const double d = std::abs(mouseCoord - centers[i]);
        if (d < bestDist && d <= sizes[i] * 0.5 + GAP * 0.5) {
            bestDist = d;
            best = static_cast<int>(i);
        }
    }
    return best;
}

} // namespace dg::magnify
