// Cancellation, timeouts and two-stage page loading.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <map>
#include <thread>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <zlib.h>

#include "Test.h"
#include "talon/Page.h"
#include "talon/net/Cache.h"
#include "talon/net/Loader.h"

using namespace talon;
using test::expect;
using test::expectEqual;
using Clock = std::chrono::steady_clock;

namespace {

// A server that answers every connection with the same raw response.
class CannedServer {
public:
    explicit CannedServer(std::string response) : m_response(std::move(response))
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof address);
        ::listen(m_fd, 8);
        socklen_t length = sizeof address;
        ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&address), &length);
        m_port = ntohs(address.sin_port);
        m_thread = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                int client = ::accept(m_fd, nullptr, nullptr);
                if (client < 0)
                    return;
                char buffer[4096];
                ::recv(client, buffer, sizeof buffer, 0);
                for (size_t sent = 0; sent < m_response.size();) { // in pieces, like a real network
                    ssize_t n = ::send(client, m_response.data() + sent, std::min<size_t>(1000, m_response.size() - sent), MSG_NOSIGNAL);
                    if (n <= 0)
                        break;
                    sent += static_cast<size_t>(n);
                }
                ::close(client);
            }
        });
    }
    ~CannedServer()
    {
        m_thread.request_stop();
        ::shutdown(m_fd, SHUT_RDWR);
        ::close(m_fd);
    }
    net::URL url() const { return *net::URL::parse("http://127.0.0.1:" + std::to_string(m_port) + "/files/report.bin"); }

private:
    std::string m_response;
    int m_fd = -1;
    int m_port = 0;
    std::jthread m_thread;
};

std::string gzip(std::string_view data)
{
    z_stream z {};
    deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY);
    std::string out(deflateBound(&z, data.size()) + 32, '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    z.avail_in = static_cast<uInt>(data.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = static_cast<uInt>(out.size());
    deflate(&z, Z_FINISH);
    out.resize(z.total_out);
    deflateEnd(&z);
    return out;
}

std::string chunked(std::string_view data, size_t size)
{
    std::string out;
    for (size_t i = 0; i < data.size(); i += size) {
        std::string_view piece = data.substr(i, size);
        char hex[16];
        std::snprintf(hex, sizeof hex, "%zx", piece.size());
        out += std::string(hex) + "\r\n" + std::string(piece) + "\r\n";
    }
    return out + "0\r\n\r\n";
}

// Answers requests on kept-alive connections and counts the connections.
// mode: 0 = keep alive, 1 = say "Connection: close", 2 = close silently
// after each response (a server that dropped an idle connection).
class KeepAliveServer {
public:
    explicit KeepAliveServer(int mode) : m_mode(mode)
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof address);
        ::listen(m_fd, 8);
        socklen_t length = sizeof address;
        ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&address), &length);
        m_port = ntohs(address.sin_port);
        m_thread = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                int client = ::accept(m_fd, nullptr, nullptr);
                if (client < 0)
                    return;
                ++connections;
                // The client's pool keeps the connection open: wake up now and
                // then to notice the server shutting down.
                timeval wait { 0, 100000 };
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
                std::string pending;
                char buffer[4096];
                for (;;) {
                    while (pending.find("\r\n\r\n") == std::string::npos && !stop.stop_requested()) {
                        ssize_t n = ::recv(client, buffer, sizeof buffer, 0);
                        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                            continue;
                        if (n <= 0)
                            break;
                        pending.append(buffer, static_cast<size_t>(n));
                    }
                    size_t end = pending.find("\r\n\r\n");
                    if (end == std::string::npos)
                        break;
                    pending.erase(0, end + 4);
                    ++requests;
                    std::string body = "response " + std::to_string(requests.load());
                    std::string reply = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) + "\r\n"
                        + (m_mode == 1 ? "Connection: close\r\n" : "") + "\r\n" + body;
                    ::send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
                    if (m_mode != 0)
                        break;
                }
                ::close(client);
            }
        });
    }
    ~KeepAliveServer()
    {
        m_thread.request_stop();
        ::shutdown(m_fd, SHUT_RDWR);
        ::close(m_fd);
    }
    net::URL url(int i) const { return *net::URL::parse("http://127.0.0.1:" + std::to_string(m_port) + "/r" + std::to_string(i)); }
    std::atomic<int> connections { 0 }, requests { 0 };

private:
    int m_mode;
    int m_fd = -1;
    int m_port = 0;
    std::jthread m_thread;
};

// Serves cacheable responses and counts requests per path.
//   /fresh   max-age=3600
//   /etag    no-cache + ETag: answers If-None-Match with 304
//   /nostore no-store
class CacheServer {
public:
    CacheServer()
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof address);
        ::listen(m_fd, 8);
        socklen_t length = sizeof address;
        ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&address), &length);
        m_port = ntohs(address.sin_port);
        m_thread = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                int client = ::accept(m_fd, nullptr, nullptr);
                if (client < 0)
                    return;
                std::string request;
                char buffer[4096];
                while (request.find("\r\n\r\n") == std::string::npos) {
                    ssize_t n = ::recv(client, buffer, sizeof buffer, 0);
                    if (n <= 0)
                        break;
                    request.append(buffer, static_cast<size_t>(n));
                }
                std::string path = request.substr(4, request.find(' ', 4) - 4);
                ++hits[path];
                std::string reply;
                if (path == "/etag" && request.find("If-None-Match: \"v1\"") != std::string::npos) {
                    ++notModified;
                    reply = "HTTP/1.1 304 Not Modified\r\nETag: \"v1\"\r\nConnection: close\r\n\r\n";
                } else {
                    std::string cc = path == "/fresh" ? "max-age=3600" : path == "/etag" ? "no-cache" : "no-store";
                    std::string body = "body of " + path;
                    reply = "HTTP/1.1 200 OK\r\nCache-Control: " + cc + "\r\nETag: \"v1\"\r\nContent-Length: " + std::to_string(body.size())
                        + "\r\nConnection: close\r\n\r\n" + body;
                }
                ::send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
                ::close(client);
            }
        });
    }
    ~CacheServer()
    {
        m_thread.request_stop();
        ::shutdown(m_fd, SHUT_RDWR);
        ::close(m_fd);
    }
    net::URL url(const std::string& path) const { return *net::URL::parse("http://127.0.0.1:" + std::to_string(m_port) + path); }
    std::map<std::string, int> hits;
    int notModified = 0;

private:
    int m_fd = -1;
    int m_port = 0;
    std::jthread m_thread;
};

// Collects a streamed body.
struct Collect final : net::BodySink {
    bool take = true;
    size_t cancelAfter = SIZE_MAX;
    std::string data;
    std::string mime;
    std::optional<uint64_t> total;
    bool wants(const net::Response& head) override
    {
        mime = head.mimeType();
        return take;
    }
    bool write(std::string_view d, uint64_t, std::optional<uint64_t> t) override
    {
        data.append(d);
        total = t;
        return data.size() < cancelAfter;
    }
};

// A server that accepts connections and never answers.
class SilentServer {
public:
    SilentServer()
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof address);
        ::listen(m_fd, 8);
        socklen_t length = sizeof address;
        ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&address), &length);
        m_port = ntohs(address.sin_port);
    }
    ~SilentServer() { ::close(m_fd); }
    int port() const { return m_port; }

private:
    int m_fd = -1;
    int m_port = 0;
};

double secondsSince(Clock::time_point start)
{
    return std::chrono::duration<double>(Clock::now() - start).count();
}

class NullFonts final : public layout::FontProvider {
public:
    class NullFont final : public layout::Font {
    public:
        float measure(std::string_view t) const override { return static_cast<float>(t.size()) * 8; }
        float ascent() const override { return 12; }
        float descent() const override { return 4; }
        float lineSpacing() const override { return 20; }
        float size() const override { return 16; }
    };
    const layout::Font& font(const layout::FontDescription&) override { return m_font; }

private:
    NullFont m_font;
};

} // namespace

int main()
{
    SilentServer server;
    auto url = *net::URL::parse("http://127.0.0.1:" + std::to_string(server.port()) + "/");

    // --- Cancelling a stuck request returns quickly ---
    {
        std::stop_source stop;
        net::LoadOptions options;
        options.stop = stop.get_token();
        std::expected<net::Response, std::string> result = std::unexpected(std::string("not run"));
        auto start = Clock::now();
        std::jthread loader([&] { result = net::load(url, options); });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        stop.request_stop();
        loader.join();
        double elapsed = secondsSince(start);
        expectEqual("stuck request is cancelled", result ? std::string("loaded?") : result.error(), url.serialize() + ": cancelled");
        expect("cancel is quick (< 0.6 s)", elapsed < 0.6);
    }

    // --- A silent server times out ---
    {
        net::LoadOptions options;
        options.timeout = std::chrono::milliseconds(300);
        auto start = Clock::now();
        auto result = net::load(url, options);
        double elapsed = secondsSince(start);
        expectEqual("timeout", result ? std::string("loaded?") : result.error(), url.serialize() + ": timed out");
        expect("timeout respected (< 1 s)", elapsed < 1.0);
    }

    // --- Already-stopped loads don't start ---
    {
        std::stop_source stop;
        stop.request_stop();
        net::LoadOptions options;
        options.stop = stop.get_token();
        auto results = net::loadAll({ url, url, *net::URL::parse("data:,x") }, options);
        bool allCancelled = true;
        for (const auto& r : results)
            allCancelled = allCancelled && !r && r.error() == "cancelled";
        expect("loadAll respects stop", allCancelled);
    }

    // --- Two-stage page: show first, add images later ---
    {
        NullFonts fonts;
        net::Response response;
        response.url = *net::URL::parse("https://test.example/");
        response.status = 200;
        response.headers.add("Content-Type", "text/html");
        response.body = "<p>text</p><img src='data:image/gif;base64,R0lGODlhAQABAIAAAP8AAAAAACwAAAAAAQABAAACAkQBADs='>"
                        "<img src='data:image/gif;base64,R0lGODlhAQABAIAAAP8AAAAAACwAAAAAAQABAAACAkQBADs='>"
                        "<div style='display:none'><img src='data:,hidden'></div>";
        auto page = Page::fromResponse(std::move(response), fonts, { 400, 300 }, Page::Subresources::Stylesheets);
        expectEqual("one pending image (duplicates merged, hidden skipped)", page->pendingImageUrls().size(), 1u);
        expectEqual("no images yet", page->timings().imageCount, 0u);

        auto images = Page::fetchImages(page->pendingImageUrls());
        expectEqual("fetched", images.size(), 1u);
        page->addImages(std::move(images));
        expectEqual("images added", page->timings().imageCount, 1u);
        expect("pending cleared", page->pendingImageUrls().empty());
        int imageItems = 0;
        for (const auto& item : page->displayList().items)
            imageItems += item.kind == paint::DisplayItem::Kind::Image;
        expectEqual("both <img> elements now paint", imageItems, 2);
    }

    // --- Streaming bodies to a sink (downloads) ---
    {
        std::string payload;
        for (int i = 0; i < 20000; ++i)
            payload += "line " + std::to_string(i) + "\n";

        CannedServer plain("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " + std::to_string(payload.size())
                           + "\r\n\r\n" + payload);
        Collect sink;
        net::LoadOptions options;
        options.sink = &sink;
        auto response = net::load(plain.url(), options);
        expect("streamed load succeeds", response.has_value());
        expect("response says it was diverted", response && response->diverted && response->body.empty());
        expect("sink got the whole body", sink.data == payload);
        expect("sink knew the total", sink.total && *sink.total == payload.size());
        expectEqual("sink saw the headers", sink.mime, "application/octet-stream");

        CannedServer zipped("HTTP/1.1 200 OK\r\nContent-Type: text/csv\r\nContent-Encoding: gzip\r\nTransfer-Encoding: chunked\r\n\r\n"
                            + chunked(gzip(payload), 777));
        Collect unzip;
        options.sink = &unzip;
        response = net::load(zipped.url(), options);
        expect("chunked + gzip streams decoded", response && response->diverted && unzip.data == payload);
        expect("compressed: total unknown", !unzip.total);

        Collect decline;
        decline.take = false;
        options.sink = &decline;
        response = net::load(plain.url(), options);
        expect("a declined body loads normally", response && !response->diverted && response->body == payload && decline.data.empty());

        Collect cancel;
        cancel.cancelAfter = 5000;
        options.sink = &cancel;
        response = net::load(plain.url(), options);
        expect("the sink can cancel", !response.has_value() && cancel.data.size() < payload.size());
    }

    // --- Keep-alive ---
    {
        KeepAliveServer server(0);
        bool allOk = true;
        for (int i = 0; i < 4; ++i) {
            auto r = net::load(server.url(i));
            allOk = allOk && r && r->body == "response " + std::to_string(i + 1);
        }
        expect("keep-alive: every response right", allOk);
        expectEqual("keep-alive: one connection for four requests", server.connections.load(), 1);

        KeepAliveServer closing(1);
        for (int i = 0; i < 3; ++i)
            (void)net::load(closing.url(i));
        expectEqual("Connection: close is honored", closing.connections.load(), 3);

        KeepAliveServer dropping(2);
        bool dropOk = true;
        for (int i = 0; i < 3; ++i) {
            auto r = net::load(dropping.url(i));
            dropOk = dropOk && r && r->status == 200;
        }
        expect("a silently closed connection is replaced", dropOk);
    }

    // --- HTTP cache ---
    {
        auto head = [](std::vector<std::pair<std::string, std::string>> headers) {
            net::Response r;
            r.status = 200;
            for (auto& [n, v] : headers)
                r.headers.add(n, v);
            return r;
        };
        expectEqual("max-age", net::freshnessLifetime(head({ { "Cache-Control", "public, max-age=600" } })).value_or(-1), int64_t { 600 });
        expect("no-store isn't stored", !net::freshnessLifetime(head({ { "Cache-Control", "no-store" }, { "ETag", "x" } })));
        expectEqual("no-cache: stored, always revalidated", net::freshnessLifetime(head({ { "Cache-Control", "no-cache" }, { "ETag", "x" } })).value_or(-1), int64_t { 0 });
        expectEqual("Expires - Date", net::freshnessLifetime(head({ { "Date", "Mon, 01 Dec 2025 10:00:00 GMT" }, { "Expires", "Mon, 01 Dec 2025 11:00:00 GMT" } })).value_or(-1), int64_t { 3600 });
        expectEqual("heuristic: 10% since Last-Modified", net::freshnessLifetime(head({ { "Date", "Mon, 11 Dec 2025 00:00:00 GMT" }, { "Last-Modified", "Mon, 01 Dec 2025 00:00:00 GMT" } })).value_or(-1), int64_t { 86400 });
        expect("Vary on cookies isn't stored", !net::freshnessLifetime(head({ { "Cache-Control", "max-age=60" }, { "Vary", "Cookie" } })));
        expect("Vary: Accept-Encoding is fine", net::freshnessLifetime(head({ { "Cache-Control", "max-age=60" }, { "Vary", "Accept-Encoding" } })).has_value());
        expect("nothing to gain", !net::freshnessLifetime(head({})));

        std::filesystem::path dir = std::filesystem::temp_directory_path() / ("vireo-cache-test-" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        net::HttpCache cache(dir, 10 * 1024 * 1024);
        CacheServer server;
        net::LoadOptions options;
        options.cache = &cache;
        auto get = [&](const std::string& path) {
            auto r = net::load(server.url(path), options);
            return r ? r->body : "error: " + r.error();
        };
        expectEqual("fresh: first load", get("/fresh"), "body of /fresh");
        expectEqual("fresh: from the cache", get("/fresh"), "body of /fresh");
        expectEqual("fresh: the server was asked once", server.hits["/fresh"], 1);
        options.revalidate = true;
        get("/fresh");
        options.revalidate = false;
        expectEqual("reload asks again", server.hits["/fresh"], 2);

        expectEqual("etag: first load", get("/etag"), "body of /etag");
        expectEqual("etag: revalidated copy", get("/etag"), "body of /etag");
        expect("etag: answered with 304", server.notModified == 1 && server.hits["/etag"] == 2);

        get("/nostore");
        get("/nostore");
        expectEqual("no-store: always loaded", server.hits["/nostore"], 2);
        expect("the cache has files", cache.size() > 0);

        net::HttpCache tiny(dir, 1); // too small for anything
        expect("tiny cache stores nothing new", !tiny.lookup(server.url("/other"), 0));
        cache.clear();
        expectEqual("cleared", cache.size(), uint64_t { 0 });
        std::filesystem::remove_all(dir);
    }

    return test::summary("loading");
}
