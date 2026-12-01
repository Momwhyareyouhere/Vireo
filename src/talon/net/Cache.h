#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>

#include "talon/net/Http.h"

namespace talon::net {

// How long a response may be used without asking the server again, in
// seconds (RFC 9111 4.2.1): Cache-Control max-age, else Expires - Date,
// else 10% of the time since Last-Modified (at most a day). 0 for
// "no-cache" (store, but always revalidate); nullopt if it mustn't be
// stored at all (no-store, Vary on request headers, not a 200).
std::optional<int64_t> freshnessLifetime(const Response& response);

// A disk cache of GET responses ($XDG_CACHE_HOME/vireo/http), shared by
// every load and thread. Bodies are stored decoded. When it grows past
// `maxBytes`, the least recently used entries go.
class HttpCache {
public:
    HttpCache(std::filesystem::path dir, uint64_t maxBytes);

    struct Entry {
        Response response;
        bool fresh = false; // usable as is; otherwise revalidate first
    };
    std::optional<Entry> lookup(const URL& url, int64_t now) const;

    // Stores a response if the rules allow; `now` is when it arrived.
    void store(const Response& response, int64_t now);

    // A 304 Not Modified for a cached entry: refreshes its headers and
    // returns the updated response.
    std::optional<Response> revalidated(const URL& url, const Response& notModified, int64_t now);

    void clear();
    uint64_t size() const; // bytes on disk

    // Conditional request headers for revalidating `cached`.
    static void addValidators(const Response& cached, Headers& headers);

private:
    std::filesystem::path pathFor(const URL& url) const;
    void write(const std::filesystem::path& path, const Response& response, int64_t storedAt);
    void evictIfNeeded();
    void scanSize() const;

    std::filesystem::path m_dir;
    uint64_t m_maxBytes;
    mutable std::mutex m_mutex;
    mutable std::optional<uint64_t> m_size; // bytes on disk, counted on first use
};

} // namespace talon::net
