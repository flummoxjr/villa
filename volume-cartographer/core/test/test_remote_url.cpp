#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "vc/core/util/RemoteUrl.hpp"
#include "vc/core/util/RemoteAuth.hpp"

#include <string>

using vc::resolveRemoteUrl;

TEST_CASE("s3:// with key uses default us-east-1")
{
    auto r = resolveRemoteUrl("s3://mybucket/path/to/key");
    CHECK(r.useAwsSigv4);
    CHECK(r.awsRegion == "us-east-1");
    CHECK(r.httpsUrl == "https://mybucket.s3.us-east-1.amazonaws.com/path/to/key");
}

TEST_CASE("s3:// without key drops trailing slash")
{
    auto r = resolveRemoteUrl("s3://mybucket");
    CHECK(r.useAwsSigv4);
    CHECK(r.awsRegion == "us-east-1");
    CHECK(r.httpsUrl == "https://mybucket.s3.us-east-1.amazonaws.com");
}

TEST_CASE("s3+REGION:// extracts region")
{
    auto r = resolveRemoteUrl("s3+eu-west-2://b/k");
    CHECK(r.useAwsSigv4);
    CHECK(r.awsRegion == "eu-west-2");
    CHECK(r.httpsUrl == "https://b.s3.eu-west-2.amazonaws.com/k");
}

TEST_CASE("s3+REGION:// with no key omits trailing path")
{
    auto r = resolveRemoteUrl("s3+ap-south-1://b");
    CHECK(r.httpsUrl == "https://b.s3.ap-south-1.amazonaws.com");
}

TEST_CASE("malformed s3+ without :// passes through as plain URL")
{
    auto r = resolveRemoteUrl("s3+region-no-slashes");
    CHECK_FALSE(r.useAwsSigv4);
    CHECK(r.awsRegion.empty());
    CHECK(r.httpsUrl == "s3+region-no-slashes");
}

TEST_CASE("S3 locators reject authority injection")
{
    CHECK_THROWS_AS(
        resolveRemoteUrl("s3://bucket@attacker.example/key"),
        std::invalid_argument);
    CHECK_THROWS_AS(
        resolveRemoteUrl("s3+us-east-1.amazonaws.com@attacker://bucket/key"),
        std::invalid_argument);
    CHECK_THROWS_AS(
        resolveRemoteUrl("s3+us east 1://bucket/key"),
        std::invalid_argument);
}

TEST_CASE("https://bucket.s3.region.amazonaws.com is detected as S3")
{
    auto r = resolveRemoteUrl("https://b.s3.us-west-2.amazonaws.com/key");
    CHECK(r.useAwsSigv4);
    CHECK(r.awsRegion == "us-west-2");
    CHECK(r.httpsUrl == "https://b.s3.us-west-2.amazonaws.com/key");
}

TEST_CASE("https://bucket.s3.amazonaws.com defaults to us-east-1")
{
    auto r = resolveRemoteUrl("https://b.s3.amazonaws.com/key");
    CHECK(r.useAwsSigv4);
    CHECK(r.awsRegion == "us-east-1");
}

TEST_CASE("S3-looking HTTPS host outside amazonaws.com is never signed")
{
    const std::string input =
        "https://b.s3.us-west-2.amazonaws.com.attacker.example/key";
    const auto r = resolveRemoteUrl(input);
    CHECK_FALSE(r.useAwsSigv4);
    CHECK(r.awsRegion.empty());
    CHECK(r.httpsUrl == input);
    CHECK(vc::canonicalRemoteObjectLocation(input) == input);
    const std::string userinfo =
        "https://bucket.s3.us-east-1.amazonaws.com@attacker.example/key";
    CHECK_THROWS_AS(resolveRemoteUrl(userinfo), std::invalid_argument);
    CHECK_THROWS_AS(
        vc::canonicalRemoteObjectLocation(userinfo), std::invalid_argument);
}

TEST_CASE("plain HTTP S3-looking hosts are never signed")
{
    const std::string input =
        "http://bucket.s3.us-east-1.amazonaws.com/key";
    const auto resolved = resolveRemoteUrl(input);
    CHECK_FALSE(resolved.useAwsSigv4);
    CHECK(resolved.awsRegion.empty());
    CHECK(resolved.httpsUrl == input);

    vc::HttpAuth explicitAuth;
    explicitAuth.access_key = "must-not-be-forwarded";
    explicitAuth.secret_key = "must-not-be-forwarded";
    const auto policy = vc::remoteAccessPolicy(resolved, explicitAuth);
    CHECK(policy.auth.empty());
}

TEST_CASE("HTTP URL userinfo is rejected")
{
    CHECK_THROWS_AS(
        resolveRemoteUrl("https://user:password@example.test/file"),
        std::invalid_argument);
    CHECK_THROWS_AS(
        resolveRemoteUrl("http://token@example.test/file"),
        std::invalid_argument);
}

TEST_CASE("http:// with no S3 hostname passes through unchanged")
{
    auto r = resolveRemoteUrl("http://example.com/x");
    CHECK_FALSE(r.useAwsSigv4);
    CHECK(r.awsRegion.empty());
    CHECK(r.httpsUrl == "http://example.com/x");
}

TEST_CASE("https://example.com (non-S3) passes through")
{
    auto r = resolveRemoteUrl("https://example.com");
    CHECK_FALSE(r.useAwsSigv4);
    CHECK(r.awsRegion.empty());
    CHECK(r.httpsUrl == "https://example.com");
}

TEST_CASE("non-URL strings pass through")
{
    auto r = resolveRemoteUrl("/local/path");
    CHECK_FALSE(r.useAwsSigv4);
    CHECK(r.httpsUrl == "/local/path");
}

TEST_CASE("empty string passes through")
{
    auto r = resolveRemoteUrl("");
    CHECK_FALSE(r.useAwsSigv4);
    CHECK(r.httpsUrl.empty());
}

TEST_CASE("remote URL resolution strips fragments from request endpoints")
{
    CHECK(resolveRemoteUrl(
              "https://example.test/object?versionId=1#client-selector")
              .httpsUrl ==
          "https://example.test/object?versionId=1");
    CHECK(resolveRemoteUrl("s3://bucket/object#client-selector").httpsUrl ==
          "https://bucket.s3.us-east-1.amazonaws.com/object");
}

TEST_CASE("remote volume selector is parsed and canonicalized")
{
    const auto spec = vc::parseRemoteVolumeSpec(
        "https://example.test/source.zarr/#vc-base-scale=02");
    CHECK(spec.sourceUrl == "https://example.test/source.zarr");
    CHECK(spec.portableLocator ==
          "https://example.test/source.zarr#vc-base-scale=2");
    CHECK(spec.baseScaleLevel == 2);
}

TEST_CASE("remote volume selector preserves query before client-only fragment")
{
    const auto spec = vc::parseRemoteVolumeSpec(
        "https://example.test/source.zarr/?token=a%2Fb&order=1+2#vc-base-scale=3");
    CHECK(spec.sourceUrl ==
          "https://example.test/source.zarr?token=a%2Fb&order=1+2");
    CHECK(spec.portableLocator ==
          "https://example.test/source.zarr?token=a%2Fb&order=1+2#vc-base-scale=3");
    CHECK(spec.sourceUrl.find('#') == std::string::npos);
}

TEST_CASE("base scale zero canonicalizes to native locator")
{
    const auto spec = vc::parseRemoteVolumeSpec(
        "s3://bucket/source.zarr#vc-base-scale=0");
    CHECK(spec.sourceUrl ==
          "https://bucket.s3.us-east-1.amazonaws.com/source.zarr");
    CHECK(spec.portableLocator == spec.sourceUrl);
    CHECK(spec.baseScaleLevel == 0);
    CHECK(spec.useAwsSigv4);
}

TEST_CASE("public Open Data locations are recognized in portable and HTTPS forms")
{
    CHECK(vc::isPublicOpenDataLocation(
        "s3://vesuvius-challenge-open-data/PHerc/volumes/a.zarr#vc-base-scale=2"));
    CHECK(vc::isPublicOpenDataLocation(
        "https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com/PHerc/a"));
    CHECK_FALSE(vc::isPublicOpenDataLocation("s3://private-bucket/a.zarr"));
    CHECK_FALSE(vc::isPublicOpenDataLocation(
        "https://vesuvius-challenge-open-data.s3.amazonaws.com.attacker.example/a"));
    CHECK_FALSE(vc::isPublicOpenDataLocation(
        "https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com.attacker.example/a"));
    CHECK_THROWS_AS(
        vc::isPublicOpenDataLocation(
            "https://vesuvius-challenge-open-data.s3.us-east-1.amazonaws.com@attacker.example/a"),
        std::invalid_argument);
}

TEST_CASE("public Open Data access discards explicit credentials")
{
    vc::HttpAuth stale;
    stale.access_key = "stale-access";
    stale.secret_key = "stale-secret";
    stale.region = "wrong-region";
    const auto publicEndpoint = resolveRemoteUrl(
        "s3://vesuvius-challenge-open-data/PHerc/a");
    const auto publicPolicy = vc::remoteAccessPolicy(publicEndpoint, stale);
    CHECK(publicPolicy.forceAnonymous);
    CHECK(publicPolicy.auth.empty());
    CHECK(publicPolicy.auth.region.empty());

    const auto privateEndpoint = resolveRemoteUrl("s3+eu-west-2://private/a");
    const auto privatePolicy = vc::remoteAccessPolicy(privateEndpoint, stale);
    CHECK_FALSE(privatePolicy.forceAnonymous);
    CHECK(privatePolicy.auth.access_key == "stale-access");
    CHECK(privatePolicy.auth.secret_key == "stale-secret");
    CHECK(privatePolicy.auth.region == "wrong-region");
}

TEST_CASE("selector parsing rejects malformed fragments")
{
    for (const std::string& locator : {
             "https://e.test/a.zarr#",
             "https://e.test/a.zarr#unknown=2",
             "https://e.test/a.zarr#vc-base-scale",
             "https://e.test/a.zarr#vc-base-scale=-1",
             "https://e.test/a.zarr#vc-base-scale=1.5",
             "https://e.test/a.zarr#vc-base-scale=6",
             "https://e.test/a.zarr#vc-base-scale=1&vc-base-scale=2"}) {
        CAPTURE(locator);
        CHECK_THROWS_AS(vc::parseRemoteVolumeSpec(locator), std::invalid_argument);
    }
}

TEST_CASE("remote object paths are joined before an unchanged query")
{
    CHECK(vc::joinRemoteUrlPath(
              "https://example.test/source.zarr/?token=a%2Fb&order=1+2",
              "/2/.zarray") ==
          "https://example.test/source.zarr/2/.zarray?token=a%2Fb&order=1+2");
    CHECK(vc::joinRemoteUrlPath("https://example.test/source.zarr", "metadata.json") ==
          "https://example.test/source.zarr/metadata.json");
}

TEST_CASE("credential-like remote queries are detected without inspecting values")
{
    CHECK(vc::hasCredentialLikeRemoteQuery(
        "https://example.test/manifest.json?X-Amz-Signature=not-logged"));
    CHECK(vc::hasCredentialLikeRemoteQuery(
        "https://example.test/manifest.json?x-amz-security-token=not-logged"));
    CHECK(vc::hasCredentialLikeRemoteQuery(
        "https://example.test/manifest.json?api%5Fkey=not-logged"));
    CHECK(vc::hasCredentialLikeRemoteQuery(
        "s3://bucket/manifest.json?Authorization=not-logged#selector"));
    CHECK_FALSE(vc::hasCredentialLikeRemoteQuery(
        "https://example.test/manifest.json?versionId=A&generation=2"));
}

TEST_CASE("fragment-free remote volume specs preserve query bytes")
{
    const std::string input = "https://example.test/source.zarr?token=x/";
    const auto spec = vc::parseRemoteVolumeSpec(input);
    CHECK(spec.sourceUrl == input);
    CHECK(spec.portableLocator == spec.sourceUrl);
    CHECK(spec.baseScaleLevel == 0);
}

TEST_CASE("canonical remote object identity equates S3 and HTTPS spellings")
{
    const std::string object = "bucket/path/to/manifest.json";
    CHECK(vc::canonicalRemoteObjectLocation(
              "s3://" + object + "?versionId=1#ignored") == "s3://" + object);
    CHECK(vc::canonicalRemoteObjectLocation(
              "s3+us-east-1://" + object) == "s3://" + object);
    CHECK(vc::canonicalRemoteObjectLocation(
              "https://bucket.s3.us-east-1.amazonaws.com/path/to/manifest.json?token=x") ==
          "s3://" + object);
    CHECK(vc::canonicalRemoteObjectLocation(
              "https://bucket.s3.amazonaws.com/path/to/manifest.json") ==
          "s3://" + object);
}
