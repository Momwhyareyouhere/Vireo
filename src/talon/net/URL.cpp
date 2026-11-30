#include "talon/net/URL.h"

#include <charconv>
#include <vector>

namespace talon::net {

namespace {

bool isAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
char toLower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c; }

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = toLower(c);
    return out;
}

bool isSpecialScheme(std::string_view scheme)
{
    return scheme == "http" || scheme == "https" || scheme == "file" || scheme == "ws" || scheme == "wss"
        || scheme == "ftp";
}

int hexValue(char c)
{
    if (isDigit(c))
        return c - '0';
    c = toLower(c);
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

// Strips leading/trailing C0 controls and spaces, and removes tabs/newlines.
std::string cleanInput(std::string_view input)
{
    while (!input.empty() && static_cast<unsigned char>(input.front()) <= 0x20)
        input.remove_prefix(1);
    while (!input.empty() && static_cast<unsigned char>(input.back()) <= 0x20)
        input.remove_suffix(1);
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        if (c != '\t' && c != '\n' && c != '\r')
            out += c;
    }
    return out;
}

// Returns the length of the scheme if `input` starts with "scheme:".
size_t schemeLength(std::string_view input)
{
    if (input.empty() || !isAlpha(input[0]))
        return 0;
    for (size_t i = 1; i < input.size(); ++i) {
        char c = input[i];
        if (c == ':')
            return i;
        if (!isAlpha(c) && !isDigit(c) && c != '+' && c != '-' && c != '.')
            return 0;
    }
    return 0;
}

// Percent-encodes bytes that may not appear raw in a URL.
std::string encode(std::string_view s)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        auto c = static_cast<unsigned char>(ch);
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == '<' || c == '>' || c == '`') {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0xF];
        } else {
            out += ch;
        }
    }
    return out;
}

bool isSingleDot(std::string_view s) { return s == "." || lowercase(s) == "%2e"; }
bool isDoubleDot(std::string_view s)
{
    std::string l = lowercase(s);
    return l == ".." || l == ".%2e" || l == "%2e." || l == "%2e%2e";
}

// Resolves "." and ".." segments. `path` must start with '/'.
std::string normalizePath(std::string_view path)
{
    std::vector<std::string_view> segments;
    size_t start = 1;
    for (;;) {
        size_t end = path.find('/', start);
        bool last = end == std::string_view::npos;
        std::string_view segment = path.substr(start, last ? std::string_view::npos : end - start);

        if (isDoubleDot(segment)) {
            if (!segments.empty())
                segments.pop_back();
            if (last)
                segments.push_back("");
        } else if (isSingleDot(segment)) {
            if (last)
                segments.push_back("");
        } else {
            segments.push_back(segment);
        }

        if (last)
            break;
        start = end + 1;
    }

    std::string out;
    for (auto segment : segments) {
        out += '/';
        out += segment;
    }
    return out.empty() ? "/" : out;
}

struct Parts {
    std::string_view path;
    std::optional<std::string_view> query;
    std::optional<std::string_view> fragment;
};

Parts splitParts(std::string_view s)
{
    Parts parts;
    if (size_t hash = s.find('#'); hash != std::string_view::npos) {
        parts.fragment = s.substr(hash + 1);
        s = s.substr(0, hash);
    }
    if (size_t question = s.find('?'); question != std::string_view::npos) {
        parts.query = s.substr(question + 1);
        s = s.substr(0, question);
    }
    parts.path = s;
    return parts;
}

std::optional<std::string> encodeOptional(std::optional<std::string_view> s)
{
    if (!s)
        return std::nullopt;
    return encode(*s);
}

std::string backslashesToSlashes(std::string_view s)
{
    std::string out(s);
    for (char& c : out) {
        if (c == '\\')
            c = '/';
    }
    return out;
}

} // namespace

struct URLParser {
    // Parses "host[:port][/path][?query][#fragment]" for special schemes.
    static std::optional<URL> parseAuthorityAndRest(URL url, std::string_view rest)
    {
        size_t end = rest.find_first_of("/\\?#");
        std::string_view authority = rest.substr(0, end);
        std::string_view remainder = end == std::string_view::npos ? std::string_view {} : rest.substr(end);

        if (size_t at = authority.rfind('@'); at != std::string_view::npos)
            authority = authority.substr(at + 1); // drop "user:password@"

        std::string_view host = authority;
        std::string_view port;
        if (authority.starts_with('[')) {
            size_t close = authority.find(']');
            if (close == std::string_view::npos)
                return std::nullopt;
            host = authority.substr(0, close + 1);
            std::string_view after = authority.substr(close + 1);
            if (!after.empty()) {
                if (after[0] != ':')
                    return std::nullopt;
                port = after.substr(1);
            }
        } else if (size_t colon = authority.rfind(':'); colon != std::string_view::npos) {
            host = authority.substr(0, colon);
            port = authority.substr(colon + 1);
        }

        if (host.empty() && url.m_scheme != "file")
            return std::nullopt;

        url.m_host = lowercase(percentDecode(host));
        if (!url.m_host.starts_with('[')) {
            for (char c : url.m_host) {
                if (static_cast<unsigned char>(c) <= 0x20 || std::string_view("#%/:<>?@[\\]^|").find(c) != std::string_view::npos)
                    return std::nullopt;
            }
        }

        if (!port.empty()) {
            unsigned value = 0;
            auto [ptr, ec] = std::from_chars(port.data(), port.data() + port.size(), value);
            if (ec != std::errc() || ptr != port.data() + port.size() || value > 65535)
                return std::nullopt;
            if (value != URL::defaultPort(url.m_scheme))
                url.m_port = static_cast<uint16_t>(value);
        }

        Parts parts = splitParts(remainder);
        std::string path = backslashesToSlashes(parts.path);
        url.m_path = normalizePath(path.empty() ? "/" : encode(path));
        url.m_query = encodeOptional(parts.query);
        url.m_fragment = encodeOptional(parts.fragment);
        return url;
    }

    static std::optional<URL> parse(std::string_view rawInput, const URL* base)
    {
        std::string input = cleanInput(rawInput);
        std::string_view in = input;
        URL url;

        if (size_t length = schemeLength(in); length > 0) {
            url.m_scheme = lowercase(in.substr(0, length));
            std::string_view rest = in.substr(length + 1);

            if (!isSpecialScheme(url.m_scheme)) {
                Parts parts = splitParts(rest);
                url.m_opaquePath = true;
                url.m_path = encode(parts.path);
                url.m_query = encodeOptional(parts.query);
                url.m_fragment = encodeOptional(parts.fragment);
                return url;
            }

            if (url.m_scheme == "file") {
                if (rest.starts_with("//"))
                    return parseAuthorityAndRest(std::move(url), rest.substr(2));
                // "file:/home/x" has no authority
                return parseAuthorityAndRest(std::move(url), rest);
            }

            while (!rest.empty() && (rest.front() == '/' || rest.front() == '\\'))
                rest.remove_prefix(1);
            return parseAuthorityAndRest(std::move(url), rest);
        }

        // Relative URL: everything missing comes from the base.
        if (!base)
            return std::nullopt;
        if (base->m_opaquePath) {
            if (!in.starts_with('#'))
                return std::nullopt;
            URL result = *base;
            result.m_fragment = encode(in.substr(1));
            return result;
        }

        url.m_scheme = base->m_scheme;
        if (in.starts_with("//") || in.starts_with("\\\\"))
            return parseAuthorityAndRest(std::move(url), in.substr(2));

        url.m_host = base->m_host;
        url.m_port = base->m_port;

        Parts parts = splitParts(in);
        url.m_fragment = encodeOptional(parts.fragment);

        if (parts.path.empty()) {
            url.m_path = base->m_path;
            url.m_query = parts.query ? encodeOptional(parts.query) : base->m_query;
            return url;
        }

        std::string path = backslashesToSlashes(parts.path);
        if (!path.starts_with('/'))
            path = base->m_path.substr(0, base->m_path.rfind('/') + 1) + path;
        url.m_path = normalizePath(encode(path));
        url.m_query = encodeOptional(parts.query);
        return url;
    }
};

std::optional<URL> URL::parse(std::string_view input, const URL* base)
{
    return URLParser::parse(input, base);
}

std::optional<uint16_t> URL::defaultPort(std::string_view scheme)
{
    if (scheme == "http" || scheme == "ws")
        return 80;
    if (scheme == "https" || scheme == "wss")
        return 443;
    if (scheme == "ftp")
        return 21;
    return std::nullopt;
}

uint16_t URL::port() const
{
    if (m_port)
        return *m_port;
    return defaultPort(m_scheme).value_or(0);
}

std::string URL::serialize(bool includeFragment) const
{
    std::string out = m_scheme + ":";
    if (!m_opaquePath) {
        out += "//";
        out += hostAndPort();
    }
    out += pathAndQuery();
    if (includeFragment && m_fragment)
        out += "#" + *m_fragment;
    return out;
}

std::string URL::pathAndQuery() const
{
    if (m_query)
        return m_path + "?" + *m_query;
    return m_path;
}

std::string URL::hostAndPort() const
{
    if (m_port)
        return m_host + ":" + std::to_string(*m_port);
    return m_host;
}

std::string URL::hostForConnecting() const
{
    if (m_host.size() >= 2 && m_host.front() == '[' && m_host.back() == ']')
        return m_host.substr(1, m_host.size() - 2);
    return m_host;
}

std::string percentDecode(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            int hi = hexValue(text[i + 1]);
            int lo = hexValue(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>(hi * 16 + lo);
                i += 2;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

} // namespace talon::net
