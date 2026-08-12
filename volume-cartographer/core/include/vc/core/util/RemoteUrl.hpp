#pragma once

#include <optional>
#include <string>

namespace vc {

struct ResolvedUrl {
    std::string httpsUrl;      // resolved HTTPS URL
    std::string awsRegion;     // empty if not S3
    bool useAwsSigv4 = false;  // true if s3:// and credentials detected
};

// Resolve s3://bucket/key -> https://... with optional SigV4 flag.
// Supports s3://bucket/key (defaults to us-east-1) and
// s3+REGION://bucket/key (explicit region).
// Passes through HTTP(S) URLs after stripping client-side fragments. URL
// userinfo is rejected. Only HTTPS S3 endpoints are eligible for SigV4.
ResolvedUrl resolveRemoteUrl(const std::string& input);

// Public Vesuvius Challenge Open Data is always read anonymously so stale
// ambient AWS credentials cannot break otherwise public workflows.
bool isPublicOpenDataLocation(const std::string& input);

// Detect query-field names commonly used to carry credentials or signatures.
// Values are never decoded or returned. This is intended for durable/public
// API boundaries that cannot safely persist an ephemeral signed locator.
bool hasCredentialLikeRemoteQuery(const std::string& input);

inline constexpr int kMaxRemoteVolumeBaseScale = 5;

// A remote volume has two deliberately separate identities:
//
// * sourceUrl is the fragment-free URL used for network requests.
// * portableLocator includes the canonical client-side selector, when any,
//   and is used when persisting or handing the view to another VC process.
//
// Network locators normalize trailing path separators without modifying query
// bytes. Client-only selectors are never present in sourceUrl.
struct RemoteVolumeSpec {
    std::string sourceUrl;
    std::string portableLocator;
    int baseScaleLevel = 0;
    bool hasBaseScaleSelector = false;
    std::string awsRegion;
    bool useAwsSigv4 = false;
};

// Parse #vc-base-scale=N before URL/S3 resolution. Unknown, duplicate, or
// malformed selectors throw std::invalid_argument. N is restricted to 0..5;
// zero canonicalizes to a selector-free portable locator.
RemoteVolumeSpec parseRemoteVolumeSpec(const std::string& input);

// Append a child object path before an existing query string. The query bytes
// are preserved exactly (no decoding, reordering, or re-encoding).
std::string joinRemoteUrlPath(const std::string& baseUrl, const std::string& childPath);

// Stable object identity for matching equivalent S3 and HTTPS spellings.
// Query strings and client-side fragments are excluded from identity; callers
// retain the original locator for fetching and provenance.
std::string canonicalRemoteObjectLocation(const std::string& input);

}  // namespace vc
