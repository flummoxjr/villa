#pragma once

#include "vc/core/util/RemoteUrl.hpp"

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <optional>

namespace vc::core::util {

struct OpenDataCoordinateIdentity {
    std::string coordinateSpace;
    std::string sourcePath;
    int sourceCoordinateLevel = 0;
    std::uint64_t sourceCoordinateScaleFactor = 1;
    double sourceOriginalResolution = 0.0;
    std::string sampleId;
    std::string volumeId;
};

inline std::pair<std::string, std::string> openDataBaseIds(
    const std::string& coordinateSpace, int expectedLevel)
{
    const std::string suffix = "@L" + std::to_string(expectedLevel);
    if (!coordinateSpace.ends_with(suffix))
        throw std::invalid_argument("coordinate space level suffix is inconsistent");
    const auto base = coordinateSpace.substr(0, coordinateSpace.size() - suffix.size());
    const auto slash = base.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 == base.size() ||
        base.find('/', slash + 1) != std::string::npos) {
        throw std::invalid_argument("coordinate space must be sampleId/volumeId@Llevel");
    }
    return {base.substr(0, slash), base.substr(slash + 1)};
}

inline OpenDataCoordinateIdentity validateOpenDataCoordinateIdentity(
    OpenDataCoordinateIdentity identity)
{
    if (identity.sourceCoordinateLevel < 0 || identity.sourceCoordinateLevel > 30)
        throw std::invalid_argument("coordinate level is outside the supported range");
    const std::uint64_t expected = std::uint64_t{1} << identity.sourceCoordinateLevel;
    if (identity.sourceCoordinateScaleFactor != expected)
        throw std::invalid_argument("coordinate scale factor must equal 2^level");
    auto [sample, volume] = openDataBaseIds(
        identity.coordinateSpace, identity.sourceCoordinateLevel);
    if (!identity.sampleId.empty() && identity.sampleId != sample)
        throw std::invalid_argument("coordinate sample id is inconsistent");
    if (!identity.volumeId.empty() && identity.volumeId != volume)
        throw std::invalid_argument("coordinate volume id is inconsistent");
    if (!std::isfinite(identity.sourceOriginalResolution) ||
        identity.sourceOriginalResolution < 0.0) {
        throw std::invalid_argument("coordinate original resolution is invalid");
    }
    identity.sampleId = std::move(sample);
    identity.volumeId = std::move(volume);
    return identity;
}

inline bool openDataCoordinatesShareBase(
    const OpenDataCoordinateIdentity& left,
    const OpenDataCoordinateIdentity& right)
{
    const auto validLeft = validateOpenDataCoordinateIdentity(left);
    const auto validRight = validateOpenDataCoordinateIdentity(right);
    if (validLeft.sampleId != validRight.sampleId ||
        validLeft.volumeId != validRight.volumeId) {
        return false;
    }
    if (validLeft.sourcePath.empty() || validRight.sourcePath.empty())
        return true;
    auto canonicalSource = [](const std::string& location) {
        auto canonical = vc::canonicalRemoteObjectLocation(location);
        const auto query = canonical.find('?');
        auto end = query == std::string::npos ? canonical.size() : query;
        while (end > 0 && canonical[end - 1] == '/') {
            canonical.erase(end - 1, 1);
            --end;
        }
        return canonical;
    };
    return canonicalSource(validLeft.sourcePath) ==
        canonicalSource(validRight.sourcePath);
}

// A published artifact may describe its arrays relative to its own source
// view (source_to_base=1) while the catalog places that view at L1 or L2 of
// the canonical volume. These are compatible transforms, not contradictory
// identities: both are exact dyadic mappings to the same L0 base. Requiring
// source_to_base == 2^catalog-level incorrectly rejects the published PHerc
// Fiber3D L1 / Lasagna L2 pairing.
inline bool openDataManifestTransformIsCompatible(
    const OpenDataCoordinateIdentity& coordinate,
    double sourceToBase)
{
    (void)validateOpenDataCoordinateIdentity(coordinate);
    if (!(sourceToBase > 0.0) || !std::isfinite(sourceToBase))
        return false;
    const double exponent = std::log2(sourceToBase);
    const int rounded = static_cast<int>(std::llround(exponent));
    if (rounded < -30 || rounded > 30)
        return false;
    return std::abs(sourceToBase - std::ldexp(1.0, rounded)) <= 1.0e-9;
}

inline std::optional<OpenDataCoordinateIdentity>
openDataCoordinateFromPublishedArtifact(const std::string& location,
                                        double sourceToBase)
{
    if (!vc::isPublicOpenDataLocation(location) ||
        !(sourceToBase > 0.0) || !std::isfinite(sourceToBase)) {
        return std::nullopt;
    }
    const double rawLevel = std::log2(sourceToBase);
    const int level = static_cast<int>(std::llround(rawLevel));
    if (level < 0 || level > 30 ||
        std::abs(sourceToBase - std::ldexp(1.0, level)) > 1.0e-9) {
        return std::nullopt;
    }
    const std::string canonical = vc::canonicalRemoteObjectLocation(location);
    const auto scheme = canonical.find("://");
    const auto keyStart = canonical.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    if (keyStart == std::string::npos)
        return std::nullopt;
    const std::string key = canonical.substr(keyStart + 1);
    const auto sampleEnd = key.find('/');
    constexpr std::string_view marker = "/representations/predictions/";
    const auto representation = key.find(marker);
    if (sampleEnd == std::string::npos || representation == std::string::npos)
        return std::nullopt;
    const std::string sample = key.substr(0, sampleEnd);
    const auto familyEnd = key.find('/', representation + marker.size());
    if (familyEnd == std::string::npos)
        return std::nullopt;
    const auto artifactEnd = key.find('/', familyEnd + 1);
    const std::string artifactDir = key.substr(
        familyEnd + 1, artifactEnd - (familyEnd + 1));
    const auto dash = artifactDir.find('-');
    const std::string volume = artifactDir.substr(0, dash);
    if (sample.empty() || volume.empty())
        return std::nullopt;
    return validateOpenDataCoordinateIdentity({
        sample + "/" + volume + "@L" + std::to_string(level),
        {}, level, std::uint64_t{1} << level, 0.0, sample, volume,
    });
}

} // namespace vc::core::util
