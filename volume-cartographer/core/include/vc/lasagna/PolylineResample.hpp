#pragma once

#include <opencv2/core.hpp>

#include <vector>

namespace vc::lasagna {

[[nodiscard]] double polylineLength(const std::vector<cv::Vec3d>& points);

[[nodiscard]] std::vector<double> cumulativePolylineArcLength(
    const std::vector<cv::Vec3d>& points);

// `cumulative` must be cumulativePolylineArcLength(points). Clamps `target` to
// the polyline by returning the nearest endpoint when it falls outside.
[[nodiscard]] cv::Vec3d samplePolylineAtArcLength(const std::vector<cv::Vec3d>& points,
                                                  const std::vector<double>& cumulative,
                                                  double target);

// Uniform arc-length resampling into max(1, llround(length / segmentLength))
// segments, so the effective pitch is length/segments rather than
// segmentLength. Endpoints are pinned to the input endpoints exactly.
[[nodiscard]] std::vector<cv::Vec3d> resamplePolylineByArcLength(
    const std::vector<cv::Vec3d>& points,
    double segmentLength);

} // namespace vc::lasagna
