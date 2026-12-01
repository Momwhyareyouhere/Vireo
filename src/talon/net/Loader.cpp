#include "talon/net/Loader.h"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <optional>
#include <mutex>
#include <thread>
#include <sstream>

#include <zlib.h>

#include "talon/net/Cache.h"
#include "talon/net/Connection.h"
#include "talon/net/Cookies.h"

namespace talon::net {

namespace {

bool endsWith(std::string_view s, std::string_view suffix) { return s.ends_with(suffix); }

std::string_view guessMimeType(std::string_view path)
{
    size_t dot = path.rfind('.');
    std::string_view ext = dot == std::string_view::npos ? std::string_view {} : path.substr(dot + 1);
    if (ext == "html" || ext == "htm" || ext == "xhtml")
        return "text/html";
    if (ext == "css")
        return "text/css";
    if (ext == "js" || ext == "mjs")
        return "text/javascript";
    if (ext == "png")
        return "image/png";
    if (ext == "jpg" || ext == "jpeg")
        return "image/jpeg";
    if (ext == "gif")
        return "image/gif";
    if (ext == "svg")
        return "image/svg+xml";
    if (ext == "txt" || ext == "md")
        return "text/plain";
    return "application/octet-stream";
}

std::optional<std::string> decodeBase64(std::string_view text)
{
    auto value = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    std::string out;
    unsigned buffer = 0;
    int bits = 0;
    for (char c : text) {
        if (c == '=' || c == ' ' || c == '\n' || c == '\r' || c == '\t')
            continue;
        int v = value(c);
        if (v < 0)
            return std::nullopt;
        buffer = (buffer << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((buffer >> bits) & 0xFF);
        }
    }
    return out;
}

// data:[<mime>][;base64],<payload>
std::expected<Response, std::string> loadData(const URL& url)
{
    std::string rest = url.pathAndQuery();
    size_t comma = rest.find(',');
    if (comma == std::string::npos)
        return std::unexpected("malformed data: URL");
    std::string meta = percentDecode(rest.substr(0, comma));
    std::string payload = percentDecode(rest.substr(comma + 1));

    bool base64 = meta.size() >= 7 && meta.ends_with(";base64");
    if (base64)
        meta.resize(meta.size() - 7);
    Response response;
    response.url = url;
    response.status = 200;
    response.reason = "OK";
    response.headers.add("Content-Type", meta.empty() || meta[0] == ';' ? "text/plain" + meta : meta);
    if (base64) {
        auto decoded = decodeBase64(payload);
        if (!decoded)
            return std::unexpected("invalid base64 in data: URL");
        response.body = std::move(*decoded);
    } else {
        response.body = std::move(payload);
    }
    return response;
}

std::expected<Response, std::string> loadFile(const URL& url)
{
    std::string path = percentDecode(url.path());
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::unexpected("cannot open file " + path);
    std::ostringstream buffer;
    buffer << file.rdbuf();

    Response response;
    response.url = url;
    response.status = 200;
    response.reason = "OK";
    response.headers.add("Content-Type", std::string(guessMimeType(path)));
    response.body = std::move(buffer).str();
    return response;
}

// Decodes a body as it streams in: chunked transfer encoding, then gzip or
// deflate, handing the result to a sink.
class StreamDecoder {
public:
    StreamDecoder(BodySink& sink, bool chunked, std::string_view encoding, std::optional<uint64_t> total)
        : m_sink(sink), m_chunked(chunked), m_total(encoding.empty() || encoding == "identity" ? total : std::nullopt)
    {
        if (encoding == "gzip" || encoding == "x-gzip" || encoding == "deflate") {
            m_inflating = inflateInit2(&m_zlib, 15 + 32) == Z_OK; // gzip or zlib header, detected
        }
    }
    ~StreamDecoder()
    {
        if (m_inflating)
            inflateEnd(&m_zlib);
    }
    StreamDecoder(const StreamDecoder&) = delete;
    StreamDecoder& operator=(const StreamDecoder&) = delete;

    // False if the sink cancelled or the data is broken.
    bool feed(std::string_view data)
    {
        if (!m_chunked)
            return emit(data);
        m_pending.append(data);
        for (;;) {
            if (m_state == State::Size) {
                size_t line = m_pending.find("\r\n");
                if (line == std::string::npos)
                    return true;
                m_remaining = std::strtoull(m_pending.substr(0, line).c_str(), nullptr, 16);
                m_pending.erase(0, line + 2);
                m_state = m_remaining == 0 ? State::Done : State::Data;
            } else if (m_state == State::Data) {
                if (m_pending.empty())
                    return true;
                size_t take = static_cast<size_t>(std::min<uint64_t>(m_remaining, m_pending.size()));
                if (!emit(std::string_view(m_pending).substr(0, take)))
                    return false;
                m_pending.erase(0, take);
                m_remaining -= take;
                if (m_remaining == 0)
                    m_state = State::DataEnd;
            } else if (m_state == State::DataEnd) {
                if (m_pending.size() < 2)
                    return true;
                m_pending.erase(0, 2);
                m_state = State::Size;
            } else {
                return true; // trailers are ignored
            }
        }
    }

    // A chunked body knows when it's over; others end with Content-Length or the connection.
    bool done() const { return m_chunked && m_state == State::Done; }

private:
    bool emit(std::string_view data)
    {
        if (!m_inflating)
            return deliver(data);
        m_zlib.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
        m_zlib.avail_in = static_cast<uInt>(data.size());
        char out[65536];
        while (m_zlib.avail_in > 0) {
            m_zlib.next_out = reinterpret_cast<Bytef*>(out);
            m_zlib.avail_out = sizeof out;
            int rc = inflate(&m_zlib, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR)
                return false;
            if (!deliver(std::string_view(out, sizeof out - m_zlib.avail_out)))
                return false;
            if (rc == Z_STREAM_END || (rc == Z_BUF_ERROR && m_zlib.avail_out != 0))
                break;
        }
        return true;
    }

    bool deliver(std::string_view data)
    {
        if (data.empty())
            return true;
        m_received += data.size();
        return m_sink.write(data, m_received, m_total);
    }

    enum class State { Size, Data, DataEnd, Done };
    BodySink& m_sink;
    bool m_chunked;
    std::optional<uint64_t> m_total;
    bool m_inflating = false;
    z_stream m_zlib {};
    State m_state = State::Size;
    uint64_t m_remaining = 0;
    uint64_t m_received = 0;
    std::string m_pending;
};

// Kept-alive connections waiting for the next request to the same server.
class ConnectionPool {
public:
    std::unique_ptr<Connection> take(const std::string& key)
    {
        std::lock_guard lock(m_mutex);
        auto now = std::chrono::steady_clock::now();
        std::erase_if(m_idle, [&](const Idle& i) { return now - i.since > kMaxIdle; });
        for (auto it = m_idle.rbegin(); it != m_idle.rend(); ++it) {
            if (it->key != key)
                continue;
            auto connection = std::move(it->connection);
            m_idle.erase(std::next(it).base());
            if (connection->idleAndOpen())
                return connection;
            return nullptr; // closed by the server; the caller opens a new one
        }
        return nullptr;
    }

    void give(std::string key, std::unique_ptr<Connection> connection)
    {
        std::lock_guard lock(m_mutex);
        size_t sameHost = static_cast<size_t>(std::count_if(m_idle.begin(), m_idle.end(), [&](const Idle& i) { return i.key == key; }));
        if (sameHost >= kPerHost)
            return;
        if (m_idle.size() >= kTotal)
            m_idle.erase(m_idle.begin()); // the oldest
        m_idle.push_back({ std::move(key), std::move(connection), std::chrono::steady_clock::now() });
    }

private:
    // Servers usually close idle connections after 5-60 s; don't hold them long.
    static constexpr auto kMaxIdle = std::chrono::seconds(30);
    static constexpr size_t kPerHost = 6, kTotal = 24;
    struct Idle {
        std::string key;
        std::unique_ptr<Connection> connection;
        std::chrono::steady_clock::time_point since;
    };
    std::mutex m_mutex;
    std::vector<Idle> m_idle;
};

ConnectionPool& pool()
{
    static ConnectionPool instance;
    return instance;
}

// How a response's reading ended.
struct ReadInfo {
    bool framed = false; // the body ended by its length (not by closing): the connection can be reused
    bool anyBytes = false;
};

// Reads until the response is complete. With "Connection: close" the server
// closes when done, but we stop early once the body is known to be complete.
// If `sink` wants the body, it streams there and only the headers are returned.
std::expected<std::string, std::string> readResponse(Connection& connection, ReadInfo& info, bool headRequest, BodySink* sink = nullptr,
                                                     const URL* url = nullptr)
{
    std::string raw;
    char buffer[65536];
    size_t headerEnd = std::string::npos;
    std::optional<size_t> contentLength;
    bool chunked = false;
    std::unique_ptr<StreamDecoder> stream; // set once the sink takes the body
    uint64_t streamed = 0;                 // body bytes read off the wire, while streaming

    for (;;) {
        auto n = connection.read(buffer, sizeof buffer);
        if (!n)
            return std::unexpected(n.error());
        if (*n == 0)
            break; // closed: fine for "read until close" bodies, but not reusable
        info.anyBytes = true;
        if (stream) {
            streamed += *n;
            if (!stream->feed(std::string_view(buffer, *n)))
                return std::unexpected("download cancelled");
            if (stream->done() || (contentLength && streamed >= *contentLength)) {
                info.framed = true;
                break;
            }
            continue;
        }
        raw.append(buffer, *n);

        if (headerEnd == std::string::npos) {
            headerEnd = raw.find("\r\n\r\n");
            if (headerEnd == std::string::npos)
                continue;
            // Peek at the framing headers.
            if (auto head = parseHttpResponse(std::string_view(raw).substr(0, headerEnd + 4), true)) {
                if (const std::string* te = head->headers.get("Transfer-Encoding"))
                    chunked = te->find("chunked") != std::string::npos;
                else if (const std::string* cl = head->headers.get("Content-Length"))
                    contentLength = static_cast<size_t>(std::strtoull(cl->c_str(), nullptr, 10));
                if (head->status == 204 || head->status == 304 || head->status < 200 || headRequest) {
                    info.framed = true; // no body
                    break;
                }
                if (sink && head->status >= 200 && head->status < 300) {
                    if (url)
                        head->url = *url;
                    if (sink->wants(*head)) {
                        const std::string* encoding = head->headers.get("Content-Encoding");
                        stream = std::make_unique<StreamDecoder>(*sink, chunked, encoding ? *encoding : "", contentLength);
                        std::string rest = raw.substr(headerEnd + 4);
                        raw.resize(headerEnd + 4);
                        streamed = rest.size();
                        if (!stream->feed(rest))
                            return std::unexpected("download cancelled");
                        if (stream->done() || (contentLength && streamed >= *contentLength)) {
                            info.framed = true;
                            break;
                        }
                        continue;
                    }
                }
            }
        }

        size_t bodyLength = raw.size() - (headerEnd + 4);
        if (contentLength && bodyLength >= *contentLength) {
            info.framed = bodyLength == *contentLength; // more would be junk
            break;
        }
        if (chunked && endsWith(raw, "0\r\n\r\n") && decodeChunked(std::string_view(raw).substr(headerEnd + 4))) {
            info.framed = true;
            break;
        }
    }
    return raw;
}

std::expected<Response, std::string> fetchHttp(const Request& request, const LoadOptions& options)
{
    const URL& url = request.url;
    bool useTls = url.scheme() == "https";
    std::string poolKey = url.scheme() + "://" + url.hostForConnecting() + ":" + std::to_string(url.port());

    std::string head;
    head += request.method + " " + url.pathAndQuery() + " HTTP/1.1\r\n";
    head += "Host: " + url.hostAndPort() + "\r\n";
    head += "User-Agent: " + options.userAgent + "\r\n";
    head += "Accept: text/html,application/xhtml+xml,*/*;q=0.8\r\n";
    head += "Accept-Language: en\r\n";
    head += "Accept-Encoding: gzip, deflate\r\n";
    if (options.cookies) {
        std::string cookies = options.cookies->header(url);
        if (!cookies.empty())
            head += "Cookie: " + cookies + "\r\n";
    }
    for (const auto& header : request.headers.all())
        head += header.name + ": " + header.value + "\r\n";
    if (request.method != "GET" && request.method != "HEAD")
        head += "Content-Length: " + std::to_string(request.body.size()) + "\r\n";
    head += "\r\n"; // HTTP/1.1 keeps the connection open by default

    bool headRequest = request.method == "HEAD";
    for (int attempt = 0;; ++attempt) {
        // A kept-alive connection first; a server may have closed it just
        // now, so a failure before any reply is retried on a new one.
        std::unique_ptr<Connection> connection = attempt == 0 ? pool().take(poolKey) : nullptr;
        bool reused = connection != nullptr;
        if (connection) {
            connection->rebind(options.stop, options.timeout);
        } else {
            auto opened = Connection::open(url.hostForConnecting(), url.port(), useTls, options.timeout, options.stop);
            if (!opened)
                return std::unexpected(opened.error());
            connection = std::move(*opened);
        }

        if (auto written = connection->writeAll(head + request.body); !written) {
            if (reused)
                continue;
            return std::unexpected(written.error());
        }

        bool streamed = false;
        struct Watch final : BodySink { // notes whether the real sink took the body
            BodySink* inner;
            bool& took;
            Watch(BodySink* i, bool& t) : inner(i), took(t) {}
            bool wants(const Response& h) override { return took = inner->wants(h); }
            bool write(std::string_view d, uint64_t r, std::optional<uint64_t> t) override { return inner->write(d, r, t); }
        } watch(options.sink, streamed);
        ReadInfo info;
        auto raw = readResponse(*connection, info, headRequest, options.sink ? &watch : nullptr, &url);
        if (reused && !info.anyBytes && !options.stop.stop_requested())
            continue; // the kept-alive connection was dead
        if (!raw)
            return std::unexpected(raw.error());

        // A streamed body isn't in `raw`: parse the headers alone.
        auto response = parseHttpResponse(*raw, headRequest || streamed);
        if (!response)
            return std::unexpected(response.error());
        response->url = url;
        response->diverted = streamed;
        if (options.cookies) {
            for (const std::string& setCookie : response->headers.getAll("Set-Cookie"))
                options.cookies->store(url, setCookie);
        }

        const std::string* connectionHeader = response->headers.get("Connection");
        bool serverCloses = connectionHeader && connectionHeader->find("close") != std::string::npos;
        bool http10 = raw->starts_with("HTTP/1.0") && !(connectionHeader && connectionHeader->find("keep-alive") != std::string::npos);
        if (info.framed && !serverCloses && !http10 && !options.stop.stop_requested())
            pool().give(std::move(poolKey), std::move(connection));
        return response;
    }
}

int64_t unixNow() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

// A GET through the cache: a fresh copy is used as is; a stale one is
// revalidated (304 Not Modified means it's still good); new responses are
// stored if their headers allow.
std::expected<Response, std::string> fetchCached(const Request& request, const LoadOptions& options)
{
    HttpCache* cache = options.cache;
    if (!cache || request.method != "GET" || !request.body.empty())
        return fetchHttp(request, options);
    auto cached = cache->lookup(request.url, unixNow());
    if (cached && cached->fresh && !options.revalidate) {
        return std::move(cached->response);
    }
    Request conditional = request;
    if (cached)
        HttpCache::addValidators(cached->response, conditional.headers);
    auto response = fetchHttp(conditional, options);
    if (!response)
        return response;
    if (response->status == 304 && cached) {
        if (auto updated = cache->revalidated(request.url, *response, unixNow()))
            return std::move(*updated);
        return std::move(cached->response);
    }
    if (!response->diverted)
        cache->store(*response, unixNow());
    return response;
}

} // namespace

std::expected<Response, std::string> load(const URL& url, const LoadOptions& options)
{
    Request request;
    request.url = url;
    return load(request, options);
}

std::expected<Response, std::string> load(const Request& startRequest, const LoadOptions& options)
{
    Request request = startRequest;
    for (int redirects = 0;; ++redirects) {
        if (options.stop.stop_requested())
            return std::unexpected("cancelled");
        const URL& url = request.url;
        std::expected<Response, std::string> response;
        if (url.scheme() == "http" || url.scheme() == "https")
            response = fetchCached(request, options);
        else if (url.scheme() == "file")
            response = loadFile(url);
        else if (url.scheme() == "data")
            return loadData(url);
        else
            return std::unexpected("unsupported URL scheme '" + url.scheme() + "'");

        if (!response)
            return std::unexpected(url.serialize() + ": " + response.error());
        if (!response->isRedirect())
            return response;

        const std::string* location = response->headers.get("Location");
        if (!location)
            return response;
        if (redirects >= options.maxRedirects)
            return std::unexpected("too many redirects");

        auto next = URL::parse(*location, &url);
        if (!next)
            return std::unexpected("invalid redirect location '" + *location + "'");
        if (!next->fragment())
            next->setFragment(url.fragment()); // fragments carry over redirects
        // 301/302/303 turn a POST into a GET; 307/308 repeat the request as is.
        if (response->status != 307 && response->status != 308 && request.method != "HEAD") {
            Request get;
            get.url = std::move(*next);
            request = std::move(get);
        } else {
            request.url = std::move(*next);
        }
    }
}

std::vector<std::expected<Response, std::string>> loadAll(const std::vector<URL>& urls, const LoadOptions& options, size_t parallel)
{
    std::vector<std::expected<Response, std::string>> results(urls.size(), std::unexpected(std::string("not loaded")));
    std::atomic<size_t> next { 0 };
    auto worker = [&] {
        for (size_t i = next++; i < urls.size(); i = next++) {
            if (options.stop.stop_requested())
                results[i] = std::unexpected(std::string("cancelled"));
            else
                results[i] = load(urls[i], options);
        }
    };
    std::vector<std::jthread> threads;
    size_t count = std::min(parallel, urls.size());
    for (size_t t = 1; t < count; ++t)
        threads.emplace_back(worker);
    if (count > 0)
        worker(); // the calling thread works too
    return results; // jthreads join here
}

} // namespace talon::net
