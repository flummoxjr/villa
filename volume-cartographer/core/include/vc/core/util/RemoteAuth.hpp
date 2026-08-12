#pragma once

#include "vc/core/util/RemoteUrl.hpp"

#include <string>

#include <utils/http_fetch.hpp>

namespace vc {

// AWS credentials used by remote HTTP/S3-backed volume and scroll workflows.
using HttpAuth = utils::AwsAuth;

inline HttpAuth loadAwsCredentials(const std::string& profile = "default")
{
    return utils::AwsAuth::load(profile);
}

struct RemoteAccessPolicy {
    HttpAuth auth;
    bool forceAnonymous = false;
};

// Shared credential policy for every C++ S3/HTTP reader. Public Vesuvius Open
// Data is anonymous even if a caller supplied stale credentials; other S3
// endpoints retain the normal explicit-then-ambient credential chain.
inline RemoteAccessPolicy remoteAccessPolicy(
    const ResolvedUrl& endpoint, const HttpAuth& explicitAuth = {})
{
    RemoteAccessPolicy policy;
    policy.forceAnonymous = isPublicOpenDataLocation(endpoint.httpsUrl);
    if (policy.forceAnonymous)
        return policy;
    // HttpClient enables SigV4 when aws_auth is populated. Never forward even
    // explicitly supplied AWS credentials unless URL resolution positively
    // identified an HTTPS S3 endpoint.
    if (!endpoint.useAwsSigv4)
        return policy;
    policy.auth = explicitAuth;
    if (policy.auth.empty())
        policy.auth = loadAwsCredentials();
    if (policy.auth.region.empty())
        policy.auth.region = endpoint.awsRegion;
    return policy;
}

} // namespace vc
