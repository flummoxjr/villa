#include "OpenDataLasagna.hpp"

#include "vc/core/types/VolumePkg.hpp"
#include "vc/core/util/RemoteUrl.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <utility>

namespace vc3d::opendata {
namespace {

std::string lowerCopy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string trimSlashes(std::string value)
{
    while (!value.empty() && value.back() == '/') value.pop_back();
    return value;
}

} // namespace

std::string lasagnaSourceManifestLocation(const vc::project::Entry& entry)
{
    constexpr std::string_view artifactPrefix = kOpenDataLasagnaArtifactTagPrefix;
    std::string artifactUrl;
    for (const auto& tag : entry.tags) {
        if (tag.rfind(artifactPrefix, 0) == 0) {
            artifactUrl = tag.substr(artifactPrefix.size());
            break;
        }
    }
    if (artifactUrl.empty())
        return entry.location;
    return joinOpenDataUrl(
        artifactUrl, std::filesystem::path(entry.location).filename().string());
}

bool lasagnaEntryMatchesManifestLocation(
    const vc::project::Entry& entry,
    const std::string& requestedLocation,
    const std::filesystem::path& projectDirectory)
{
    if (!vc::project::isLocationRemote(requestedLocation) &&
        !vc::project::isLocationRemote(entry.location)) {
        const auto stored = vc::project::resolveLocalPath(
            entry.location, projectDirectory).lexically_normal();
        const auto requested = vc::project::resolveLocalPath(
            requestedLocation, projectDirectory).lexically_normal();
        if (stored == requested)
            return true;
    }

    const auto source = lasagnaSourceManifestLocation(entry);
    const bool sourceRemote = vc::project::isLocationRemote(source);
    const bool requestedRemote = vc::project::isLocationRemote(requestedLocation);
    if (sourceRemote != requestedRemote)
        return false;
    if (sourceRemote) {
        return vc::canonicalRemoteObjectLocation(source) ==
               vc::canonicalRemoteObjectLocation(requestedLocation);
    }
    return vc::project::resolveLocalPath(source, projectDirectory).lexically_normal() ==
           vc::project::resolveLocalPath(
               requestedLocation, projectDirectory).lexically_normal();
}

std::vector<OpenDataLasagnaInfo> lasagnaArtifacts(
    const std::string& sampleId,
    const OpenDataVolume& volume)
{
    std::vector<OpenDataLasagnaInfo> result;
    const auto* source = preferredVolumeArtifact(volume);
    const std::string sourceLocation = trimSlashes(source
        ? (source->resolvedUrl.empty() ? source->sourcePath : source->resolvedUrl)
        : std::string{});
    for (std::size_t artifactIndex = 0;
         artifactIndex < volume.artifacts.size(); ++artifactIndex) {
        const auto& artifact = volume.artifacts[artifactIndex];
        if (lowerCopy(artifact.type) != kLasagnaArtifactType) continue;
        const auto url = trimSlashes(
            artifact.resolvedUrl.empty() ? artifact.sourcePath : artifact.resolvedUrl);
        if (url.empty()) continue;
        OpenDataLasagnaInfo info;
        info.sampleId = sampleId;
        info.volumeId = volume.id;
        info.artifactIndex = artifactIndex;
        info.artifactUrl = url;
        info.sourceVolumeLocation = sourceLocation;
        info.modelId = artifact.modelId.value_or(std::string{});
        info.originalVoxelSizeUm = volume.pixelSizeUm;
        info.fiberInference = lowerCopy(url).find(
            "/representations/predictions/fibers/") != std::string::npos;
        if (!artifact.levelParameterPresent || !artifact.sourceCoordinateLevel)
            continue;
        info.sourceCoordinateLevel = *artifact.sourceCoordinateLevel;
        info.levelWasExplicit = true;
        info.lasagnaVersionPresent = artifact.lasagnaVersionPresent;
        info.lasagnaVersion = artifact.lasagnaVersion;
        info.sourceToBasePresent = artifact.sourceToBasePresent;
        info.sourceToBase = artifact.sourceToBase;
        info.baseShapeZYX = volume.shapeZYX;
        const auto duplicate = std::find_if(result.begin(), result.end(), [&](const auto& item) {
            return item.artifactUrl == info.artifactUrl &&
                   item.modelId == info.modelId &&
                   item.sourceCoordinateLevel == info.sourceCoordinateLevel;
        });
        if (duplicate == result.end()) result.push_back(std::move(info));
    }
    return result;
}

std::vector<OpenDataLasagnaManifestMatch> findOpenDataLasagnaManifestMatches(
    const OpenDataManifest& manifest,
    const std::string& location)
{
    const std::string requested = vc::canonicalRemoteObjectLocation(location);
    const auto slash = requested.find_last_of('/');
    if (slash == std::string::npos || !requested.ends_with(".lasagna.json"))
        return {};
    const std::string filename = requested.substr(slash + 1);
    std::vector<OpenDataLasagnaManifestMatch> matches;
    for (const auto& sample : manifest.samples) {
        for (const auto& volume : sample.volumes) {
            for (const auto& info : lasagnaArtifacts(sample.id, volume)) {
                const std::string artifact =
                    vc::canonicalRemoteObjectLocation(info.artifactUrl);
                if (!requested.starts_with(artifact + "/"))
                    continue;
                const auto* source = preferredVolumeArtifact(volume);
                if (!source)
                    continue;
                const std::string sourceLocation = source->resolvedUrl.empty()
                    ? source->sourcePath : source->resolvedUrl;
                if (sourceLocation.empty())
                    continue;
                std::string canonicalLocation =
                    joinOpenDataUrl(info.artifactUrl, filename);
                const auto fragment = location.find('#');
                const auto query = location.find('?');
                if (query != std::string::npos &&
                    (fragment == std::string::npos || query < fragment)) {
                    canonicalLocation += location.substr(
                        query,
                        fragment == std::string::npos
                            ? std::string::npos
                            : fragment - query);
                }
                matches.push_back({
                    info,
                    std::move(canonicalLocation),
                    sourceLocation,
                    volume.suffix,
                    volume.pixelSizeUm,
                });
            }
        }
    }
    return matches;
}

std::optional<OpenDataLasagnaManifestMatch> matchOpenDataLasagnaManifest(
    const OpenDataManifest& manifest,
    const std::string& location)
{
    auto matches = findOpenDataLasagnaManifestMatches(manifest, location);
    return matches.size() == 1
        ? std::optional<OpenDataLasagnaManifestMatch>(std::move(matches.front()))
        : std::nullopt;
}

std::optional<vc::core::util::OpenDataCoordinateIdentity>
coordinateIdentityForOpenDataLasagnaManifestMatch(
    const OpenDataLasagnaManifestMatch& match)
{
    if (!match.originalVoxelSizeUm ||
        !std::isfinite(*match.originalVoxelSizeUm) ||
        !(*match.originalVoxelSizeUm > 0.0)) {
        return std::nullopt;
    }
    const auto source = vc::parseRemoteVolumeSpec(match.sourceVolumeLocation);
    if (source.sourceUrl.empty())
        return std::nullopt;
    const int level = match.info.sourceCoordinateLevel;
    if (level < 0 || level > 30)
        return std::nullopt;
    return vc::core::util::validateOpenDataCoordinateIdentity({
        match.info.sampleId + "/" + match.info.volumeId + "@L" +
            std::to_string(level),
        source.sourceUrl,
        level,
        std::uint64_t{1} << level,
        *match.originalVoxelSizeUm,
        match.info.sampleId,
        match.info.volumeId,
    });
}

void validateOpenDataLasagnaMetricCoordinateSelection(
    const std::optional<vc::core::util::OpenDataCoordinateIdentity>& prediction,
    const std::optional<vc::core::util::OpenDataCoordinateIdentity>& normal,
    const std::optional<vc::core::util::OpenDataCoordinateIdentity>& source,
    bool hasSelectedSourceView)
{
    if (hasSelectedSourceView && (prediction || normal) && !source) {
        throw std::runtime_error(
            "selected source volume has incomplete Open Data coordinate provenance");
    }
    const auto requireSameBase = [](
        const auto& left,
        const auto& right,
        const char* leftName,
        const char* rightName) {
        if (!left || !right ||
            vc::core::util::openDataCoordinatesShareBase(*left, *right)) {
            return;
        }
        throw std::runtime_error(
            std::string(leftName) + " coordinate identity " +
            left->coordinateSpace + " does not match " + rightName +
            " coordinate identity " + right->coordinateSpace);
    };
    requireSameBase(prediction, normal, "fiber prediction", "normal");
    requireSameBase(prediction, source, "fiber prediction", "source volume");
    requireSameBase(normal, source, "normal", "source volume");
}

} // namespace vc3d::opendata
