#pragma once

#include "vc/core/util/RemoteAuth.hpp"
#include "vc/core/util/RemoteUrl.hpp"
#include "vc/core/render/PersistentZarrCacheBudget.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace vc::core::util
{

enum class RemoteFileCachePolicy {
    CacheFirst,
    Refresh,
};

enum class RemoteFileCacheAccounting {
    Unmanaged,
    Managed,
};

using RemoteFileFetcher = std::function<void(const std::string& sourceLocation, const std::filesystem::path& temporaryPath)>;

struct RemoteFileCacheOptions {
    std::filesystem::path cacheRoot;
    std::filesystem::path destination;
    RemoteFileCachePolicy policy = RemoteFileCachePolicy::CacheFirst;
    RemoteFileCacheAccounting accounting = RemoteFileCacheAccounting::Unmanaged;
    vc::HttpAuth auth;
    RemoteFileFetcher fetcher;
};

struct RemoteFileCacheResult {
    std::filesystem::path path;
    std::string normalizedEndpoint;
    bool cacheHit = false;
    std::optional<vc::render::PersistentZarrCacheBudget::ReadPin> readPin;
};

[[nodiscard]] std::string normalizeRemoteFileLocation(const std::string& sourceLocation);
[[nodiscard]] std::string redactedRemoteLocation(std::string_view location);
// Return the query/fragment-free source location used for provenance.
[[nodiscard]] std::string remoteFileCacheSource(std::string_view sourceLocation);
// Mirror a remote source below remote_sources/<scheme>/<authority>/<path>.
// Query-bearing variants receive a SHA-256 identity directory; raw query
// bytes are never persisted. Unsafe components and URL userinfo are rejected.
[[nodiscard]] std::filesystem::path remoteFileCachePath(std::string_view sourceLocation);

[[nodiscard]] RemoteFileCacheResult cacheRemoteFile(const std::string& sourceLocation, const RemoteFileCacheOptions& options);

void invalidateRemoteFileCacheEntry(const RemoteFileCacheOptions& options);
// Invalidate the exact query-isolated entry created for sourceLocation.
void invalidateRemoteFileCacheEntry(
    const std::string& sourceLocation, const RemoteFileCacheOptions& options);

}  // namespace vc::core::util
