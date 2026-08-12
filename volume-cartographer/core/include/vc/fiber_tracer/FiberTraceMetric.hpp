#pragma once

#include "vc/fiber_tracer/FiberTrace.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace vc::fiber_tracer {

struct FiberTraceMetricRequest {
    std::string fiberManifestLocation;
    // Exactly one of fiberLocation or fiberJsonPath must be set. The string
    // form accepts the same local/HTTPS/S3 location grammar as manifests;
    // fiberJsonPath remains the portable CLI/local-library entry point.
    std::string fiberLocation;
    std::filesystem::path fiberJsonPath;
    std::string normalManifestLocation;
    std::filesystem::path remoteCacheDir;
    std::optional<double> voxelSizeUm;
    double errorThresholdBaseVoxels = 20.0;
    size_t cacheBytes = 8ULL * 1024ULL * 1024ULL * 1024ULL;
    int inferenceScaledownPower = 2;
    FiberTraceConfig trace;
    std::optional<vc::core::util::OpenDataCoordinateIdentity> predictionCoordinate;
    std::optional<vc::core::util::OpenDataCoordinateIdentity> normalCoordinate;
    std::optional<vc::core::util::OpenDataCoordinateIdentity> sourceCoordinate;
    bool requireCoordinateIdentity = false;
    // Remote fiber JSON cannot rely on the legacy local-L0 convention because
    // its sample identity must be proved before it is compared to manifests.
    bool requireFiberCoordinateIdentity = false;
    // Project-aware callers set this when a source view is selected. Proven
    // manifest/fiber identities may not be paired with an untagged view and
    // silently bypass the common-base validation.
    bool requireSourceCoordinateIdentity = false;
};

struct FiberTraceMetricResult {
    FiberInput fiber;
    FiberPredictionTraceScales scales;
    FiberTraceWholeFiberResult metric;
    FiberTraceProfile profile;
    double wallSeconds = 0.0;
    double cpuSeconds = 0.0;
    bool synthesizedEndpointAnchors = false;
    std::optional<vc::core::util::OpenDataCoordinateIdentity> predictionCoordinate;
    std::optional<vc::core::util::OpenDataCoordinateIdentity> normalCoordinate;
};

using FiberTraceMetricPreparedCallback = std::function<void(
    const FiberInput& fiber,
    const FiberPredictionTraceScales& scales)>;
using FiberTraceMetricCancellationCallback = std::function<bool()>;

[[nodiscard]] FiberTraceMetricResult runFiberTraceMetric(
    const FiberTraceMetricRequest& request,
    const FiberTraceWholeFiberProgressCallback& progress = {},
    const FiberTraceMetricPreparedCallback& prepared = {},
    const FiberTraceMetricCancellationCallback& cancelled = {});

}  // namespace vc::fiber_tracer
