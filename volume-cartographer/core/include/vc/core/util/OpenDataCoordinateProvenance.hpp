#pragma once

#include "vc/core/util/OpenDataCoordinateIdentity.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace vc::core::util {

// Open Data coordinate provenance is intentionally shared by fiber JSON and
// Lasagna manifests. A partial tag set is never useful: accepting one would
// turn a missing identity into an apparently authoritative one.
inline std::optional<OpenDataCoordinateIdentity>
parseOpenDataCoordinateProvenance(const nlohmann::json& root,
                                  const std::string& context)
{
    constexpr std::array<const char*, 5> keys{
        "vc_open_data_coordinate_space",
        "vc_open_data_source_path",
        "vc_open_data_source_coordinate_level",
        "vc_open_data_source_coordinate_scale_factor",
        "vc_open_data_source_original_resolution",
    };
    const bool hasCoordinate = std::any_of(
        keys.begin(), keys.end(),
        [&](const char* key) { return root.contains(key); });
    if (!hasCoordinate)
        return std::nullopt;

    for (const char* key : keys) {
        if (!root.contains(key)) {
            throw std::runtime_error(
                context + " has incomplete Open Data coordinate provenance");
        }
    }

    try {
        auto identity = validateOpenDataCoordinateIdentity({
            root.at("vc_open_data_coordinate_space").get<std::string>(),
            root.at("vc_open_data_source_path").get<std::string>(),
            root.at("vc_open_data_source_coordinate_level").get<int>(),
            root.at("vc_open_data_source_coordinate_scale_factor")
                .get<std::uint64_t>(),
            root.at("vc_open_data_source_original_resolution").get<double>(),
        });
        if (identity.sourcePath.empty() ||
            !(identity.sourceOriginalResolution > 0.0)) {
            throw std::invalid_argument(
                "coordinate source path and resolution are required");
        }
        return identity;
    } catch (const std::exception& error) {
        throw std::runtime_error(
            context + " has invalid Open Data coordinate provenance: " +
            error.what());
    }
}

} // namespace vc::core::util
