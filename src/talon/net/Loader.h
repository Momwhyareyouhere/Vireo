#pragma once

#include <chrono>
#include <expected>
#include <stop_token>
#include <string>
#include <vector>

#include "talon/net/Http.h"
#include "talon/net/URL.h"

namespace talon::net {

struct LoadOptions {
    int maxRedirects = 10;
    std::chrono::milliseconds timeout { 15000 };
    std::string userAgent = "Mozilla/5.0 (X11; Linux x86_64) Vireo/0.1 Talon/0.1";
    std::stop_token stop; // request_stop() on its source cancels loading
};

// Loads an http:, https: or file: URL, following redirects.
std::expected<Response, std::string> load(const URL& url, const LoadOptions& options = {});

// Loads several URLs at once on up to `parallel` threads. Results are in the
// same order as `urls`.
std::vector<std::expected<Response, std::string>> loadAll(const std::vector<URL>& urls, const LoadOptions& options = {}, size_t parallel = 8);

} // namespace talon::net
