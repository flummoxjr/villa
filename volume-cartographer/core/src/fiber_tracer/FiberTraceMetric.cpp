#include "vc/fiber_tracer/FiberTraceMetric.hpp"

#include "vc/core/util/RemoteFileCache.hpp"
#include "vc/lasagna/Dataset.hpp"
#include "vc/lasagna/LasagnaNormalSampler.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <optional>
#include <stdexcept>
#include <utility>

namespace vc::fiber_tracer {
namespace {

void requireNotCancelled(const FiberTraceMetricCancellationCallback& cancelled)
{
    if (cancelled && cancelled())
        throw std::runtime_error("Fiber trace metric cancelled");
}

void requireSameBase(
    const std::optional<vc::core::util::OpenDataCoordinateIdentity>& left,
    const std::optional<vc::core::util::OpenDataCoordinateIdentity>& right,
    const char* leftName,
    const char* rightName)
{
    if (!left || !right)
        return;
    if (!vc::core::util::openDataCoordinatesShareBase(*left, *right)) {
        throw std::runtime_error(
            std::string(leftName) + " coordinate identity " + left->coordinateSpace +
            " does not share a canonical L0 source with " + rightName +
            " coordinate identity " + right->coordinateSpace);
    }
}

void validateManifestScale(
    const vc::lasagna::LasagnaDatasetManifest& manifest,
    const std::optional<vc::core::util::OpenDataCoordinateIdentity>& coordinate,
    const char* name)
{
    if (!coordinate)
        return;
    if (!vc::core::util::openDataManifestTransformIsCompatible(
            *coordinate, manifest.sourceToBase)) {
        throw std::runtime_error(
            std::string(name) +
            " manifest source_to_base is not a verified dyadic transform "
            "to its Open Data coordinate base");
    }
}

std::optional<vc::core::util::OpenDataCoordinateIdentity> resolveCoordinate(
    const std::optional<vc::core::util::OpenDataCoordinateIdentity>& supplied,
    const std::optional<vc::core::util::OpenDataCoordinateIdentity>& embedded,
    const char* name)
{
    auto validatedSupplied = supplied;
    auto validatedEmbedded = embedded;
    if (validatedSupplied) {
        validatedSupplied =
            vc::core::util::validateOpenDataCoordinateIdentity(
                *validatedSupplied);
        if (validatedSupplied->sourcePath.empty() ||
            !(validatedSupplied->sourceOriginalResolution > 0.0)) {
            throw std::runtime_error(
                std::string(name) +
                " supplied coordinate provenance is incomplete");
        }
    }
    if (validatedEmbedded) {
        validatedEmbedded =
            vc::core::util::validateOpenDataCoordinateIdentity(
                *validatedEmbedded);
        if (validatedEmbedded->sourcePath.empty() ||
            !(validatedEmbedded->sourceOriginalResolution > 0.0)) {
            throw std::runtime_error(
                std::string(name) +
                " embedded manifest coordinate provenance is incomplete");
        }
    }
    if (validatedSupplied && validatedEmbedded) {
        const double resolutionTolerance = 1.0e-9 * std::max({
            1.0,
            std::abs(validatedSupplied->sourceOriginalResolution),
            std::abs(validatedEmbedded->sourceOriginalResolution),
        });
        const bool sameIdentity =
            validatedSupplied->coordinateSpace ==
                validatedEmbedded->coordinateSpace &&
            vc::core::util::openDataCoordinatesShareBase(
                *validatedSupplied, *validatedEmbedded) &&
            std::abs(validatedSupplied->sourceOriginalResolution -
                     validatedEmbedded->sourceOriginalResolution) <=
                resolutionTolerance;
        if (!sameIdentity) {
            throw std::runtime_error(
                std::string(name) +
                " supplied coordinate provenance conflicts with the "
                "embedded manifest provenance");
        }
    }
    return validatedSupplied ? validatedSupplied : validatedEmbedded;
}

std::filesystem::path materializeFiberJson(
    const FiberTraceMetricRequest& request)
{
    const bool hasLocation = !request.fiberLocation.empty();
    const bool hasPath = !request.fiberJsonPath.empty();
    if (hasLocation == hasPath) {
        throw std::invalid_argument(
            "exactly one of fiberLocation or fiberJsonPath is required");
    }
    if (!hasLocation)
        return request.fiberJsonPath;
    if (!vc::lasagna::isRemoteLasagnaLocation(request.fiberLocation))
        return std::filesystem::path(request.fiberLocation);
    if (request.remoteCacheDir.empty()) {
        throw std::invalid_argument(
            "remote fiber JSON requires a remote cache directory");
    }

    const auto root = std::filesystem::absolute(request.remoteCacheDir)
                          .lexically_normal();
    vc::core::util::RemoteFileCacheOptions options;
    options.cacheRoot = root;
    options.destination = vc::core::util::remoteFileCachePath(
        request.fiberLocation);
    return vc::core::util::cacheRemoteFile(
        request.fiberLocation, options).path;
}

}  // namespace

FiberTraceMetricResult runFiberTraceMetric(
    const FiberTraceMetricRequest& request,
    const FiberTraceWholeFiberProgressCallback& progress,
    const FiberTraceMetricPreparedCallback& prepared,
    const FiberTraceMetricCancellationCallback& cancelled)
{
    if (request.fiberManifestLocation.empty())
        throw std::invalid_argument("fiber prediction manifest is required");
    if (request.normalManifestLocation.empty())
        throw std::invalid_argument("normal manifest is required");
    requireNotCancelled(cancelled);
    const auto fiberJsonPath = materializeFiberJson(request);

    vc::lasagna::LasagnaDatasetOpenOptions datasetOptions;
    datasetOptions.remoteCacheRoot = request.remoteCacheDir;
    requireNotCancelled(cancelled);
    const auto openedDataset = vc::lasagna::LasagnaDataset::openLocation(
        request.fiberManifestLocation, datasetOptions);
    const auto predictionCoordinate = resolveCoordinate(
        request.predictionCoordinate,
        openedDataset.manifest().coordinateIdentity,
        "fiber prediction");
    validateManifestScale(openedDataset.manifest(), predictionCoordinate,
                          "fiber prediction");
    auto predictionManifest = openedDataset.manifest();
    predictionManifest.sourceToBase =
        vc::core::util::openDataSourceToCanonicalBase(
            predictionManifest.sourceToBase, predictionCoordinate);
    const auto scales = resolveFiberPredictionTraceScales(
        predictionManifest, request.inferenceScaledownPower);

    vc::lasagna::LasagnaDatasetOpenOptions normalOptions;
    normalOptions.workingToBaseScale = scales.traceToBaseScale;
    normalOptions.remoteCacheRoot = request.remoteCacheDir;
    requireNotCancelled(cancelled);
    const auto normalDataset = vc::lasagna::LasagnaDataset::openLocation(
        request.normalManifestLocation, normalOptions);
    const auto normalCoordinate = resolveCoordinate(
        request.normalCoordinate,
        normalDataset.manifest().coordinateIdentity,
        "normal");
    validateManifestScale(normalDataset.manifest(), normalCoordinate, "normal");
    auto normalManifest = normalDataset.manifest();
    normalManifest.sourceToBase =
        vc::core::util::openDataSourceToCanonicalBase(
            normalManifest.sourceToBase, normalCoordinate);

    FiberTraceMetricResult output;
    requireNotCancelled(cancelled);
    output.fiber = loadFiberJson(fiberJsonPath);
    output.synthesizedEndpointAnchors = prepareFiberForWholeFiberMetric(output.fiber);
    output.scales = scales;
    output.predictionCoordinate = predictionCoordinate;
    output.normalCoordinate = normalCoordinate;
    // Preserve untagged legacy local pairs, but once either already-opened
    // manifest (or the caller) supplies provenance both identities are
    // required. This avoids duplicate I/O and a tagged/untagged bypass.
    const bool requireManifestCoordinateIdentity =
        request.requireCoordinateIdentity || request.sourceCoordinate ||
        request.predictionCoordinate || request.normalCoordinate ||
        output.fiber.coordinateIdentity ||
        openedDataset.manifest().coordinateIdentity ||
        normalDataset.manifest().coordinateIdentity;
    if (requireManifestCoordinateIdentity &&
        (!predictionCoordinate || !normalCoordinate)) {
        throw std::runtime_error(
            "metric manifests require unambiguous Open Data coordinate provenance");
    }
    if (request.requireFiberCoordinateIdentity &&
        !output.fiber.coordinateIdentity) {
        throw std::runtime_error(
            "remote fiber JSON requires unambiguous Open Data coordinate provenance");
    }
    if (request.requireSourceCoordinateIdentity &&
        (predictionCoordinate || normalCoordinate ||
         output.fiber.coordinateIdentity) &&
        !request.sourceCoordinate) {
        throw std::runtime_error(
            "selected source volume requires unambiguous Open Data coordinate provenance");
    }
    requireSameBase(predictionCoordinate, normalCoordinate,
                    "fiber prediction", "normal");
    requireSameBase(predictionCoordinate, output.fiber.coordinateIdentity,
                    "fiber prediction", "fiber");
    requireSameBase(normalCoordinate, output.fiber.coordinateIdentity,
                    "normal", "fiber");
    requireSameBase(predictionCoordinate, request.sourceCoordinate,
                    "fiber prediction", "source volume");
    requireSameBase(normalCoordinate, request.sourceCoordinate,
                    "normal", "source volume");
    requireSameBase(output.fiber.coordinateIdentity, request.sourceCoordinate,
                    "fiber", "source volume");

    // Construct channel samplers only after every available identity has been
    // validated. Remote manifests are small metadata objects; Zarr metadata
    // and chunks remain untouched when provenance is missing or conflicting.
    predictionManifest.workingToBaseScale = scales.traceToBaseScale;
    const vc::lasagna::LasagnaDataset predictionDataset(
        std::move(predictionManifest));
    const FiberPredictionField predictions(predictionDataset, request.cacheBytes);
    normalManifest.workingToBaseScale = scales.traceToBaseScale;
    const vc::lasagna::LasagnaDataset canonicalNormalDataset(
        std::move(normalManifest));
    const vc::lasagna::LasagnaNormalSampler normalSampler(
        canonicalNormalDataset,
        vc::lasagna::LasagnaNormalSamplerOptions{request.cacheBytes});
    if (prepared)
        prepared(output.fiber, output.scales);

    FiberTraceWholeFiberMetricRequest metricRequest;
    metricRequest.fiber = output.fiber;
    metricRequest.workingToBaseScale = scales.traceToBaseScale;
    metricRequest.errorThresholdBaseVoxels = request.errorThresholdBaseVoxels;
    metricRequest.voxelSizeUm = request.voxelSizeUm;
    metricRequest.config = request.trace;
    metricRequest.config.profile = &output.profile;

    using Clock = std::chrono::steady_clock;
    const auto wallStart = Clock::now();
    const std::clock_t cpuStart = std::clock();
    const auto cancellableProgress = [&progress, &cancelled](
        const FiberTraceWholeFiberProgress& event) {
        requireNotCancelled(cancelled);
        if (progress)
            progress(event);
    };
    output.metric = traceWholeFiberMetric(
        predictions,
        metricRequest,
        &normalSampler,
        cancellableProgress);
    output.wallSeconds =
        std::chrono::duration<double>(Clock::now() - wallStart).count();
    output.cpuSeconds = static_cast<double>(std::clock() - cpuStart) /
        static_cast<double>(CLOCKS_PER_SEC);
    return output;
}

}  // namespace vc::fiber_tracer
