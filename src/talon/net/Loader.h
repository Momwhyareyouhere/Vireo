#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <expected>
#include <stop_token>
#include <string>
#include <vector>

#include "talon/net/Http.h"
#include "talon/net/URL.h"

namespace talon::net {

class CookieJar;
class HttpCache;

// Takes a response body as it arrives instead of keeping it in memory
// (downloads). Only offered final http(s) responses with a 2xx status.
class BodySink {
public:
    virtual ~BodySink() = default;
    // `head` has the status and headers (no body). True to take the body.
    virtual bool wants(const Response& head) = 0;
    // Decoded body bytes; false cancels the transfer. `total` is the
    // Content-Length when it's known and the body isn't compressed.
    virtual bool write(std::string_view data, uint64_t received, std::optional<uint64_t> total) = 0;
};

struct LoadOptions {
    int maxRedirects = 10;
    std::chrono::milliseconds timeout { 15000 };
    std::string userAgent = "Mozilla/5.0 (X11; Linux x86_64) Vireo/0.1 Talon/0.1";
    std::stop_token stop;          // request_stop() on its source cancels loading
    CookieJar* cookies = nullptr;  // sends and stores cookies when set
    BodySink* sink = nullptr;      // may take over the final response's body
    HttpCache* cache = nullptr;    // GET responses come from / go to it when set
    bool revalidate = false;       // ask the server even if the cached copy is fresh (reload)
};

// Loads an http:, https:, file: or data: URL, following redirects.
std::expected<Response, std::string> load(const URL& url, const LoadOptions& options = {});

// Same, for a request with a method and body (e.g. a form POST). After a
// 301/302/303 redirect the browser switches to GET, as browsers do.
std::expected<Response, std::string> load(const Request& request, const LoadOptions& options = {});

// Loads several URLs at once on up to `parallel` threads. Results are in the
// same order as `urls`.
std::vector<std::expected<Response, std::string>> loadAll(const std::vector<URL>& urls, const LoadOptions& options = {}, size_t parallel = 8);

} // namespace talon::net
