#pragma once

#include <chrono>
#include <expected>
#include <string>

#include "talon/net/Http.h"
#include "talon/net/URL.h"

namespace talon::net {

struct LoadOptions {
    int maxRedirects = 10;
    std::chrono::milliseconds timeout { 15000 };
    std::string userAgent = "Mozilla/5.0 (X11; Linux x86_64) Vireo/0.1 Talon/0.1";
};

// Loads an http:, https: or file: URL, following redirects.
std::expected<Response, std::string> load(const URL& url, const LoadOptions& options = {});

} // namespace talon::net
