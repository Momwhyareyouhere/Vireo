#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "talon/net/URL.h"

namespace talon::net {

struct Header {
    std::string name;
    std::string value;
};

class Headers {
public:
    void add(std::string name, std::string value) { m_headers.push_back({ std::move(name), std::move(value) }); }

    // Case-insensitive lookup; returns the first match.
    const std::string* get(std::string_view name) const;
    // Every value of a header that can repeat (Set-Cookie).
    std::vector<std::string> getAll(std::string_view name) const;
    const std::vector<Header>& all() const { return m_headers; }

private:
    std::vector<Header> m_headers;
};

// What to fetch: GET by default, or e.g. a POST with a form body.
struct Request {
    URL url;
    std::string method = "GET";
    std::string body;
    Headers headers; // extra request headers: Content-Type, Origin, Referer...
};

struct Response {
    URL url;                  // final URL, after redirects
    int status = 0;
    std::string reason;
    Headers headers;
    std::string body;         // decoded: no chunking, no gzip
    bool diverted = false;    // the body went to a LoadOptions::sink instead

    std::string mimeType() const; // "text/html" (lowercase, no parameters)
    std::string charset() const;  // from Content-Type, or ""
    bool isRedirect() const { return status == 301 || status == 302 || status == 303 || status == 307 || status == 308; }
};

// Parses a complete raw HTTP/1.x response (status line, headers, body) and
// decodes the body (chunked transfer encoding, gzip/deflate).
std::expected<Response, std::string> parseHttpResponse(std::string_view raw, bool isHeadRequest = false);

// Returns nullopt if the chunked body is malformed or incomplete.
std::optional<std::string> decodeChunked(std::string_view body);

// Decompresses a "gzip" or "deflate" body.
std::optional<std::string> decompress(std::string_view data, std::string_view encoding);

} // namespace talon::net
