#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "OpenDataCoordinateIdentity.hpp"

TEST_CASE("open-data coordinate identity emits the complete output schema")
{
    const std::vector<std::string> tags{
        "vc-open-data-coordinate-space:PHerc1451/20260319101107@L2",
        "vc-open-data-source-path:s3://path/to/the/source/volume",
        "vc-open-data-source-coordinate-level:2",
        "vc-open-data-source-coordinate-scale-factor:4",
        "vc-open-data-source-original-resolution:2.4",
    };

    const auto identity = vc3d::opendata::coordinateIdentityFromTags(tags);
    REQUIRE(identity.has_value());
    CHECK(identity->coordinateSpace == "PHerc1451/20260319101107@L2");
    CHECK(identity->sourcePath == "s3://path/to/the/source/volume");
    CHECK(identity->sourceCoordinateLevel == 2);
    CHECK(identity->sourceCoordinateScaleFactor == 4);
    CHECK(identity->sourceOriginalResolution == doctest::Approx(2.4));

    const auto json = vc3d::opendata::coordinateIdentityJson(identity);
    CHECK(json["vc_open_data_coordinate_space"].get_string() ==
          "PHerc1451/20260319101107@L2");
    CHECK(json["vc_open_data_source_path"].get_string() ==
          "s3://path/to/the/source/volume");
    CHECK(json["vc_open_data_source_coordinate_level"].get_int() == 2);
    CHECK(json["vc_open_data_source_coordinate_scale_factor"].get_uint64() == 4);
    CHECK(json["vc_open_data_source_original_resolution"].get_double() ==
          doctest::Approx(2.4));
}

TEST_CASE("coordinate identity rejects incomplete coordinate tags")
{
    CHECK_FALSE(vc3d::opendata::coordinateIdentityFromTags({
        "vc-open-data-source-coordinate-level:2",
        "vc-open-data-source-path:s3://path/to/volume",
    }).has_value());
    CHECK_FALSE(vc3d::opendata::coordinateIdentityFromTags({
        "vc-open-data-coordinate-space:PHerc1451/20260319101107@L2",
        "vc-open-data-source-coordinate-level:not-an-int",
    }).has_value());
    CHECK_FALSE(vc3d::opendata::coordinateIdentityFromTags({
        "vc-open-data-coordinate-space:PHerc1451/20260319101107@L2",
        "vc-open-data-source-coordinate-level:2",
        "vc-open-data-source-coordinate-scale-factor:8",
    }).has_value());
}

TEST_CASE("published manifest transforms resolve across Open Data levels")
{
    const vc3d::opendata::CoordinateIdentity fiberL1{
        "PHerc1299/20260309130042@L1",
        "s3://vesuvius-challenge-open-data/PHerc1299/volumes/source.zarr",
        1, 2, 2.399, "PHerc1299", "20260309130042"};
    const vc3d::opendata::CoordinateIdentity normalsL2{
        "PHerc1299/20260309130042@L2",
        "https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com/"
        "PHerc1299/volumes/source.zarr/",
        2, 4, 2.399, "PHerc1299", "20260309130042"};

    CHECK(vc::core::util::openDataCoordinatesShareBase(fiberL1, normalsL2));
    CHECK(vc::core::util::openDataManifestTransformIsCompatible(fiberL1, 1.0));
    CHECK(vc::core::util::openDataManifestTransformIsCompatible(normalsL2, 1.0));
    CHECK(vc::core::util::openDataManifestTransformIsCompatible(normalsL2, 4.0));
    CHECK_FALSE(vc::core::util::openDataManifestTransformIsCompatible(fiberL1, 3.0));

    // Published Lasagna manifests express source_to_base relative to the
    // catalog source view. The native metric must compose the view level once
    // so L1 predictions and L2 normals address the same canonical L0 space.
    CHECK(vc::core::util::openDataSourceToCanonicalBase(1.0, fiberL1)
          == doctest::Approx(2.0));
    CHECK(vc::core::util::openDataSourceToCanonicalBase(1.0, normalsL2)
          == doctest::Approx(4.0));
    CHECK(vc::core::util::openDataSourceToCanonicalBase(2.0, normalsL2)
          == doctest::Approx(8.0));
    CHECK(vc::core::util::openDataSourceToCanonicalBase(2.0, std::nullopt)
          == doctest::Approx(2.0));
    CHECK_THROWS_AS(
        vc::core::util::openDataSourceToCanonicalBase(0.0, fiberL1),
        std::invalid_argument);
}
