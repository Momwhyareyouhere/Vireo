#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace talon::net {

// A parsed URL, modeled on the WHATWG URL Standard (simplified: no IDNA,
// no IPv4 number normalization, userinfo is dropped).
class URL {
public:
    URL() = default;

    // Parses `input`, resolving it against `base` if it is relative.
    // Returns nullopt for invalid URLs.
    static std::optional<URL> parse(std::string_view input, const URL* base = nullptr);

    const std::string& scheme() const { return m_scheme; }
    const std::string& host() const { return m_host; }         // IPv6 hosts keep their [brackets]
    const std::string& path() const { return m_path; }
    const std::optional<std::string>& query() const { return m_query; }
    const std::optional<std::string>& fragment() const { return m_fragment; }

    // The port to connect to: the explicit one, or the scheme's default.
    uint16_t port() const;

    std::string serialize(bool includeFragment = true) const;
    std::string pathAndQuery() const;      // for the HTTP request line
    std::string hostAndPort() const;       // for the HTTP Host header
    std::string hostForConnecting() const; // host without IPv6 brackets

    void setFragment(std::optional<std::string> fragment) { m_fragment = std::move(fragment); }

    static std::optional<uint16_t> defaultPort(std::string_view scheme);

private:
    std::string m_scheme;
    std::string m_host;
    std::optional<uint16_t> m_port; // only set when it differs from the default
    std::string m_path;
    std::optional<std::string> m_query;
    std::optional<std::string> m_fragment;
    bool m_opaquePath = false; // mailto:, data:, javascript: ...

    friend struct URLParser;
};

std::string percentDecode(std::string_view text);

} // namespace talon::net
