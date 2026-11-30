#include "talon/net/Loader.h"

#include <fstream>
#include <sstream>

#include "talon/net/Connection.h"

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

std::expected<Response, std::string> fetchHttp(const URL& url, const LoadOptions& options)
{
    bool useTls = url.scheme() == "https";
    auto connection = Connection::open(url.hostForConnecting(), url.port(), useTls, options.timeout);
    if (!connection)
        return std::unexpected(connection.error());

    std::string request;
    request += "GET " + url.pathAndQuery() + " HTTP/1.1\r\n";
    request += "Host: " + url.hostAndPort() + "\r\n";
    request += "User-Agent: " + options.userAgent + "\r\n";
    request += "Accept: text/html,application/xhtml+xml,*/*;q=0.8\r\n";
    request += "Accept-Language: en\r\n";
    request += "Accept-Encoding: gzip, deflate\r\n";
    request += "Connection: close\r\n";
    request += "\r\n";

    if (auto written = (*connection)->writeAll(request); !written)
        return std::unexpected(written.error());

    auto raw = readResponse(**connection);
    if (!raw)
        return std::unexpected(raw.error());

    auto response = parseHttpResponse(*raw);
    if (!response)
        return std::unexpected(response.error());
    response->url = url;
    return response;
}

} // namespace

std::expected<Response, std::string> load(const URL& startUrl, const LoadOptions& options)
{
    URL url = startUrl;
    for (int redirects = 0;; ++redirects) {
        std::expected<Response, std::string> response;
        if (url.scheme() == "http" || url.scheme() == "https")
            response = fetchHttp(url, options);
        else if (url.scheme() == "file")
            response = loadFile(url);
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
        url = std::move(*next);
    }
}

} // namespace talon::net
