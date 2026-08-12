#include "vc/core/util/RemoteUrl.hpp"

#include <charconv>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace vc {

namespace {

std::string asciiLower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

int hexValue(char ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return ch >= 'a' && ch <= 'f' ? 10 + ch - 'a' : -1;
}

std::string decodedQueryKey(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '%' && index + 2 < value.size()) {
            const int high = hexValue(value[index + 1]);
            const int low = hexValue(value[index + 2]);
            if (high >= 0 && low >= 0) {
                out.push_back(static_cast<char>((high << 4) | low));
                index += 2;
                continue;
            }
        }
        out.push_back(value[index] == '+' ? ' ' : value[index]);
    }
    return asciiLower(std::move(out));
}

std::optional<std::string> httpAuthority(const std::string& input)
{
    const auto schemeEnd = input.find("://");
    if (schemeEnd == std::string::npos)
        return std::nullopt;
    const auto authorityStart = schemeEnd + 3;
    const auto authorityEnd = input.find_first_of("/?#", authorityStart);
    auto authority = input.substr(
        authorityStart, authorityEnd == std::string::npos
            ? std::string::npos : authorityEnd - authorityStart);
    // Never classify endpoints containing userinfo or an explicit port as an
    // AWS S3 virtual-host endpoint. In particular, this prevents credentials
    // from being signed for a lookalike authority.
    if (authority.empty() || authority.find('@') != std::string::npos ||
        authority.find(':') != std::string::npos) {
        return std::nullopt;
    }
    return asciiLower(std::move(authority));
}

void rejectHttpUserinfo(const std::string& input)
{
    const auto schemeEnd = input.find("://");
    if (schemeEnd == std::string::npos)
        return;
    const auto authorityStart = schemeEnd + 3;
    const auto authorityEnd = input.find_first_of("/?#", authorityStart);
    const auto authority = std::string_view(input).substr(
        authorityStart,
        authorityEnd == std::string::npos
            ? std::string_view::npos
            : authorityEnd - authorityStart);
    if (authority.find('@') != std::string_view::npos) {
        throw std::invalid_argument(
            "remote URL credentials in userinfo are not supported");
    }
}

bool parseS3HttpsHost(const std::string& host, std::string* bucket,
                      std::string* region)
{
    constexpr std::string_view suffix = ".amazonaws.com";
    if (!host.ends_with(suffix))
        return false;
    const auto suffixStart = host.size() - suffix.size();
    const auto s3 = host.rfind(".s3", suffixStart);
    if (s3 == std::string::npos || s3 == 0)
        return false;
    const auto betweenStart = s3 + 3;
    if (betweenStart > suffixStart)
        return false;
    std::string parsedRegion;
    if (betweenStart == suffixStart) {
        parsedRegion = "us-east-1";
    } else {
        if (host[betweenStart] != '.')
            return false;
        parsedRegion = host.substr(betweenStart + 1,
                                   suffixStart - betweenStart - 1);
        if (parsedRegion.empty() ||
            parsedRegion.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") !=
                std::string::npos) {
            return false;
        }
    }
    if (bucket)
        *bucket = host.substr(0, s3);
    if (region)
        *region = std::move(parsedRegion);
    return true;
}

void validateS3VirtualHostPart(std::string_view value, const char* name,
                               std::string_view allowed)
{
    if (value.empty() || !std::isalnum(static_cast<unsigned char>(value.front())) ||
        !std::isalnum(static_cast<unsigned char>(value.back())) ||
        value.find_first_not_of(allowed) != std::string_view::npos) {
        throw std::invalid_argument(std::string("invalid S3 ") + name);
    }
}

std::string trimTrailingPathSlashes(std::string url)
{
    const auto query = url.find('?');
    const auto pathEnd = query == std::string::npos ? url.size() : query;
    auto trimmedEnd = pathEnd;
    while (trimmedEnd > 0 && url[trimmedEnd - 1] == '/') {
        --trimmedEnd;
    }
    if (trimmedEnd != pathEnd) {
        url.erase(trimmedEnd, pathEnd - trimmedEnd);
    }
    return url;
}

int parseBaseScaleSelector(std::string_view fragment)
{
    constexpr std::string_view key = "vc-base-scale";
    bool found = false;
    int level = 0;

    while (!fragment.empty()) {
        const auto separator = fragment.find('&');
        const auto item = fragment.substr(0, separator);
        fragment = separator == std::string_view::npos
            ? std::string_view{}
            : fragment.substr(separator + 1);

        const auto equals = item.find('=');
        if (equals == std::string_view::npos || item.substr(0, equals) != key) {
            throw std::invalid_argument(
                "unsupported remote volume selector '" + std::string(item) + "'");
        }
        if (found) {
            throw std::invalid_argument("duplicate remote volume selector 'vc-base-scale'");
        }
        found = true;

        const auto value = item.substr(equals + 1);
        if (value.empty()) {
            throw std::invalid_argument("remote volume selector vc-base-scale requires an integer");
        }
        int parsed = 0;
        const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
            throw std::invalid_argument(
                "remote volume selector vc-base-scale must be an integer from 0 through " +
                std::to_string(kMaxRemoteVolumeBaseScale));
        }
        if (parsed < 0 || parsed > kMaxRemoteVolumeBaseScale) {
            throw std::invalid_argument(
                "remote volume selector vc-base-scale must be from 0 through " +
                std::to_string(kMaxRemoteVolumeBaseScale));
        }
        level = parsed;
    }

    if (!found) {
        throw std::invalid_argument("remote volume selector fragment is empty");
    }
    return level;
}

} // namespace

ResolvedUrl resolveRemoteUrl(const std::string& input)
{
    // URI fragments are client-side selectors and are never part of an HTTP
    // request. This also protects callers that resolve a locator directly
    // instead of going through parseRemoteVolumeSpec().
    const auto fragment = input.find('#');
    const std::string requestInput = input.substr(0, fragment);

    // Check for s3:// or s3+REGION:// prefix
    if (requestInput.rfind("s3://", 0) == 0) {
        // s3://bucket/key — default region us-east-1
        std::string rest = requestInput.substr(5);  // after "s3://"
        auto slash = rest.find('/');
        std::string bucket = (slash != std::string::npos) ? rest.substr(0, slash) : rest;
        std::string key = (slash != std::string::npos) ? rest.substr(slash + 1) : "";

        validateS3VirtualHostPart(bucket, "bucket", "abcdefghijklmnopqrstuvwxyz0123456789.-");

        std::string region = "us-east-1";
        std::string httpsUrl = "https://" + bucket + ".s3." + region + ".amazonaws.com";
        if (!key.empty()) {
            httpsUrl += "/" + key;
        }

        return ResolvedUrl{httpsUrl, region, true};
    }

    if (requestInput.rfind("s3+", 0) == 0) {
        // s3+REGION://bucket/key
        auto schemeEnd = requestInput.find("://");
        if (schemeEnd == std::string::npos) {
            // Malformed — treat as plain URL
            return ResolvedUrl{requestInput, {}, false};
        }

        std::string region = requestInput.substr(3, schemeEnd - 3);  // between "s3+" and "://"
        std::string rest = requestInput.substr(schemeEnd + 3);

        auto slash = rest.find('/');
        std::string bucket = (slash != std::string::npos) ? rest.substr(0, slash) : rest;
        std::string key = (slash != std::string::npos) ? rest.substr(slash + 1) : "";

        validateS3VirtualHostPart(region, "region", "abcdefghijklmnopqrstuvwxyz0123456789-");
        validateS3VirtualHostPart(bucket, "bucket", "abcdefghijklmnopqrstuvwxyz0123456789.-");

        std::string httpsUrl = "https://" + bucket + ".s3." + region + ".amazonaws.com";
        if (!key.empty()) {
            httpsUrl += "/" + key;
        }

        return ResolvedUrl{httpsUrl, region, true};
    }

    // Check if this is an S3 HTTPS URL by hostname pattern
    // e.g. https://bucket.s3.region.amazonaws.com/key
    //   or https://bucket.s3.amazonaws.com/key (us-east-1 default)
    if (requestInput.rfind("https://", 0) == 0 ||
        requestInput.rfind("http://", 0) == 0) {
        rejectHttpUserinfo(requestInput);
    }
    if (requestInput.rfind("https://", 0) == 0) {
        const auto host = httpAuthority(requestInput);
        std::string region;
        if (host && parseS3HttpsHost(*host, nullptr, &region))
            return ResolvedUrl{requestInput, std::move(region), true};
    }

    // HTTP/HTTPS — pass through
    return ResolvedUrl{requestInput, {}, false};
}

bool isPublicOpenDataLocation(const std::string& input)
{
    const auto fragment = input.find('#');
    const auto source = input.substr(0, fragment);
    if (source.rfind("s3://vesuvius-challenge-open-data/", 0) == 0 ||
        source == "s3://vesuvius-challenge-open-data") {
        return true;
    }
    const auto endpoint = resolveRemoteUrl(source).httpsUrl;
    const auto host = httpAuthority(endpoint);
    std::string bucket;
    return host && parseS3HttpsHost(*host, &bucket, nullptr) &&
        bucket == "vesuvius-challenge-open-data";
}

bool hasCredentialLikeRemoteQuery(const std::string& input)
{
    const auto queryStart = input.find('?');
    if (queryStart == std::string::npos)
        return false;
    const auto fragment = input.find('#', queryStart + 1);
    std::string_view query(
        input.data() + queryStart + 1,
        (fragment == std::string::npos ? input.size() : fragment) -
            queryStart - 1);
    while (!query.empty()) {
        const auto separator = query.find('&');
        const auto item = query.substr(0, separator);
        query = separator == std::string_view::npos
            ? std::string_view{}
            : query.substr(separator + 1);
        const auto equals = item.find('=');
        const auto key = decodedQueryKey(item.substr(0, equals));
        if (key == "authorization" || key == "awsaccesskeyid" ||
            key == "api-key" || key == "api_key" || key == "apikey" ||
            key == "access-key" || key == "access_key" ||
            key == "credential" || key == "signature" || key == "sig" ||
            key.find("token") != std::string::npos ||
            key.find("secret") != std::string::npos ||
            key.find("password") != std::string::npos ||
            key.ends_with("-credential") || key.ends_with("_credential") ||
            key.ends_with("-signature") || key.ends_with("_signature")) {
            return true;
        }
    }
    return false;
}

RemoteVolumeSpec parseRemoteVolumeSpec(const std::string& input)
{
    const auto fragmentPos = input.find('#');
    const std::string sourceInput = fragmentPos == std::string::npos
        ? input
        : input.substr(0, fragmentPos);
    const int baseScaleLevel = fragmentPos == std::string::npos
        ? 0
        : parseBaseScaleSelector(std::string_view(input).substr(fragmentPos + 1));

    auto resolved = resolveRemoteUrl(sourceInput);
    // Normalize the path without touching byte-significant query values.
    std::string sourceUrl = trimTrailingPathSlashes(std::move(resolved.httpsUrl));

    RemoteVolumeSpec spec;
    spec.sourceUrl = std::move(sourceUrl);
    spec.baseScaleLevel = baseScaleLevel;
    spec.hasBaseScaleSelector = fragmentPos != std::string::npos;
    spec.portableLocator = spec.sourceUrl;
    if (baseScaleLevel > 0) {
        spec.portableLocator += "#vc-base-scale=" + std::to_string(baseScaleLevel);
    }
    spec.awsRegion = std::move(resolved.awsRegion);
    spec.useAwsSigv4 = resolved.useAwsSigv4;
    return spec;
}

std::string joinRemoteUrlPath(const std::string& baseUrl, const std::string& childPath)
{
    const auto queryPos = baseUrl.find('?');
    std::string path = queryPos == std::string::npos
        ? baseUrl
        : baseUrl.substr(0, queryPos);
    const std::string query = queryPos == std::string::npos
        ? std::string{}
        : baseUrl.substr(queryPos);

    while (!path.empty() && path.back() == '/') {
        path.pop_back();
    }
    std::size_t childStart = 0;
    while (childStart < childPath.size() && childPath[childStart] == '/') {
        ++childStart;
    }
    if (childStart < childPath.size()) {
        path.push_back('/');
        path.append(childPath, childStart, std::string::npos);
    }
    return path + query;
}

std::string canonicalRemoteObjectLocation(const std::string& input)
{
    const auto suffix = input.find_first_of("?#");
    const std::string source = input.substr(0, suffix);
    if (source.rfind("s3://", 0) == 0 || source.rfind("s3+", 0) == 0) {
        const auto schemeEnd = source.find("://");
        const auto rest = source.substr(schemeEnd + 3);
        const auto slash = rest.find('/');
        const auto bucket = rest.substr(0, slash);
        const auto key = slash == std::string::npos ? std::string{} : rest.substr(slash + 1);
        return "s3://" + bucket + (key.empty() ? std::string{} : "/" + key);
    }
    if (source.rfind("https://", 0) == 0 || source.rfind("http://", 0) == 0) {
        rejectHttpUserinfo(source);
        const auto schemeEnd = source.find("://");
        const auto hostStart = schemeEnd + 3;
        const auto slash = source.find('/', hostStart);
        const auto host = httpAuthority(source);
        std::string bucket;
        if (host && parseS3HttpsHost(*host, &bucket, nullptr)) {
            const auto key = slash == std::string::npos ? std::string{} : source.substr(slash + 1);
            return "s3://" + bucket + (key.empty() ? std::string{} : "/" + key);
        }
    }
    return source;
}

}  // namespace vc
