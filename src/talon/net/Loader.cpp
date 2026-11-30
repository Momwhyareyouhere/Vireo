#include "talon/net/Loader.h"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <optional>
#include <thread>
#include <sstream>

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

// Reads until the response is complete. With "Connection: close" the server
// closes when done, but we stop early once the body is known to be complete.
std::expected<std::string, std::string> readResponse(Connection& connection)
{
    std::string raw;
    char buffer[65536];
    size_t headerEnd = std::string::npos;
    std::optional<size_t> contentLength;
    bool chunked = false;

    for (;;) {
        auto n = connection.read(buffer, sizeof buffer);
        if (!n)
            return std::unexpected(n.error());
        if (*n == 0)
            break;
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
                if (head->status == 204 || head->status == 304 || head->status < 200)
                    break;
            }
        }

        size_t bodyLength = raw.size() - (headerEnd + 4);
        if (contentLength && bodyLength >= *contentLength)
            break;
        if (chunked && endsWith(raw, "0\r\n\r\n") && decodeChunked(std::string_view(raw).substr(headerEnd + 4)))
            break;
    }
    return raw;
}

std::expected<Response, std::string> fetchHttp(const Request& request, const LoadOptions& options)
{
    const URL& url = request.url;
    bool useTls = url.scheme() == "https";
    auto connection = Connection::open(url.hostForConnecting(), url.port(), useTls, options.timeout, options.stop);
    if (!connection)
        return std::unexpected(connection.error());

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
    head += "Connection: close\r\n";
    head += "\r\n";

    if (auto written = (*connection)->writeAll(head + request.body); !written)
        return std::unexpected(written.error());

    auto raw = readResponse(**connection);
    if (!raw)
        return std::unexpected(raw.error());

    auto response = parseHttpResponse(*raw, request.method == "HEAD");
    if (!response)
        return std::unexpected(response.error());
    response->url = url;
    if (options.cookies) {
        for (const std::string& setCookie : response->headers.getAll("Set-Cookie"))
            options.cookies->store(url, setCookie);
    }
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
            response = fetchHttp(request, options);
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
