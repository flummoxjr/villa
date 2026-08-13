#include "vc/lasagna/PolylineResample.hpp"

#include <algorithm>
#include <cmath>

namespace vc::lasagna {
namespace {

constexpr double kEpsilon = 1.0e-12;

[[nodiscard]] double length(const cv::Vec3d& v)
{
    return std::sqrt(v.dot(v));
}

[[nodiscard]] cv::Vec3d lerp(const cv::Vec3d& a, const cv::Vec3d& b, double t)
{
    return a * (1.0 - t) + b * t;
}

} // namespace

double polylineLength(const std::vector<cv::Vec3d>& points)
{
    double total = 0.0;
    for (size_t i = 1; i < points.size(); ++i) {
        total += length(points[i] - points[i - 1]);
    }
    return total;
}

std::vector<double> cumulativePolylineArcLength(const std::vector<cv::Vec3d>& points)
{
    std::vector<double> cumulative(points.size(), 0.0);
    for (size_t i = 1; i < points.size(); ++i) {
        cumulative[i] = cumulative[i - 1] + length(points[i] - points[i - 1]);
    }
    return cumulative;
}

cv::Vec3d samplePolylineAtArcLength(const std::vector<cv::Vec3d>& points,
                                    const std::vector<double>& cumulative,
                                    double target)
{
    auto upper = std::lower_bound(cumulative.begin(), cumulative.end(), target);
    if (upper == cumulative.begin()) {
        return points.front();
    }
    if (upper == cumulative.end()) {
        return points.back();
    }
    const size_t index = static_cast<size_t>(std::distance(cumulative.begin(), upper));
    const double a = cumulative[index - 1];
    const double b = cumulative[index];
    const double t = std::abs(b - a) <= kEpsilon ? 0.0 : (target - a) / (b - a);
    return lerp(points[index - 1], points[index], t);
}

std::vector<cv::Vec3d> resamplePolylineByArcLength(const std::vector<cv::Vec3d>& points,
                                                   double segmentLength)
{
    if (points.size() < 2) {
        return points;
    }

    const double totalLength = polylineLength(points);
    const int segments = std::max(1, static_cast<int>(std::llround(totalLength / segmentLength)));
    std::vector<cv::Vec3d> resampled;
    resampled.reserve(static_cast<size_t>(segments + 1));
    if (totalLength <= kEpsilon) {
        for (int segment = 0; segment <= segments; ++segment) {
            const double t = static_cast<double>(segment) / static_cast<double>(segments);
            resampled.push_back(lerp(points.front(), points.back(), t));
        }
        return resampled;
    }

    const std::vector<double> cumulative = cumulativePolylineArcLength(points);
    for (int segment = 0; segment <= segments; ++segment) {
        const double target = totalLength * static_cast<double>(segment) /
                              static_cast<double>(segments);
        resampled.push_back(samplePolylineAtArcLength(points, cumulative, target));
    }
    resampled.front() = points.front();
    resampled.back() = points.back();
    return resampled;
}

} // namespace vc::lasagna
