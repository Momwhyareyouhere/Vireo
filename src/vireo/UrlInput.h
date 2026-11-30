#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "talon/net/URL.h"

namespace vireo {

// Turns what a user typed into a URL:
//   "https://a.com/x"  -> as is
//   "./page.html"      -> file:///full/path/page.html (if the file exists)
//   "example.com"      -> https://example.com/
//   "how do kestrels"  -> a web search (DuckDuckGo's no-JavaScript HTML version)
inline std::optional<talon::net::URL> urlFromUserInput(const std::string& rawInput,
                                                        std::string_view searchUrl = "https://html.duckduckgo.com/html/?q=%s")
{
    std::string input = rawInput;
    while (!input.empty() && input.back() == ' ')
        input.pop_back();
    while (!input.empty() && input.front() == ' ')
        input.erase(0, 1);
    if (input.empty())
        return std::nullopt;

    if (input.find("://") != std::string::npos || input.starts_with("about:") || input.starts_with("file:"))
        return talon::net::URL::parse(input);

    std::error_code error;
    if (std::filesystem::exists(input, error)) {
        auto path = std::filesystem::absolute(input, error).lexically_normal();
        return talon::net::URL::parse("file://" + path.string());
    }

    bool looksLikeHost = input.find(' ') == std::string::npos
        && (input.find('.') != std::string::npos || input.starts_with("localhost"));
    if (looksLikeHost)
        return talon::net::URL::parse("https://" + input);

    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string query;
    for (unsigned char c : input) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
            query += static_cast<char>(c);
        else if (c == ' ')
            query += '+';
        else {
            query += '%';
            query += kHex[c >> 4];
            query += kHex[c & 0xF];
        }
    }
    std::string url(searchUrl);
    if (size_t slot = url.find("%s"); slot != std::string::npos)
        url.replace(slot, 2, query);
    else
        url += query;
    return talon::net::URL::parse(url);
}

} // namespace vireo
