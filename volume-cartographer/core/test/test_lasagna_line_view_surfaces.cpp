#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "vc/core/util/PlaneSurface.hpp"
#include "vc/core/util/QuadSurface.hpp"
#include "vc/lasagna/LineViewBuilder.hpp"
#include "vc/lasagna/PolylineResample.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {

vc::lasagna::NormalSample normal(cv::Vec3d value, bool valid = true)
{
    return {value, valid, valid ? std::string{} : std::string{"missing"}};
}

vc::lasagna::LineModel simpleLine(cv::Vec3d n = {0.0, 0.0, 1.0})
{
    vc::lasagna::LineModel line;
    line.points = {
        {{0.0, 0.0, 0.0}, normal(n), true},
        {{10.0, 0.0, 0.0}, normal(n), true},
        {{20.0, 0.0, 0.0}, normal(n), true},
    };
    line.segmentSamples = {
        {{{0.0, {0.0, 0.0, 0.0}, normal(n)},
          {0.5, {5.0, 0.0, 0.0}, normal(n)},
          {1.0, {10.0, 0.0, 0.0}, normal(n)}}},
        {{{0.0, {10.0, 0.0, 0.0}, normal(n)},
          {0.5, {15.0, 0.0, 0.0}, normal(n)},
          {1.0, {20.0, 0.0, 0.0}, normal(n)}}},
    };
    return line;
}

// Five straight control points whose sampled normals alternate sign, so the
// display up sign depends entirely on which point is the display anchor.
vc::lasagna::LineModel alternatingNormalLine()
{
    vc::lasagna::LineModel line;
    for (int i = 0; i < 5; ++i) {
        const cv::Vec3d n{0.0, 0.0, (i % 2 == 0) ? 1.0 : -1.0};
        line.points.push_back({{10.0 * static_cast<double>(i), 0.0, 0.0}, normal(n), true});
    }
    return line;
}

// Dense-point spacing varies by span interpolation mode: 4 base voxels per
// point in the traced spans, 32 in the interpolated one.
vc::lasagna::LineModel mixedDensityLine()
{
    vc::lasagna::LineModel line;
    const cv::Vec3d n{0.0, 0.0, 1.0};
    for (const double x : {0.0, 4.0, 8.0, 12.0, 44.0, 76.0}) {
        line.points.push_back({{x, 0.0, 0.0}, normal(n), true});
    }
    return line;
}

vc::lasagna::LineModel uniformLine(size_t count, double step)
{
    vc::lasagna::LineModel line;
    const cv::Vec3d n{0.0, 0.0, 1.0};
    for (size_t i = 0; i < count; ++i) {
        line.points.push_back(
            {{step * static_cast<double>(i), 0.0, 0.0}, normal(n), true});
    }
    return line;
}

cv::Vec3d toVec3d(const cv::Vec3f& v)
{
    return {static_cast<double>(v[0]),
            static_cast<double>(v[1]),
            static_cast<double>(v[2])};
}

void checkVec(const cv::Vec3f& actual, const cv::Vec3d& expected)
{
    CHECK(actual[0] == doctest::Approx(expected[0]));
    CHECK(actual[1] == doctest::Approx(expected[1]));
    CHECK(actual[2] == doctest::Approx(expected[2]));
}

bool finitePoint(const cv::Vec3f& point)
{
    return std::isfinite(point[0]) && std::isfinite(point[1]) && std::isfinite(point[2]);
}

} // namespace

TEST_CASE("LineViewBuilder creates ribbons from optimized control points")
{
    const auto views = vc::lasagna::buildLineViewSurfaces(simpleLine());

    REQUIRE(views.lineSurface);
    REQUIRE(views.lineSideSlice);
    const auto surfacePoints = views.lineSurface->rawPoints();
    const auto sideSlicePoints = views.lineSideSlice->rawPoints();

    REQUIRE(surfacePoints.rows == 21);
    REQUIRE(surfacePoints.cols == 3);
    REQUIRE(sideSlicePoints.rows == 21);
    REQUIRE(sideSlicePoints.cols == 3);

    checkVec(surfacePoints(10, 0), {0.0, 0.0, 0.0});
    checkVec(surfacePoints(10, 1), {10.0, 0.0, 0.0});
    checkVec(surfacePoints(10, 2), {20.0, 0.0, 0.0});
}

TEST_CASE("LineViewBuilder default strip spacing matches optimized step")
{
    const auto views = vc::lasagna::buildLineViewSurfaces(simpleLine());
    const auto surfacePoints = views.lineSurface->rawPoints();

    REQUIRE(surfacePoints.rows == 21);
    REQUIRE(surfacePoints.cols == 3);

    checkVec(surfacePoints(9, 1), {10.0, -10.0, 0.0});
    checkVec(surfacePoints(10, 1), {10.0, 0.0, 0.0});
    checkVec(surfacePoints(11, 1), {10.0, 10.0, 0.0});
}

TEST_CASE("LineViewBuilder offsets line-surface along side and side-slice along normal")
{
    vc::lasagna::LineViewConfig config;
    config.surfaceHalfWidth = 2.0;
    config.sideSliceHalfDepth = 3.0;
    config.crossSamples = 3;

    const auto views = vc::lasagna::buildLineViewSurfaces(simpleLine(), config);
    const auto surfacePoints = views.lineSurface->rawPoints();
    const auto sideSlicePoints = views.lineSideSlice->rawPoints();

    checkVec(surfacePoints(0, 1), {10.0, -2.0, 0.0});
    checkVec(surfacePoints(1, 1), {10.0, 0.0, 0.0});
    checkVec(surfacePoints(2, 1), {10.0, 2.0, 0.0});

    checkVec(sideSlicePoints(0, 1), {10.0, 0.0, -3.0});
    checkVec(sideSlicePoints(1, 1), {10.0, 0.0, 0.0});
    checkVec(sideSlicePoints(2, 1), {10.0, 0.0, 3.0});
}

TEST_CASE("LineViewBuilder uses fitted mesh normal for side-slice")
{
    vc::lasagna::LineViewConfig config;
    config.surfaceHalfWidth = 2.0;
    config.sideSliceHalfDepth = 3.0;
    config.crossSamples = 3;

    const auto views = vc::lasagna::buildLineViewSurfaces(simpleLine({1.0, 0.0, 1.0}),
                                                          config);
    const auto sideSlicePoints = views.lineSideSlice->rawPoints();

    checkVec(sideSlicePoints(0, 1), {10.0, 0.0, -3.0});
    checkVec(sideSlicePoints(1, 1), {10.0, 0.0, 0.0});
    checkVec(sideSlicePoints(2, 1), {10.0, 0.0, 3.0});

    const cv::Vec3f offset = sideSlicePoints(2, 1) - sideSlicePoints(1, 1);
    CHECK(offset[0] == doctest::Approx(0.0));
}

TEST_CASE("LineViewBuilder creates one z slice per optimized control point")
{
    const auto views = vc::lasagna::buildLineViewSurfaces(simpleLine());

    REQUIRE(views.lineZSlices.size() == 3);
    REQUIRE(views.lineUpVectors.size() == 3);
    for (const auto& slice : views.lineZSlices) {
        REQUIRE(slice);
        checkVec(slice->basisY(), {0.0, 0.0, 1.0});
    }
    for (const auto& up : views.lineUpVectors) {
        checkVec(up, {0.0, 0.0, 1.0});
    }
}

TEST_CASE("LineViewBuilder flips frames and ups to agree with oriented point normals")
{
    vc::lasagna::LineViewConfig config;
    config.surfaceHalfWidth = 2.0;
    config.sideSliceHalfDepth = 3.0;
    config.crossSamples = 3;

    const auto legacy = vc::lasagna::buildLineViewSurfaces(simpleLine(), config);

    SUBCASE("hints opposite to the legacy sign flip both strips and the ups")
    {
        config.orientedPointNormals = {{0.0f, 0.0f, -1.0f},
                                       {0.0f, 0.0f, -1.0f},
                                       {0.0f, 0.0f, -1.0f}};
        const auto views = vc::lasagna::buildLineViewSurfaces(simpleLine(), config);
        const auto surfacePoints = views.lineSurface->rawPoints();
        const auto sideSlicePoints = views.lineSideSlice->rawPoints();

        checkVec(sideSlicePoints(0, 1), {10.0, 0.0, 3.0});
        checkVec(sideSlicePoints(2, 1), {10.0, 0.0, -3.0});
        checkVec(surfacePoints(0, 1), {10.0, 2.0, 0.0});
        checkVec(surfacePoints(2, 1), {10.0, -2.0, 0.0});

        REQUIRE(views.lineUpVectors.size() == 3);
        for (const auto& up : views.lineUpVectors) {
            checkVec(up, {0.0, 0.0, -1.0});
        }
        REQUIRE(views.lineZSlices.size() == 3);
        for (const auto& slice : views.lineZSlices) {
            REQUIRE(slice);
            checkVec(slice->basisY(), {0.0, 0.0, -1.0});
        }
    }

    SUBCASE("hints agreeing with the legacy sign change nothing")
    {
        config.orientedPointNormals = {{0.0f, 0.0f, 1.0f},
                                       {0.0f, 0.0f, 1.0f},
                                       {0.0f, 0.0f, 1.0f}};
        const auto views = vc::lasagna::buildLineViewSurfaces(simpleLine(), config);
        checkVec(views.lineSideSlice->rawPoints()(0, 1), legacy.lineSideSlice->rawPoints()(0, 1));
        checkVec(views.lineSurface->rawPoints()(0, 1), legacy.lineSurface->rawPoints()(0, 1));
        for (size_t i = 0; i < views.lineUpVectors.size(); ++i) {
            checkVec(views.lineUpVectors[i], toVec3d(legacy.lineUpVectors[i]));
        }
    }

    SUBCASE("sparse invalid hints still decide the vote")
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        config.orientedPointNormals = {{nan, nan, nan},
                                       {0.0f, 0.0f, -1.0f},
                                       {nan, nan, nan}};
        const auto views = vc::lasagna::buildLineViewSurfaces(simpleLine(), config);
        checkVec(views.lineSideSlice->rawPoints()(0, 1), {10.0, 0.0, 3.0});
        for (const auto& up : views.lineUpVectors) {
            checkVec(up, {0.0, 0.0, -1.0});
        }
    }

    SUBCASE("all-invalid and wrong-length hints fall back to the legacy signs")
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        config.orientedPointNormals = {{nan, nan, nan}, {0.0f, 0.0f, 0.0f}, {nan, nan, nan}};
        auto views = vc::lasagna::buildLineViewSurfaces(simpleLine(), config);
        checkVec(views.lineSideSlice->rawPoints()(0, 1), legacy.lineSideSlice->rawPoints()(0, 1));
        checkVec(views.lineUpVectors[0], toVec3d(legacy.lineUpVectors[0]));

        config.orientedPointNormals = {{0.0f, 0.0f, -1.0f}, {0.0f, 0.0f, -1.0f}};
        views = vc::lasagna::buildLineViewSurfaces(simpleLine(), config);
        checkVec(views.lineSideSlice->rawPoints()(0, 1), legacy.lineSideSlice->rawPoints()(0, 1));
        checkVec(views.lineUpVectors[0], toVec3d(legacy.lineUpVectors[0]));
    }
}

TEST_CASE("LineViewBuilder oriented point normals pin ups against a moving display anchor")
{
    // Alternating sampled normals: without hints the display anchor picks the
    // global up sign, so anchors 1 and 2 produce opposite ups.
    auto line = alternatingNormalLine();

    line.displayFrameAnchorIndex = 1;
    const auto anchorOne = vc::lasagna::buildLineViewSurfaces(line);
    line.displayFrameAnchorIndex = -1;
    const auto anchorFallback = vc::lasagna::buildLineViewSurfaces(line);

    REQUIRE(anchorOne.lineUpVectors.size() == 5);
    REQUIRE(anchorFallback.lineUpVectors.size() == 5);
    checkVec(anchorOne.lineUpVectors[0], {0.0, 0.0, -1.0});
    checkVec(anchorFallback.lineUpVectors[0], {0.0, 0.0, 1.0});

    vc::lasagna::LineViewConfig config;
    config.orientedPointNormals.assign(5, {0.0f, 0.0f, 1.0f});
    line.displayFrameAnchorIndex = 1;
    const auto pinnedOne = vc::lasagna::buildLineViewSurfaces(line, config);
    line.displayFrameAnchorIndex = -1;
    const auto pinnedFallback = vc::lasagna::buildLineViewSurfaces(line, config);

    REQUIRE(pinnedOne.lineUpVectors.size() == pinnedFallback.lineUpVectors.size());
    for (size_t i = 0; i < pinnedOne.lineUpVectors.size(); ++i) {
        checkVec(pinnedOne.lineUpVectors[i], toVec3d(pinnedFallback.lineUpVectors[i]));
        checkVec(pinnedOne.lineUpVectors[i], {0.0, 0.0, 1.0});
    }
}

TEST_CASE("LineViewBuilder diagnostics flag sampled normal axis jumps")
{
    auto line = simpleLine();
    line.points[0].sampledNormal = normal({0.0, 1.0, 0.0});
    line.points[1].sampledNormal = normal({0.0, 0.0, 1.0});
    line.points[2].sampledNormal = normal({0.0, 1.0, 0.0});

    const auto diagnostics = vc::lasagna::diagnoseLineViewFrames(line);

    CHECK(diagnostics.minSampledAxisContinuityDot < 0.5);
    CHECK(diagnostics.minDisplayUpContinuityDot > 0.99);
    CHECK(diagnostics.maxAbsDisplayUpRollDeltaRadians < 1.0e-9);
    REQUIRE(!diagnostics.issues.empty());
    CHECK(diagnostics.issues.front().reason == "sampled_normal_axis_jump");
}

TEST_CASE("LineViewBuilder uses transported up vectors for cross-slice orientation")
{
    auto line = simpleLine();
    line.points[0].sampledNormal = normal({0.0, 1.0, 0.0});
    line.points[1].sampledNormal = normal({0.0, 0.0, 1.0});
    line.points[2].sampledNormal = normal({0.0, 1.0, 0.0});

    const auto views = vc::lasagna::buildLineViewSurfaces(line);

    REQUIRE(views.lineUpVectors.size() == 3);
    for (const auto& up : views.lineUpVectors) {
        checkVec(up, {0.0, 0.0, 1.0});
    }
    for (const auto& slice : views.lineZSlices) {
        REQUIRE(slice);
        checkVec(slice->basisY(), {0.0, 0.0, 1.0});
    }
}

TEST_CASE("LineViewBuilder rejects invalid display-frame anchor normals")
{
    auto invalidAnchorLine = simpleLine();
    invalidAnchorLine.points[1].sampledNormal = normal({0.0, 0.0, 0.0}, false);
    CHECK_THROWS_AS(vc::lasagna::buildLineViewSurfaces(invalidAnchorLine), std::runtime_error);

    auto parallelAnchorLine = simpleLine();
    parallelAnchorLine.points[1].sampledNormal = normal({1.0, 0.0, 0.0});
    CHECK_THROWS_AS(vc::lasagna::buildLineViewSurfaces(parallelAnchorLine), std::runtime_error);
}

TEST_CASE("LineViewBuilder uses finite deterministic fallback frames")
{
    auto line = simpleLine();
    line.points[0].sampledNormal = normal({0.0, 0.0, 0.0}, false);
    line.points[2].sampledNormal = normal({0.0, 0.0, 0.0}, false);

    vc::lasagna::LineViewConfig config;
    config.surfaceHalfWidth = 5.0;
    const auto views = vc::lasagna::buildLineViewSurfaces(line, config);
    const auto points = views.lineSurface->rawPoints();

    REQUIRE(points.rows == 21);
    REQUIRE(points.cols == 3);
    for (int row = 0; row < points.rows; ++row) {
        for (int col = 0; col < points.cols; ++col) {
            CHECK(finitePoint(points(row, col)));
        }
    }
    checkVec(points(10, 1), {10.0, 0.0, 0.0});
}

TEST_CASE("LineViewBuilder rejects empty models and invalid cross-sample counts")
{
    vc::lasagna::LineModel empty;
    CHECK_THROWS_AS(vc::lasagna::buildLineViewSurfaces(empty), std::invalid_argument);

    vc::lasagna::LineViewConfig config;
    config.crossSamples = 1;
    CHECK_THROWS_AS(vc::lasagna::buildLineViewSurfaces(simpleLine(), config), std::invalid_argument);
}

TEST_CASE("LineViewBuilder ignores dense segment samples for generated mesh rows")
{
    auto line = simpleLine();
    line.segmentSamples[0].samples[1].position = {500.0, 0.0, 0.0};

    const auto views = vc::lasagna::buildLineViewSurfaces(line);
    REQUIRE(views.lineSurface);
    const auto points = views.lineSurface->rawPoints();

    REQUIRE(points.rows == 21);
    REQUIRE(points.cols == 3);
    checkVec(points(10, 0), {0.0, 0.0, 0.0});
    checkVec(points(10, 1), {10.0, 0.0, 0.0});
    checkVec(points(10, 2), {20.0, 0.0, 0.0});
}

TEST_CASE("LineViewBuilder uses control point count even with duplicated segment-boundary samples")
{
    auto line = simpleLine();
    line.segmentSamples[0].samples.push_back({1.0, {10.0, 0.0, 0.0}, normal({0.0, 0.0, 1.0})});
    line.segmentSamples[1].samples.insert(
        line.segmentSamples[1].samples.begin(),
        {0.0, {10.0, 0.0, 0.0}, normal({0.0, 0.0, 1.0})});

    const auto views = vc::lasagna::buildLineViewSurfaces(line);
    const auto points = views.lineSurface->rawPoints();

    REQUIRE(points.cols == 3);
    checkVec(points(10, 1), {10.0, 0.0, 0.0});
}

TEST_CASE("LineViewBuilder falls back when all normals or tangents are degenerate")
{
    auto invalidNormalLine = simpleLine({0.0, 0.0, 0.0});
    for (auto& point : invalidNormalLine.points) {
        point.sampledNormal = normal({0.0, 0.0, 0.0}, false);
    }
    for (auto& segment : invalidNormalLine.segmentSamples) {
        for (auto& sample : segment.samples) {
            sample.sampledNormal = normal({0.0, 0.0, 0.0}, false);
        }
    }

    vc::lasagna::LineViewConfig config;
    config.surfaceHalfWidth = 4.0;
    config.sideSliceHalfDepth = 6.0;
    config.crossSamples = 3;
    CHECK_THROWS_AS(vc::lasagna::buildLineViewSurfaces(invalidNormalLine, config), std::runtime_error);

    auto degenerateTangentLine = simpleLine();
    for (auto& point : degenerateTangentLine.points) {
        point.position = {5.0, 5.0, 5.0};
    }
    auto views = vc::lasagna::buildLineViewSurfaces(degenerateTangentLine, config);
    auto surfacePoints = views.lineSurface->rawPoints();
    REQUIRE(surfacePoints.rows == 3);
    REQUIRE(surfacePoints.cols == 3);
    CHECK(finitePoint(surfacePoints(0, 0)));
    CHECK(finitePoint(surfacePoints(0, 1)));
    CHECK(finitePoint(surfacePoints(0, 2)));
}

TEST_CASE("LineViewBuilder resamples the ribbon spine to uniform arc length")
{
    const auto line = mixedDensityLine();
    const auto views = vc::lasagna::buildLineViewSurfaces(line);

    REQUIRE(views.lineSurface);
    const auto points = views.lineSurface->rawPoints();
    const int centerRow = points.rows / 2;

    // Median step is 4 and the total arc is 76, so 19 uniform segments.
    CHECK(views.stripColumnMapping.columnCount == 20);
    CHECK(points.cols == 20);
    for (int col = 1; col < points.cols; ++col) {
        const cv::Vec3f delta = points(centerRow, col) - points(centerRow, col - 1);
        CHECK(cv::norm(delta) == doctest::Approx(4.0).epsilon(1.0e-4));
    }
    checkVec(points(centerRow, 0), {0.0, 0.0, 0.0});
    checkVec(points(centerRow, points.cols - 1), {76.0, 0.0, 0.0});

    // Cut planes and display ups stay in line-point index space.
    CHECK(views.lineUpVectors.size() == line.points.size());
    CHECK(views.lineZSlices.size() == line.points.size());
}

TEST_CASE("LineStripColumnMapping round-trips line positions through columns")
{
    const auto line = mixedDensityLine();
    const auto mapping = vc::lasagna::buildLineViewSurfaces(line).stripColumnMapping;

    REQUIRE(mapping.indexToColumn.size() == line.points.size());
    CHECK(mapping.indexToColumn.front() == 0.0);
    CHECK(mapping.indexToColumn.back() ==
          static_cast<double>(mapping.columnCount - 1));

    // Column == arc length / 4, so the sparse-span point at x=44 lands on 11.
    CHECK(vc::lasagna::stripColumnFromLinePosition(mapping, 3.0) ==
          doctest::Approx(3.0));
    CHECK(vc::lasagna::stripColumnFromLinePosition(mapping, 4.0) ==
          doctest::Approx(11.0));
    CHECK(vc::lasagna::stripColumnFromLinePosition(mapping, 3.5) ==
          doctest::Approx(7.0));

    for (const double position : {0.0, 1.0, 2.5, 3.0, 3.25, 4.0, 4.75, 5.0}) {
        const double column = vc::lasagna::stripColumnFromLinePosition(mapping, position);
        CHECK(vc::lasagna::linePositionFromStripColumn(mapping, column) ==
              doctest::Approx(position));
    }
    CHECK(vc::lasagna::linePositionFromStripColumn(mapping, 0.0) == 0.0);
    CHECK(vc::lasagna::linePositionFromStripColumn(
              mapping, static_cast<double>(mapping.columnCount - 1)) ==
          doctest::Approx(static_cast<double>(line.points.size() - 1)));
}

TEST_CASE("LineStripColumnMapping is the identity for uniformly spaced points")
{
    const auto line = uniformLine(7, 6.0);
    const auto views = vc::lasagna::buildLineViewSurfaces(line);

    REQUIRE(views.lineSurface);
    CHECK(views.lineSurface->rawPoints().cols == 7);
    CHECK(views.stripColumnMapping.columnCount == 7);
    REQUIRE(views.stripColumnMapping.indexToColumn.size() == 7);
    for (size_t i = 0; i < views.stripColumnMapping.indexToColumn.size(); ++i) {
        CHECK(views.stripColumnMapping.indexToColumn[i] ==
              doctest::Approx(static_cast<double>(i)));
    }
}

TEST_CASE("LineStripColumnMapping falls back to the identity for degenerate spines")
{
    auto coincident = simpleLine();
    for (auto& point : coincident.points) {
        point.position = {5.0, 5.0, 5.0};
    }
    const auto views = vc::lasagna::buildLineViewSurfaces(coincident);
    REQUIRE(views.lineSurface);
    CHECK(views.lineSurface->rawPoints().cols == 3);
    CHECK(views.stripColumnMapping.columnCount == 3);
    REQUIRE(views.stripColumnMapping.indexToColumn.size() == 3);
    for (size_t i = 0; i < 3; ++i) {
        CHECK(views.stripColumnMapping.indexToColumn[i] ==
              doctest::Approx(static_cast<double>(i)));
    }
}

TEST_CASE("LineStripColumnMapping helpers handle empty mappings, flat runs and NaN")
{
    const vc::lasagna::LineStripColumnMapping empty;
    CHECK(vc::lasagna::stripColumnFromLinePosition(empty, 4.25) ==
          doctest::Approx(4.25));
    CHECK(vc::lasagna::stripColumnFromLinePosition(empty, -3.0) ==
          doctest::Approx(-3.0));
    CHECK(vc::lasagna::linePositionFromStripColumn(empty, 4.25) ==
          doctest::Approx(4.25));

    const double nan = std::numeric_limits<double>::quiet_NaN();
    CHECK(std::isnan(vc::lasagna::stripColumnFromLinePosition(empty, nan)));
    CHECK(std::isnan(vc::lasagna::linePositionFromStripColumn(empty, nan)));

    // Two coincident line points share column 1; the inverse resolves to the
    // first index of that flat run instead of dividing 0/0.
    vc::lasagna::LineStripColumnMapping flat;
    flat.indexToColumn = {0.0, 1.0, 1.0, 2.0};
    flat.columnCount = 3;
    CHECK(vc::lasagna::linePositionFromStripColumn(flat, 1.0) == doctest::Approx(1.0));
    CHECK(vc::lasagna::linePositionFromStripColumn(flat, 0.0) == doctest::Approx(0.0));
    CHECK(vc::lasagna::linePositionFromStripColumn(flat, 2.0) == doctest::Approx(3.0));
    CHECK(std::isnan(vc::lasagna::stripColumnFromLinePosition(flat, nan)));
    CHECK(std::isnan(vc::lasagna::linePositionFromStripColumn(flat, nan)));

    // Out-of-range inputs clamp to the mapped ends.
    CHECK(vc::lasagna::stripColumnFromLinePosition(flat, -1.0) == doctest::Approx(0.0));
    CHECK(vc::lasagna::stripColumnFromLinePosition(flat, 99.0) == doctest::Approx(2.0));
    CHECK(vc::lasagna::linePositionFromStripColumn(flat, -1.0) == doctest::Approx(0.0));
    CHECK(vc::lasagna::linePositionFromStripColumn(flat, 99.0) == doctest::Approx(3.0));

    // A trailing flat run (last two line points coincident) resolves the
    // rightmost column to the first index of that run — index 2 here, not the
    // final index 3. Both indices name the same 3D point, so nothing
    // user-visible depends on the choice; this pins the convention.
    vc::lasagna::LineStripColumnMapping trailing;
    trailing.indexToColumn = {0.0, 1.0, 2.0, 2.0};
    trailing.columnCount = 3;
    CHECK(vc::lasagna::linePositionFromStripColumn(trailing, 2.0) == doctest::Approx(2.0));
    CHECK(vc::lasagna::linePositionFromStripColumn(trailing, 99.0) == doctest::Approx(2.0));
    // The forward map still sends both coincident indices to the last column.
    CHECK(vc::lasagna::stripColumnFromLinePosition(trailing, 2.0) == doctest::Approx(2.0));
    CHECK(vc::lasagna::stripColumnFromLinePosition(trailing, 3.0) == doctest::Approx(2.0));
}

TEST_CASE("LineStripColumnMapping stays non-decreasing under fp jitter")
{
    // Nearly-coincident interior points: the raw arc-length scaling can round
    // backwards, so the builder clamps each entry to its predecessor.
    vc::lasagna::LineModel line;
    const cv::Vec3d n{0.0, 0.0, 1.0};
    for (const double x : {0.0, 8.0, 8.0 + 1.0e-13, 16.0, 24.0}) {
        line.points.push_back({{x, 0.0, 0.0}, normal(n), true});
    }

    const auto mapping = vc::lasagna::buildLineViewSurfaces(line).stripColumnMapping;
    REQUIRE(mapping.indexToColumn.size() == line.points.size());
    for (size_t i = 1; i < mapping.indexToColumn.size(); ++i) {
        CHECK(mapping.indexToColumn[i] >= mapping.indexToColumn[i - 1]);
    }
    CHECK(mapping.indexToColumn.front() == 0.0);
    CHECK(mapping.indexToColumn.back() ==
          static_cast<double>(mapping.columnCount - 1));
}

TEST_CASE("resamplePolylineByArcLength pins endpoints and spaces samples evenly")
{
    const std::vector<cv::Vec3d> polyline{
        {0.0, 0.0, 0.0}, {4.0, 0.0, 0.0}, {8.0, 0.0, 0.0}, {40.0, 0.0, 0.0}};
    CHECK(vc::lasagna::polylineLength(polyline) == doctest::Approx(40.0));

    const auto resampled = vc::lasagna::resamplePolylineByArcLength(polyline, 4.0);
    REQUIRE(resampled.size() == 11); // max(1, llround(40 / 4)) + 1
    CHECK(cv::norm(resampled.front() - polyline.front()) == doctest::Approx(0.0));
    CHECK(cv::norm(resampled.back() - polyline.back()) == doctest::Approx(0.0));
    for (size_t i = 1; i < resampled.size(); ++i) {
        CHECK(cv::norm(resampled[i] - resampled[i - 1]) ==
              doctest::Approx(4.0).epsilon(1.0e-9));
    }

    // Rounding: 40/6 -> 7 segments, so the pitch is 40/7, not 6.
    const auto rounded = vc::lasagna::resamplePolylineByArcLength(polyline, 6.0);
    REQUIRE(rounded.size() == 8);
    for (size_t i = 1; i < rounded.size(); ++i) {
        CHECK(cv::norm(rounded[i] - rounded[i - 1]) ==
              doctest::Approx(40.0 / 7.0).epsilon(1.0e-9));
    }

    // Fewer than two points passes through unchanged.
    CHECK(vc::lasagna::resamplePolylineByArcLength({}, 4.0).empty());
    const std::vector<cv::Vec3d> single{{1.0, 2.0, 3.0}};
    CHECK(vc::lasagna::resamplePolylineByArcLength(single, 4.0).size() == 1);

    const std::vector<cv::Vec3d> pair{{0.0, 0.0, 0.0}, {10.0, 0.0, 0.0}};
    const auto pairResampled = vc::lasagna::resamplePolylineByArcLength(pair, 5.0);
    REQUIRE(pairResampled.size() == 3);
    CHECK(pairResampled[1][0] == doctest::Approx(5.0));

    const std::vector<cv::Vec3d> degenerate{{2.0, 2.0, 2.0}, {2.0, 2.0, 2.0}};
    CHECK(vc::lasagna::polylineLength(degenerate) == doctest::Approx(0.0));
    const auto degenerateResampled =
        vc::lasagna::resamplePolylineByArcLength(degenerate, 5.0);
    REQUIRE(degenerateResampled.size() == 2);
    CHECK(cv::norm(degenerateResampled.front() - degenerate.front()) ==
          doctest::Approx(0.0));
}

TEST_CASE("samplePolylineAtArcLength interpolates and clamps to the polyline")
{
    const std::vector<cv::Vec3d> polyline{
        {0.0, 0.0, 0.0}, {4.0, 0.0, 0.0}, {4.0, 6.0, 0.0}};
    const auto cumulative = vc::lasagna::cumulativePolylineArcLength(polyline);
    REQUIRE(cumulative.size() == 3);
    CHECK(cumulative[0] == doctest::Approx(0.0));
    CHECK(cumulative[1] == doctest::Approx(4.0));
    CHECK(cumulative[2] == doctest::Approx(10.0));

    checkVec(cv::Vec3f(vc::lasagna::samplePolylineAtArcLength(polyline, cumulative, 2.0)),
             {2.0, 0.0, 0.0});
    checkVec(cv::Vec3f(vc::lasagna::samplePolylineAtArcLength(polyline, cumulative, 7.0)),
             {4.0, 3.0, 0.0});
    checkVec(cv::Vec3f(vc::lasagna::samplePolylineAtArcLength(polyline, cumulative, -1.0)),
             {0.0, 0.0, 0.0});
    checkVec(cv::Vec3f(vc::lasagna::samplePolylineAtArcLength(polyline, cumulative, 99.0)),
             {4.0, 6.0, 0.0});
}
