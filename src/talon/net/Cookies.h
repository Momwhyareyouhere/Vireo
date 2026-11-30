#pragma once

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "talon/net/URL.h"

namespace talon::net {

struct Cookie {
    std::string name, value;
    std::string domain;     // lowercase, no leading dot
    std::string path = "/";
    bool hostOnly = true;   // no Domain attribute: only this exact host
    bool secure = false;    // only sent over https
    bool httpOnly = false;
    bool persistent = false; // has Expires/Max-Age; otherwise ends with the session
    std::chrono::system_clock::time_point expires;
};

// Cookies as in RFC 6265: stores Set-Cookie headers and produces the Cookie
// header for a request. Safe to use from several loading threads.
class CookieJar {
public:
    using Clock = std::chrono::system_clock;

    // Stores one Set-Cookie header value received from `url`.
    void store(const URL& url, std::string_view setCookie, Clock::time_point now = Clock::now());

    // The Cookie header value for a request to `url` ("" if none).
    std::string header(const URL& url, Clock::time_point now = Clock::now()) const;

    std::vector<Cookie> cookies() const;
    size_t size() const;
    void clear();

    // Persistent, unexpired cookies as text (one per line), and back.
    std::string serialize(Clock::time_point now = Clock::now()) const;
    void deserialize(std::string_view text, Clock::time_point now = Clock::now());

private:
    mutable std::mutex m_mutex;
    std::vector<Cookie> m_cookies;
};

// Parses an HTTP date ("Sun, 06 Nov 1994 08:49:37 GMT" and older variants).
std::optional<CookieJar::Clock::time_point> parseHttpDate(std::string_view text);

} // namespace talon::net
