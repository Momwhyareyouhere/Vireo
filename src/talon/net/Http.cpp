#include "talon/net/Http.h"

#include <charconv>

#include <zlib.h>

namespace talon::net {

namespace {

char toLower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c; }

std::string lowercase(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = toLower(c);
    return out;
}

bool equalsIgnoringCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (toLower(a[i]) != toLower(b[i]))
            return false;
    }
    return true;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

std::optional<std::string> inflateWith(std::string_view data, int windowBits)
{
    z_stream stream {};
    if (inflateInit2(&stream, windowBits) != Z_OK)
        return std::nullopt;

    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    stream.avail_in = static_cast<uInt>(data.size());

    std::string out;
    char buffer[65536];
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer);
        stream.avail_out = sizeof buffer;
        rc = inflate(&stream, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
            inflateEnd(&stream);
            return std::nullopt;
        }
        out.append(buffer, sizeof buffer - stream.avail_out);
        if (rc == Z_BUF_ERROR || (stream.avail_in == 0 && stream.avail_out != 0))
            break; // input ended early: keep what we have, like browsers do
    }
    inflateEnd(&stream);
    if (rc != Z_STREAM_END && out.empty())
        return std::nullopt;
    return out;
}

} // namespace

const std::string* Headers::get(std::string_view name) const
{
    for (const auto& header : m_headers) {
        if (equalsIgnoringCase(header.name, name))
            return &header.value;
    }
    return nullptr;
}

std::vector<std::string> Headers::getAll(std::string_view name) const
{
    std::vector<std::string> values;
    for (const auto& header : m_headers) {
        if (equalsIgnoringCase(header.name, name))
            values.push_back(header.value);
    }
    return values;
}

std::string Response::mimeType() const
{
    const std::string* contentType = headers.get("Content-Type");
    if (!contentType)
        return {};
    std::string_view value = *contentType;
    return lowercase(trim(value.substr(0, value.find(';'))));
}

std::string Response::charset() const
{
    const std::string* contentType = headers.get("Content-Type");
    if (!contentType)
        return {};
    std::string value = lowercase(*contentType);
    size_t pos = value.find("charset=");
    if (pos == std::string::npos)
        return {};
    std::string_view rest = std::string_view(value).substr(pos + 8);
    rest = rest.substr(0, rest.find(';'));
    rest = trim(rest);
    if (rest.size() >= 2 && (rest.front() == '"' || rest.front() == '\''))
        rest = rest.substr(1, rest.size() - 2);
    return std::string(rest);
}

std::optional<std::string> decodeChunked(std::string_view body)
{
    std::string out;
    size_t pos = 0;
    for (;;) {
        size_t lineEnd = body.find("\r\n", pos);
        if (lineEnd == std::string_view::npos)
            return std::nullopt;

        std::string_view sizeLine = body.substr(pos, lineEnd - pos);
        sizeLine = trim(sizeLine.substr(0, sizeLine.find(';'))); // drop chunk extensions
        uint64_t size = 0;
        auto [ptr, ec] = std::from_chars(sizeLine.data(), sizeLine.data() + sizeLine.size(), size, 16);
        if (sizeLine.empty() || ec != std::errc() || ptr != sizeLine.data() + sizeLine.size())
            return std::nullopt;

        pos = lineEnd + 2;
        if (size == 0)
            return out; // trailers, if any, are ignored
        if (size > body.size() - pos || body.size() - pos - size < 2)
            return std::nullopt;

        out.append(body.substr(pos, size));
        pos += size;
        if (body.substr(pos, 2) != "\r\n")
            return std::nullopt;
        pos += 2;
    }
}

std::optional<std::string> decompress(std::string_view data, std::string_view encoding)
{
    if (encoding == "gzip" || encoding == "x-gzip")
        return inflateWith(data, 15 + 16);
    if (encoding == "deflate") {
        // "deflate" should be zlib-wrapped, but some servers send raw deflate.
        if (auto result = inflateWith(data, 15))
            return result;
        return inflateWith(data, -15);
    }
    return std::nullopt;
}

std::expected<Response, std::string> parseHttpResponse(std::string_view raw, bool isHeadRequest)
{
    size_t headerEnd = raw.find("\r\n\r\n");
    size_t separatorLength = 4;
    if (size_t lf = raw.find("\n\n"); lf != std::string_view::npos && lf < headerEnd) {
        headerEnd = lf;
        separatorLength = 2;
    }
    if (headerEnd == std::string_view::npos)
        return std::unexpected("incomplete response headers");

    std::string_view head = raw.substr(0, headerEnd);
    std::string_view body = raw.substr(headerEnd + separatorLength);

    // Status line: "HTTP/1.1 200 OK"
    size_t lineEnd = head.find('\n');
    std::string_view statusLine = trim(head.substr(0, lineEnd));
    if (!statusLine.starts_with("HTTP/"))
        return std::unexpected("not an HTTP response");
    size_t space = statusLine.find(' ');
    if (space == std::string_view::npos || statusLine.size() < space + 4)
        return std::unexpected("malformed status line");

    Response response;
    std::string_view code = statusLine.substr(space + 1, 3);
    auto [ptr, ec] = std::from_chars(code.data(), code.data() + code.size(), response.status);
    if (ec != std::errc() || ptr != code.data() + 3 || response.status < 100 || response.status > 999)
        return std::unexpected("malformed status code");
    response.reason = std::string(trim(statusLine.substr(space + 4)));

    while (lineEnd != std::string_view::npos) {
        size_t start = lineEnd + 1;
        lineEnd = head.find('\n', start);
        std::string_view line = head.substr(start, lineEnd == std::string_view::npos ? std::string_view::npos : lineEnd - start);
        size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0)
            continue;
        response.headers.add(std::string(trim(line.substr(0, colon))), std::string(trim(line.substr(colon + 1))));
    }

    bool hasNoBody = isHeadRequest || response.status < 200 || response.status == 204 || response.status == 304;
    if (hasNoBody)
        return response;

    std::string decoded;
    const std::string* transferEncoding = response.headers.get("Transfer-Encoding");
    if (transferEncoding && lowercase(*transferEncoding).find("chunked") != std::string::npos) {
        auto unchunked = decodeChunked(body);
        if (!unchunked)
            return std::unexpected("malformed chunked body");
        decoded = std::move(*unchunked);
    } else if (const std::string* contentLength = response.headers.get("Content-Length")) {
        uint64_t length = 0;
        auto [end, error] = std::from_chars(contentLength->data(), contentLength->data() + contentLength->size(), length);
        if (error != std::errc())
            return std::unexpected("malformed Content-Length");
        decoded = std::string(body.substr(0, length)); // a short body is kept as-is
    } else {
        decoded = std::string(body);
    }

    if (const std::string* contentEncoding = response.headers.get("Content-Encoding")) {
        std::string encoding = lowercase(trim(*contentEncoding));
        if (!encoding.empty() && encoding != "identity") {
            auto decompressed = decompress(decoded, encoding);
            if (!decompressed)
                return std::unexpected("cannot decode content encoding '" + encoding + "'");
            decoded = std::move(*decompressed);
        }
    }

    response.body = std::move(decoded);
    return response;
}

} // namespace talon::net
