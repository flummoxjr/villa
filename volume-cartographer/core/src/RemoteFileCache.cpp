#include "vc/core/util/RemoteFileCache.hpp"
#include "vc/core/util/RemoteUrl.hpp"

#include "utils/http_fetch.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace vc::core::util
{
namespace
{

constexpr int kSidecarVersion = 3;
constexpr std::string_view kSidecarSuffix = ".vc-remote-file.json";
constexpr std::string_view kQueryIdentityPrefix = "__vc_query_sha256_";

constexpr std::uint32_t rotateRight(std::uint32_t value, unsigned shift)
{
    return (value >> shift) | (value << (32U - shift));
}

// A stable cryptographic digest keeps signed query bytes out of filenames and
// sidecars without allowing distinct object versions to share an entry.
std::string sha256Hex(std::string_view input)
{
    static constexpr std::array<std::uint32_t, 64> roundConstants{
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
        0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
        0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
        0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
        0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
        0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
        0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
        0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
        0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
        0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
        0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
        0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
        0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
        0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
    };
    std::array<std::uint32_t, 8> state{
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
    };

    std::vector<std::uint8_t> bytes(input.begin(), input.end());
    const auto bitLength = static_cast<std::uint64_t>(bytes.size()) * 8U;
    bytes.push_back(0x80U);
    while (bytes.size() % 64U != 56U)
        bytes.push_back(0U);
    for (int shift = 56; shift >= 0; shift -= 8)
        bytes.push_back(static_cast<std::uint8_t>(bitLength >> shift));

    for (std::size_t block = 0; block < bytes.size(); block += 64U) {
        std::array<std::uint32_t, 64> words{};
        for (std::size_t index = 0; index < 16U; ++index) {
            const auto offset = block + index * 4U;
            words[index] =
                (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
                (static_cast<std::uint32_t>(bytes[offset + 1]) << 16U) |
                (static_cast<std::uint32_t>(bytes[offset + 2]) << 8U) |
                static_cast<std::uint32_t>(bytes[offset + 3]);
        }
        for (std::size_t index = 16U; index < words.size(); ++index) {
            const auto value15 = words[index - 15U];
            const auto value2 = words[index - 2U];
            const auto sigma0 = rotateRight(value15, 7U) ^
                rotateRight(value15, 18U) ^ (value15 >> 3U);
            const auto sigma1 = rotateRight(value2, 17U) ^
                rotateRight(value2, 19U) ^ (value2 >> 10U);
            words[index] = words[index - 16U] + sigma0 +
                words[index - 7U] + sigma1;
        }

        auto a = state[0];
        auto b = state[1];
        auto c = state[2];
        auto d = state[3];
        auto e = state[4];
        auto f = state[5];
        auto g = state[6];
        auto h = state[7];
        for (std::size_t index = 0; index < words.size(); ++index) {
            const auto sum1 = rotateRight(e, 6U) ^ rotateRight(e, 11U) ^
                rotateRight(e, 25U);
            const auto choose = (e & f) ^ (~e & g);
            const auto temporary1 = h + sum1 + choose +
                roundConstants[index] + words[index];
            const auto sum0 = rotateRight(a, 2U) ^ rotateRight(a, 13U) ^
                rotateRight(a, 22U);
            const auto majority = (a & b) ^ (a & c) ^ (b & c);
            const auto temporary2 = sum0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + temporary1;
            d = c;
            c = b;
            b = a;
            a = temporary1 + temporary2;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }

    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (const auto word : state)
        output << std::setw(8) << word;
    return output.str();
}

std::optional<std::string> queryDigest(std::string_view location)
{
    const auto fragment = location.find('#');
    const auto request = location.substr(0, fragment);
    const auto query = request.find('?');
    if (query == std::string_view::npos)
        return std::nullopt;
    return sha256Hex(request.substr(query + 1));
}

std::string fragmentFreeLocation(std::string_view location)
{
    return std::string(location.substr(0, location.find('#')));
}

std::filesystem::path isolateQueryVariant(
    std::filesystem::path path, std::string_view sourceLocation)
{
    const auto digest = queryDigest(sourceLocation);
    if (!digest)
        return path;
    const auto directory = std::string(kQueryIdentityPrefix) + *digest;
    if (path.parent_path().filename() == directory)
        return path;
    return path.parent_path() / directory / path.filename();
}

struct InFlight {
    std::condition_variable finished;
    bool done = false;
    std::exception_ptr error;
};

std::mutex gInFlightMutex;
std::unordered_map<std::string, std::shared_ptr<InFlight>> gInFlight;
std::atomic<std::uint64_t> gTemporarySerial{0};

std::filesystem::path sidecarPath(const std::filesystem::path& payload)
{
    return std::filesystem::path(payload.string() + std::string(kSidecarSuffix));
}

std::filesystem::path checkedDestination(
    const RemoteFileCacheOptions& options,
    std::string_view sourceLocation = {})
{
    if (options.cacheRoot.empty())
        throw std::invalid_argument("remote file cache root is required");
    if (options.destination.empty() || options.destination.is_absolute()) {
        throw std::invalid_argument("remote file cache destination must be a non-empty relative path");
    }
    auto relative = options.destination.lexically_normal();
    if (relative.empty() || *relative.begin() == "..")
        throw std::invalid_argument("remote file cache destination escapes cache root");
    relative = isolateQueryVariant(std::move(relative), sourceLocation);

    const auto root = std::filesystem::absolute(options.cacheRoot).lexically_normal();
    const auto payload = (root / relative).lexically_normal();
    auto mismatch = std::mismatch(root.begin(), root.end(), payload.begin(), payload.end());
    if (mismatch.first != root.end())
        throw std::invalid_argument("remote file cache destination escapes cache root");
    return payload;
}

bool validCacheHit(const std::filesystem::path& payload, std::string_view source, RemoteFileCacheAccounting accounting)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(payload, ec) || ec)
        return false;
    const auto sidecar = sidecarPath(payload);
    if (!std::filesystem::is_regular_file(sidecar, ec) || ec)
        return false;
    try {
        std::ifstream input(sidecar);
        const auto metadata = nlohmann::json::parse(input);
        if (metadata.value("version", 0) != kSidecarVersion || metadata.value("source", std::string{}) != source ||
            metadata.value("accounting", std::string{}) != (accounting == RemoteFileCacheAccounting::Managed ? "managed" : "unmanaged") ||
            !metadata.contains("size") || !metadata.at("size").is_number_unsigned()) {
            return false;
        }
        return std::filesystem::file_size(payload) == metadata.at("size").get<std::uintmax_t>();
    } catch (...) {
        return false;
    }
}

void renameReplacing(const std::filesystem::path& source, const std::filesystem::path& destination)
{
    std::error_code ec;
    std::filesystem::rename(source, destination, ec);
    if (!ec)
        return;
    // std::filesystem::rename does not replace an existing file on Windows.
    std::filesystem::remove(destination, ec);
    ec.clear();
    std::filesystem::rename(source, destination, ec);
    if (ec)
        throw std::filesystem::filesystem_error("cannot publish remote cache file", source, destination, ec);
}

std::filesystem::path writeTemporarySidecar(
    const std::filesystem::path& payload, const std::filesystem::path& temporaryPayload, std::string_view source, RemoteFileCacheAccounting accounting)
{
    const auto sidecar = sidecarPath(payload);
    const auto tmp = std::filesystem::path(sidecar.string() + ".tmp-" + std::to_string(gTemporarySerial.fetch_add(1)));
    const nlohmann::json metadata{
        {"version", kSidecarVersion},
        {"source", source},
        {"size", std::filesystem::file_size(temporaryPayload)},
        {"accounting", accounting == RemoteFileCacheAccounting::Managed ? "managed" : "unmanaged"},
    };
    {
        std::ofstream output(tmp, std::ios::binary | std::ios::trunc);
        if (!output)
            throw std::runtime_error("cannot create remote cache sidecar: " + tmp.string());
        output << metadata.dump(2);
        output.close();
        if (!output)
            throw std::runtime_error("cannot write remote cache sidecar: " + tmp.string());
    }
    return tmp;
}

std::optional<vc::render::PersistentZarrCacheBudget::ReadPin> readPinFor(const std::filesystem::path& payload, RemoteFileCacheAccounting accounting)
{
    if (accounting != RemoteFileCacheAccounting::Managed)
        return std::nullopt;
    const auto budget = vc::render::PersistentZarrCacheBudget::findForPath(payload);
    if (!budget)
        return std::nullopt;
    return budget->pinRead(payload);
}

RemoteFileCacheResult makeResult(const std::filesystem::path& payload, const std::string& normalized, bool cacheHit, RemoteFileCacheAccounting accounting)
{
    return {payload, normalized, cacheHit, readPinFor(payload, accounting)};
}

struct RemoteClientDetails {
    utils::HttpClient::Config config;
    bool isS3 = false;
    bool credentialsLoaded = false;
    std::string region;
};

RemoteClientDetails makeRemoteClientDetails(
    const vc::ResolvedUrl& endpoint,
    const vc::HttpAuth& explicitAuth)
{
    RemoteClientDetails details;
    details.config.transfer_timeout = std::chrono::seconds{60};
    details.config.connect_timeout = std::chrono::seconds{10};
    details.config.max_retries = 2;
    const auto policy = vc::remoteAccessPolicy(endpoint, explicitAuth);
    details.config.aws_auth = policy.auth;
    details.isS3 = endpoint.useAwsSigv4;
    details.credentialsLoaded = !details.config.aws_auth.empty();
    details.region = details.config.aws_auth.region;
    return details;
}

std::string fetchFailureMessage(const std::string& sourceLocation, const vc::ResolvedUrl& endpoint, const RemoteClientDetails& details, const utils::HttpResponse& response)
{
    std::string message = "failed to fetch remote file source=" + redactedRemoteLocation(sourceLocation) +
                          " request_url=" + redactedRemoteLocation(endpoint.httpsUrl);
    message += response.status_code > 0 ? " HTTP " + std::to_string(response.status_code) : " no_http_response";
    if (response.content_length > 0)
        message += " content_length=" + std::to_string(response.content_length);
    message += " received_bytes=" + std::to_string(response.body.size());
    if (details.isS3) {
        message += " s3_region=" + (details.region.empty() ? std::string{"<unset>"} : details.region);
        message += " aws_sigv4_credentials=" + std::string(details.credentialsLoaded ? "loaded" : "missing");
    }
    if (details.isS3) {
        message += " hint=\"Verify bucket/key, region, AWS login, and s3:GetObject permissions.\"";
    }
    return message;
}

void defaultFetch(const std::string& sourceLocation, const std::filesystem::path& temporaryPath, const vc::HttpAuth& explicitAuth)
{
    const auto endpoint = vc::resolveRemoteUrl(sourceLocation);
    auto details = makeRemoteClientDetails(endpoint, explicitAuth);
    utils::HttpClient client(std::move(details.config));
    const auto response = client.get(endpoint.httpsUrl);
    if (!response.ok())
        throw std::runtime_error(fetchFailureMessage(sourceLocation, endpoint, details, response));
    std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
    if (!output)
        throw std::runtime_error("cannot create remote cache temporary file");
    if (!response.body.empty()) {
        output.write(reinterpret_cast<const char*>(response.body.data()), static_cast<std::streamsize>(response.body.size()));
    }
    output.close();
    if (!output)
        throw std::runtime_error("cannot write remote cache temporary file");
}

}  // namespace

std::string normalizeRemoteFileLocation(const std::string& sourceLocation)
{
    auto endpoint = vc::resolveRemoteUrl(sourceLocation).httpsUrl;
    const auto query = endpoint.find('?');
    const auto pathEnd = query == std::string::npos ? endpoint.size() : query;
    auto trimmedEnd = pathEnd;
    while (trimmedEnd > 0 && endpoint[trimmedEnd - 1] == '/')
        --trimmedEnd;
    if (trimmedEnd != pathEnd)
        endpoint.erase(trimmedEnd, pathEnd - trimmedEnd);
    return endpoint;
}

std::string redactedRemoteLocation(std::string_view location)
{
    std::string redacted = fragmentFreeLocation(location);
    const auto schemeEnd = redacted.find("://");
    if (schemeEnd != std::string::npos) {
        const auto authorityStart = schemeEnd + 3;
        const auto authorityEnd = redacted.find_first_of("/?", authorityStart);
        const auto at = redacted.find('@', authorityStart);
        if (at != std::string::npos &&
            (authorityEnd == std::string::npos || at < authorityEnd)) {
            redacted.replace(authorityStart, at - authorityStart,
                             "<redacted>");
        }
    }
    const auto query = redacted.find('?');
    if (query != std::string::npos)
        redacted.replace(query, std::string::npos, "?<redacted>");
    return redacted;
}

std::string remoteFileCacheSource(std::string_view sourceLocation)
{
    const auto suffix = sourceLocation.find_first_of("?#");
    auto source = std::string(sourceLocation.substr(0, suffix));
    while (!source.empty() && source.back() == '/')
        source.pop_back();
    if (source.empty())
        throw std::invalid_argument("remote file cache source is empty");
    const auto schemeEnd = source.find("://");
    if (schemeEnd != std::string::npos) {
        const auto authorityStart = schemeEnd + 3;
        const auto authorityEnd = source.find('/', authorityStart);
        const auto at = source.find('@', authorityStart);
        if (at != std::string::npos &&
            (authorityEnd == std::string::npos || at < authorityEnd)) {
            throw std::invalid_argument(
                "remote URL credentials in userinfo are not supported");
        }
    }
    return source;
}

namespace {

std::string remoteFileCacheIdentity(std::string_view sourceLocation)
{
    auto identity = remoteFileCacheSource(sourceLocation);
    if (const auto digest = queryDigest(sourceLocation))
        identity += "?vc-query-sha256=" + *digest;
    return identity;
}

} // namespace

std::filesystem::path remoteFileCachePath(std::string_view sourceLocation)
{
    const auto source = remoteFileCacheSource(sourceLocation);
    const auto schemeEnd = source.find("://");
    if (schemeEnd == std::string::npos || schemeEnd == 0)
        throw std::invalid_argument("remote file cache source requires a URL scheme");

    auto validComponent = [](std::string_view component) {
        if (component.empty() || component == "." || component == "..")
            return false;
        return std::none_of(component.begin(), component.end(), [](unsigned char ch) {
            return ch < 0x20 || ch == 0x7f || ch == '<' || ch == '>' ||
                   ch == ':' || ch == '"' || ch == '\\' || ch == '|' ||
                   ch == '?' || ch == '*';
        });
    };
    const auto scheme = std::string_view(source).substr(0, schemeEnd);
    if (!std::all_of(scheme.begin(), scheme.end(), [](unsigned char ch) {
            return std::isalnum(ch) || ch == '+' || ch == '-' || ch == '.';
        }) || !validComponent(scheme)) {
        throw std::invalid_argument("remote file cache source has an invalid scheme");
    }
    const auto authorityStart = schemeEnd + 3;
    const auto pathStart = source.find('/', authorityStart);
    const auto authority = std::string_view(source).substr(
        authorityStart,
        pathStart == std::string::npos ? std::string::npos : pathStart - authorityStart);
    if (!validComponent(authority))
        throw std::invalid_argument("remote file cache source has an invalid authority");

    std::filesystem::path result = "remote_sources";
    result /= scheme;
    result /= authority;
    if (pathStart == std::string::npos || pathStart + 1 == source.size())
        throw std::invalid_argument("remote file cache source requires an object path");
    std::string_view remaining(source.data() + pathStart + 1,
                               source.size() - pathStart - 1);
    while (!remaining.empty()) {
        const auto slash = remaining.find('/');
        const auto component = remaining.substr(0, slash);
        if (!validComponent(component))
            throw std::invalid_argument("remote file cache source has an invalid path component");
        result /= component;
        if (slash == std::string_view::npos)
            break;
        remaining.remove_prefix(slash + 1);
    }
    return isolateQueryVariant(std::move(result), sourceLocation);
}

RemoteFileCacheResult cacheRemoteFile(const std::string& sourceLocation, const RemoteFileCacheOptions& options)
{
    const auto requestLocation = fragmentFreeLocation(sourceLocation);
    const auto normalized = normalizeRemoteFileLocation(requestLocation);
    const auto payload = checkedDestination(options, requestLocation);
    const auto source = remoteFileCacheIdentity(requestLocation);
    if (options.policy == RemoteFileCachePolicy::CacheFirst && validCacheHit(payload, source, options.accounting)) {
        return makeResult(payload, normalized, true, options.accounting);
    }

    const std::string flightKey = payload.string() + '\n' + source;
    std::shared_ptr<InFlight> flight;
    bool owner = false;
    {
        std::lock_guard lock(gInFlightMutex);
        if (options.policy == RemoteFileCachePolicy::CacheFirst && validCacheHit(payload, source, options.accounting)) {
            return makeResult(payload, normalized, true, options.accounting);
        }
        auto [it, inserted] = gInFlight.try_emplace(flightKey, std::make_shared<InFlight>());
        flight = it->second;
        owner = inserted;
    }
    if (!owner) {
        std::unique_lock lock(gInFlightMutex);
        flight->finished.wait(lock, [&] { return flight->done; });
        if (flight->error)
            std::rethrow_exception(flight->error);
        if (!validCacheHit(payload, source, options.accounting))
            throw std::runtime_error("remote file cache publication did not produce a valid entry");
        return makeResult(payload, normalized, true, options.accounting);
    }

    std::exception_ptr error;
    try {
        std::filesystem::create_directories(payload.parent_path());
        const auto tmp = std::filesystem::path(payload.string() + ".tmp-" + std::to_string(gTemporarySerial.fetch_add(1)));
        std::filesystem::path temporarySidecar;
        const auto sidecar = sidecarPath(payload);
        const auto backupSuffix = ".backup-" + std::to_string(gTemporarySerial.fetch_add(1));
        const auto payloadBackup = std::filesystem::path(payload.string() + backupSuffix);
        const auto sidecarBackup = std::filesystem::path(sidecar.string() + backupSuffix);
        bool payloadBackedUp = false;
        bool sidecarBackedUp = false;
        std::optional<vc::render::PersistentZarrCacheBudget::WriteReservation> reservation;
        try {
            if (options.fetcher)
                options.fetcher(requestLocation, tmp);
            else
                defaultFetch(requestLocation, tmp, options.auth);
            if (!std::filesystem::is_regular_file(tmp))
                throw std::runtime_error("remote file fetcher did not create its temporary file");
            temporarySidecar = writeTemporarySidecar(payload, tmp, source, options.accounting);
            if (options.accounting == RemoteFileCacheAccounting::Managed) {
                if (const auto budget = vc::render::PersistentZarrCacheBudget::findForPath(payload)) {
                    auto reserved = budget->reserveWrite(payload, std::filesystem::file_size(tmp));
                    if (!reserved)
                        throw std::runtime_error("remote file cache budget rejected the managed payload");
                    reservation.emplace(std::move(reserved));
                }
            }

            std::error_code ec;
            if (std::filesystem::is_regular_file(payload, ec) && !ec) {
                std::filesystem::rename(payload, payloadBackup);
                payloadBackedUp = true;
            }
            ec.clear();
            if (std::filesystem::is_regular_file(sidecar, ec) && !ec) {
                std::filesystem::rename(sidecar, sidecarBackup);
                sidecarBackedUp = true;
            }
            renameReplacing(tmp, payload);
            renameReplacing(temporarySidecar, sidecar);
            std::filesystem::remove(payloadBackup, ec);
            std::filesystem::remove(sidecarBackup, ec);
            if (reservation)
                reservation->commit();
        } catch (...) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            if (!temporarySidecar.empty())
                std::filesystem::remove(temporarySidecar, ec);
            if (payloadBackedUp) {
                std::filesystem::remove(payload, ec);
                std::filesystem::rename(payloadBackup, payload, ec);
            }
            if (sidecarBackedUp) {
                std::filesystem::remove(sidecar, ec);
                std::filesystem::rename(sidecarBackup, sidecar, ec);
            }
            if (reservation)
                reservation->cancel();
            throw;
        }
    } catch (...) {
        error = std::current_exception();
    }

    {
        std::lock_guard lock(gInFlightMutex);
        flight->error = error;
        flight->done = true;
        gInFlight.erase(flightKey);
    }
    flight->finished.notify_all();
    if (error)
        std::rethrow_exception(error);
    return makeResult(payload, normalized, false, options.accounting);
}

void invalidateRemoteFileCacheEntryImpl(
    const RemoteFileCacheOptions& options, std::string_view sourceLocation)
{
    const auto payload = checkedDestination(
        options, fragmentFreeLocation(sourceLocation));
    std::optional<vc::render::PersistentZarrCacheBudget::WriteReservation> reservation;
    if (options.accounting == RemoteFileCacheAccounting::Managed) {
        if (const auto budget = vc::render::PersistentZarrCacheBudget::findForPath(payload)) {
            auto reserved = budget->reserveWrite(payload, 0);
            if (reserved)
                reservation.emplace(std::move(reserved));
        }
    }
    std::error_code ec;
    std::filesystem::remove(payload, ec);
    std::filesystem::remove(sidecarPath(payload), ec);
    if (reservation)
        reservation->commit();
}

void invalidateRemoteFileCacheEntry(const RemoteFileCacheOptions& options)
{
    invalidateRemoteFileCacheEntryImpl(options, {});
}

void invalidateRemoteFileCacheEntry(
    const std::string& sourceLocation, const RemoteFileCacheOptions& options)
{
    invalidateRemoteFileCacheEntryImpl(options, sourceLocation);
}

}  // namespace vc::core::util
