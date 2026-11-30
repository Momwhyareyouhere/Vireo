#include "talon/net/Cookies.h"

#include <algorithm>
#include <charconv>
#include <ctime>
#include <optional>
#include <sstream>

namespace talon::net {

namespace {

constexpr size_t kMaxCookieSize = 4096;
constexpr size_t kMaxCookies = 3000;

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}

bool isIpAddress(std::string_view host)
{
    return host.starts_with('[') || host.find_first_not_of("0123456789.") == std::string_view::npos;
}

// host is domain, or a subdomain of it.
bool domainMatches(std::string_view host, std::string_view domain)
{
    if (host == domain)
        return true;
    return !isIpAddress(host) && host.size() > domain.size() && host.ends_with(domain)
        && host[host.size() - domain.size() - 1] == '.';
}

// The cookie path's default: the request path up to its last '/'.
std::string defaultPath(const URL& url)
{
    const std::string& path = url.path();
    size_t slash = path.rfind('/');
    if (path.empty() || path[0] != '/' || slash == 0 || slash == std::string::npos)
        return "/";
    return path.substr(0, slash);
}

bool pathMatches(std::string_view requestPath, std::string_view cookiePath)
{
    if (requestPath == cookiePath)
        return true;
    if (!requestPath.starts_with(cookiePath))
        return false;
    return cookiePath.ends_with('/') || requestPath[cookiePath.size()] == '/';
}

} // namespace

std::optional<CookieJar::Clock::time_point> parseHttpDate(std::string_view text)
{
    // Be lenient, like browsers: find day, month name, year and hh:mm:ss
    // anywhere in the string.
    static const char* months[] = { "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec" };
    int day = -1, month = -1, year = -1, hour = -1, minute = -1, second = -1;
    std::string lower = lowercase(text);
    size_t pos = 0;
    while (pos < lower.size()) {
        size_t start = lower.find_first_not_of(" \t,-", pos);
        if (start == std::string::npos)
            break;
        size_t end = lower.find_first_of(" \t,-", start);
        std::string_view token = std::string_view(lower).substr(start, end == std::string::npos ? std::string::npos : end - start);
        pos = end == std::string::npos ? lower.size() : end;

        if (hour < 0 && token.find(':') != std::string_view::npos) {
            int h = 0, m = 0, s = 0;
            auto r1 = std::from_chars(token.data(), token.data() + token.size(), h);
            if (r1.ec == std::errc() && *r1.ptr == ':') {
                auto r2 = std::from_chars(r1.ptr + 1, token.data() + token.size(), m);
                if (r2.ec == std::errc() && r2.ptr < token.data() + token.size() && *r2.ptr == ':')
                    std::from_chars(r2.ptr + 1, token.data() + token.size(), s);
                hour = h;
                minute = m;
                second = s;
            }
            continue;
        }
        if (month < 0 && token.size() >= 3) {
            for (int i = 0; i < 12; ++i) {
                if (token.substr(0, 3) == months[i])
                    month = i;
            }
            if (month >= 0)
                continue;
        }
        int n = 0;
        auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), n);
        if (ec != std::errc())
            continue;
        size_t digits = static_cast<size_t>(ptr - token.data());
        if (day < 0 && digits <= 2 && n >= 1 && n <= 31)
            day = n;
        else if (year < 0 && digits >= 2)
            year = digits == 2 ? (n < 70 ? 2000 + n : 1900 + n) : n;
    }
    if (day < 0 || month < 0 || year < 1601 || hour < 0 || hour > 23 || minute > 59 || second > 59)
        return std::nullopt;

    std::tm tm {};
    tm.tm_year = year - 1900;
    tm.tm_mon = month;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    return CookieJar::Clock::from_time_t(timegm(&tm));
}

void CookieJar::store(const URL& url, std::string_view setCookie, Clock::time_point now)
{
    if (setCookie.size() > kMaxCookieSize)
        return;
    std::string host = lowercase(url.hostForConnecting());

    // name=value; Attribute; Attribute=value; ...
    size_t semicolon = setCookie.find(';');
    std::string_view pair = trim(setCookie.substr(0, semicolon));
    size_t equals = pair.find('=');
    if (equals == std::string_view::npos || trim(pair.substr(0, equals)).empty())
        return; // nameless cookies are ignored
    Cookie cookie;
    cookie.name = std::string(trim(pair.substr(0, equals)));
    cookie.value = std::string(trim(pair.substr(equals + 1)));
    cookie.domain = host;
    cookie.path = defaultPath(url);

    std::optional<Clock::time_point> expires, maxAgeExpiry;
    std::string_view attributes = semicolon == std::string_view::npos ? std::string_view {} : setCookie.substr(semicolon + 1);
    while (!attributes.empty()) {
        size_t next = attributes.find(';');
        std::string_view attribute = trim(attributes.substr(0, next));
        attributes = next == std::string_view::npos ? std::string_view {} : attributes.substr(next + 1);
        size_t eq = attribute.find('=');
        std::string name = lowercase(trim(attribute.substr(0, eq)));
        std::string_view value = eq == std::string_view::npos ? std::string_view {} : trim(attribute.substr(eq + 1));

        if (name == "expires") {
            expires = parseHttpDate(value);
        } else if (name == "max-age") {
            long long seconds = 0;
            auto [ptr, ec] = std::from_chars(value.data() + (value.starts_with('+') ? 1 : 0), value.data() + value.size(), seconds);
            if (ec == std::errc() && ptr == value.data() + value.size())
                maxAgeExpiry = seconds <= 0 ? Clock::time_point::min() : now + std::chrono::seconds(seconds);
        } else if (name == "domain") {
            std::string domain = lowercase(value);
            while (domain.starts_with('.'))
                domain.erase(0, 1);
            if (!domain.empty()) {
                // A cookie may only be set for the host itself or a parent
                // domain, and never for a bare top-level domain like "com".
                if (!domainMatches(host, domain) || domain.find('.') == std::string::npos)
                    return;
                cookie.domain = domain;
                cookie.hostOnly = false;
            }
        } else if (name == "path") {
            if (value.starts_with('/'))
                cookie.path = std::string(value);
        } else if (name == "secure") {
            cookie.secure = true;
        } else if (name == "httponly") {
            cookie.httpOnly = true;
        }
    }
    // Only secure origins may set Secure cookies.
    if (cookie.secure && url.scheme() != "https")
        return;

    if (maxAgeExpiry) { // Max-Age wins over Expires
        cookie.persistent = true;
        cookie.expires = *maxAgeExpiry;
    } else if (expires) {
        cookie.persistent = true;
        cookie.expires = *expires;
    }

    std::lock_guard lock(m_mutex);
    std::erase_if(m_cookies, [&](const Cookie& c) {
        return c.name == cookie.name && c.domain == cookie.domain && c.path == cookie.path;
    });
    if (cookie.persistent && cookie.expires <= now)
        return; // an expiry in the past deletes the cookie
    if (m_cookies.size() >= kMaxCookies)
        m_cookies.erase(m_cookies.begin()); // the oldest goes
    m_cookies.push_back(std::move(cookie));
}

std::string CookieJar::header(const URL& url, Clock::time_point now) const
{
    std::string host = lowercase(url.hostForConnecting());
    bool secure = url.scheme() == "https";
    std::vector<const Cookie*> matching;
    std::lock_guard lock(m_mutex);
    for (const Cookie& c : m_cookies) {
        if (c.persistent && c.expires <= now)
            continue;
        if (c.secure && !secure)
            continue;
        if (c.hostOnly ? host != c.domain : !domainMatches(host, c.domain))
            continue;
        if (!pathMatches(url.path(), c.path))
            continue;
        matching.push_back(&c);
    }
    // More specific paths first.
    std::stable_sort(matching.begin(), matching.end(), [](const Cookie* a, const Cookie* b) { return a->path.size() > b->path.size(); });
    std::string out;
    for (const Cookie* c : matching) {
        if (!out.empty())
            out += "; ";
        out += c->name + "=" + c->value;
    }
    return out;
}

std::vector<Cookie> CookieJar::cookies() const
{
    std::lock_guard lock(m_mutex);
    return m_cookies;
}

size_t CookieJar::size() const
{
    std::lock_guard lock(m_mutex);
    return m_cookies.size();
}

void CookieJar::clear()
{
    std::lock_guard lock(m_mutex);
    m_cookies.clear();
}

std::string CookieJar::serialize(Clock::time_point now) const
{
    std::ostringstream out;
    std::lock_guard lock(m_mutex);
    for (const Cookie& c : m_cookies) {
        if (!c.persistent || c.expires <= now)
            continue;
        out << c.domain << '\t' << c.hostOnly << '\t' << c.path << '\t' << c.secure << '\t' << c.httpOnly << '\t'
            << Clock::to_time_t(c.expires) << '\t' << c.name << '\t' << c.value << '\n';
    }
    return out.str();
}

void CookieJar::deserialize(std::string_view text, Clock::time_point now)
{
    std::istringstream lines { std::string(text) };
    std::lock_guard lock(m_mutex);
    for (std::string line; std::getline(lines, line);) {
        std::vector<std::string> fields;
        std::istringstream parts(line);
        for (std::string field; std::getline(parts, field, '\t');)
            fields.push_back(field);
        if (fields.size() != 8)
            continue;
        Cookie c;
        c.domain = fields[0];
        c.hostOnly = fields[1] == "1";
        c.path = fields[2];
        c.secure = fields[3] == "1";
        c.httpOnly = fields[4] == "1";
        long long seconds = 0;
        std::from_chars(fields[5].data(), fields[5].data() + fields[5].size(), seconds);
        c.expires = Clock::from_time_t(static_cast<std::time_t>(seconds));
        c.persistent = true;
        c.name = fields[6];
        c.value = fields[7];
        if (c.expires > now && !c.name.empty())
            m_cookies.push_back(std::move(c));
    }
}

} // namespace talon::net
