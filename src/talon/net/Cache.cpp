#include "talon/net/Cache.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <fstream>
#include <sstream>
#include <vector>

#include <openssl/evp.h>

#include "talon/net/Cookies.h"

namespace talon::net {

namespace {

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
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

std::vector<std::string> commaList(std::string_view value)
{
    std::vector<std::string> out;
    while (!value.empty()) {
        size_t comma = value.find(',');
        std::string item = lowercase(trim(value.substr(0, comma)));
        if (!item.empty())
            out.push_back(std::move(item));
        value = comma == std::string_view::npos ? std::string_view {} : value.substr(comma + 1);
    }
    return out;
}

std::optional<int64_t> seconds(std::string_view text)
{
    int64_t n = 0;
    text = trim(text);
    if (text.size() >= 2 && text.front() == '"')
        text = text.substr(1, text.size() - 2);
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), n);
    if (error != std::errc() || n < 0)
        return std::nullopt;
    return n;
}

std::optional<int64_t> dateHeader(const Response& r, std::string_view name)
{
    const std::string* value = r.headers.get(name);
    if (!value)
        return std::nullopt;
    auto time = parseHttpDate(*value);
    if (!time)
        return std::nullopt;
    return std::chrono::duration_cast<std::chrono::seconds>(time->time_since_epoch()).count();
}

// Headers that describe the transfer, not the content: not stored.
bool transferHeader(std::string_view name)
{
    std::string n = lowercase(name);
    return n == "set-cookie" || n == "content-encoding" || n == "transfer-encoding" || n == "content-length" || n == "connection"
        || n == "keep-alive" || n == "age";
}

std::string hexSha256(std::string_view text)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned length = 0;
    EVP_Digest(text.data(), text.size(), digest, &length, EVP_sha256(), nullptr);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (unsigned i = 0; i < length; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 15];
    }
    return out;
}

struct Stored {
    Response response;
    int64_t storedAt = 0;
    int64_t lifetime = 0;
};

std::optional<Stored> readEntry(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string data = buffer.str();
    std::string_view rest = data;
    auto line = [&]() -> std::optional<std::string_view> {
        size_t end = rest.find('\n');
        if (end == std::string_view::npos)
            return std::nullopt;
        std::string_view l = rest.substr(0, end);
        rest.remove_prefix(end + 1);
        return l;
    };
    auto magic = line(), url = line(), storedAt = line(), lifetime = line(), status = line();
    if (!magic || *magic != "VIREO-CACHE 1" || !url || !storedAt || !lifetime || !status)
        return std::nullopt;
    Stored s;
    auto parsedUrl = URL::parse(*url);
    if (!parsedUrl)
        return std::nullopt;
    s.response.url = *parsedUrl;
    s.storedAt = seconds(*storedAt).value_or(0);
    s.lifetime = seconds(*lifetime).value_or(0);
    size_t space = status->find(' ');
    s.response.status = static_cast<int>(seconds(status->substr(0, space)).value_or(0));
    s.response.reason = space == std::string_view::npos ? std::string() : std::string(status->substr(space + 1));
    for (;;) {
        auto header = line();
        if (!header)
            return std::nullopt;
        if (header->empty())
            break;
        size_t colon = header->find(':');
        if (colon != std::string_view::npos)
            s.response.headers.add(std::string(header->substr(0, colon)), std::string(trim(header->substr(colon + 1))));
    }
    s.response.body = std::string(rest);
    return s;
}

} // namespace

std::optional<int64_t> freshnessLifetime(const Response& r)
{
    if (r.status != 200 || r.diverted)
        return std::nullopt;
    if (const std::string* vary = r.headers.get("Vary")) {
        for (const std::string& v : commaList(*vary)) {
            if (v != "accept-encoding")
                return std::nullopt; // the response depends on request headers we don't key on
        }
    }
    std::optional<int64_t> maxAge;
    bool noCache = false;
    if (const std::string* cc = r.headers.get("Cache-Control")) {
        for (const std::string& directive : commaList(*cc)) {
            if (directive == "no-store")
                return std::nullopt;
            if (directive == "no-cache")
                noCache = true;
            else if (directive.starts_with("max-age="))
                maxAge = seconds(std::string_view(directive).substr(8));
        }
    }
    bool validators = r.headers.get("ETag") || r.headers.get("Last-Modified");
    int64_t lifetime = 0;
    if (noCache) {
        lifetime = 0;
    } else if (maxAge) {
        lifetime = *maxAge;
    } else if (r.headers.get("Expires")) {
        auto expires = dateHeader(r, "Expires"), date = dateHeader(r, "Date");
        lifetime = expires && date ? std::max<int64_t>(0, *expires - *date) : 0; // a bad date means expired
    } else if (auto modified = dateHeader(r, "Last-Modified")) {
        auto date = dateHeader(r, "Date");
        if (date && *date > *modified)
            lifetime = std::min<int64_t>((*date - *modified) / 10, 86400);
    }
    if (lifetime == 0 && !validators)
        return std::nullopt; // nothing to gain from storing it
    return lifetime;
}

HttpCache::HttpCache(std::filesystem::path dir, uint64_t maxBytes) : m_dir(std::move(dir)), m_maxBytes(maxBytes) {}

std::filesystem::path HttpCache::pathFor(const URL& url) const { return m_dir / hexSha256(url.serialize(false)); }

std::optional<HttpCache::Entry> HttpCache::lookup(const URL& url, int64_t now) const
{
    if (m_maxBytes == 0)
        return std::nullopt;
    std::filesystem::path path = pathFor(url);
    auto stored = readEntry(path);
    if (!stored || stored->response.url.serialize(false) != url.serialize(false))
        return std::nullopt;
    std::error_code error;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), error); // recently used
    Entry entry;
    entry.fresh = now - stored->storedAt < stored->lifetime;
    entry.response = std::move(stored->response);
    entry.response.url = url;
    return entry;
}

void HttpCache::write(const std::filesystem::path& path, const Response& r, int64_t storedAt)
{
    auto lifetime = freshnessLifetime(r).value_or(0);
    // Age from the server (a proxy's copy) counts against the lifetime.
    if (const std::string* age = r.headers.get("Age"))
        lifetime = std::max<int64_t>(0, lifetime - seconds(*age).value_or(0));
    std::string out = "VIREO-CACHE 1\n" + r.url.serialize(false) + "\n" + std::to_string(storedAt) + "\n" + std::to_string(lifetime) + "\n"
        + std::to_string(r.status) + " " + r.reason + "\n";
    for (const auto& h : r.headers.all()) {
        if (!transferHeader(h.name))
            out += h.name + ": " + h.value + "\n";
    }
    out += "\n";
    out += r.body;

    std::error_code error;
    std::filesystem::create_directories(m_dir, error);
    static std::atomic<uint64_t> counter { 0 };
    std::filesystem::path temp = path.string() + ".tmp" + std::to_string(counter++);
    {
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        if (!file)
            return;
        file << out;
        if (!file)
            return;
    }
    uint64_t old = std::filesystem::exists(path, error) ? std::filesystem::file_size(path, error) : 0;
    std::filesystem::rename(temp, path, error); // readers see the old or the new file, never half of one
    if (error) {
        std::filesystem::remove(temp, error);
        return;
    }
    if (m_size)
        *m_size = *m_size - std::min(*m_size, old) + out.size();
}

void HttpCache::store(const Response& response, int64_t now)
{
    if (m_maxBytes == 0 || !freshnessLifetime(response) || response.body.size() > m_maxBytes / 8)
        return;
    std::lock_guard lock(m_mutex);
    if (!m_size)
        scanSize();
    write(pathFor(response.url), response, now);
    evictIfNeeded();
}

std::optional<Response> HttpCache::revalidated(const URL& url, const Response& notModified, int64_t now)
{
    std::lock_guard lock(m_mutex);
    auto stored = readEntry(pathFor(url));
    if (!stored)
        return std::nullopt;
    // Headers in the 304 replace the stored ones (RFC 9111 4.3.4).
    Response updated = std::move(stored->response);
    Headers merged;
    for (const auto& h : updated.headers.all()) {
        if (!notModified.headers.get(h.name))
            merged.add(h.name, h.value);
    }
    for (const auto& h : notModified.headers.all()) {
        if (!transferHeader(h.name))
            merged.add(h.name, h.value);
    }
    updated.headers = std::move(merged);
    updated.url = url;
    if (!m_size)
        scanSize();
    if (freshnessLifetime(updated))
        write(pathFor(url), updated, now);
    return updated;
}

void HttpCache::addValidators(const Response& cached, Headers& headers)
{
    if (const std::string* etag = cached.headers.get("ETag"))
        headers.add("If-None-Match", *etag);
    if (const std::string* modified = cached.headers.get("Last-Modified"))
        headers.add("If-Modified-Since", *modified);
}

void HttpCache::scanSize() const
{
    uint64_t total = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(m_dir, error)) {
        if (entry.is_regular_file(error))
            total += entry.file_size(error);
    }
    m_size = total;
}

void HttpCache::evictIfNeeded()
{
    if (!m_size || *m_size <= m_maxBytes)
        return;
    struct File {
        std::filesystem::path path;
        std::filesystem::file_time_type used;
        uint64_t size;
    };
    std::vector<File> files;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(m_dir, error)) {
        if (entry.is_regular_file(error))
            files.push_back({ entry.path(), entry.last_write_time(error), entry.file_size(error) });
    }
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.used < b.used; });
    uint64_t target = m_maxBytes / 10 * 9; // some room, so this doesn't run on every store
    for (const File& f : files) {
        if (*m_size <= target)
            break;
        if (std::filesystem::remove(f.path, error))
            *m_size -= std::min(*m_size, f.size);
    }
}

void HttpCache::clear()
{
    std::lock_guard lock(m_mutex);
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(m_dir, error))
        std::filesystem::remove(entry.path(), error);
    m_size = 0;
}

uint64_t HttpCache::size() const
{
    std::lock_guard lock(m_mutex);
    if (!m_size)
        scanSize();
    return *m_size;
}

} // namespace talon::net
