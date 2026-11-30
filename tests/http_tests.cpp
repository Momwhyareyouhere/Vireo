#include <format>
#include <string>

#include <zlib.h>

#include "Test.h"
#include "talon/net/Http.h"

using namespace talon::net;

namespace {

std::string compress(std::string_view input, int windowBits)
{
    z_stream stream {};
    deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, windowBits, 8, Z_DEFAULT_STRATEGY);
    std::string out(deflateBound(&stream, static_cast<uLong>(input.size())), '\0');
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in = static_cast<uInt>(input.size());
    stream.next_out = reinterpret_cast<Bytef*>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());
    deflate(&stream, Z_FINISH);
    out.resize(stream.total_out);
    deflateEnd(&stream);
    return out;
}

std::string bodyOf(std::string_view raw)
{
    auto response = parseHttpResponse(raw);
    return response ? response->body : "<error: " + response.error() + ">";
}

} // namespace

int main()
{
    using test::expect;
    using test::expectEqual;

    {
        auto r = parseHttpResponse("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=ISO-8859-1\r\n"
                                   "Content-Length: 5\r\nX-Thing:  spaced  \r\n\r\nhello");
        expect("simple response parses", r.has_value());
        if (r) {
            expectEqual("status", r->status, 200);
            expectEqual("reason", r->reason, "OK");
            expectEqual("body", r->body, "hello");
            expectEqual("mime type", r->mimeType(), "text/html");
            expectEqual("charset", r->charset(), "iso-8859-1");
            expect("case-insensitive header", r->headers.get("content-length") != nullptr);
            expectEqual("header trimmed", *r->headers.get("x-thing"), "spaced");
            expect("missing header", r->headers.get("X-Missing") == nullptr);
        }
    }

    expectEqual("content-length truncates", bodyOf("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabcdef"), "abc");
    expectEqual("no length reads to end", bodyOf("HTTP/1.0 200 OK\r\n\r\nall of it"), "all of it");
    expectEqual("LF-only headers", bodyOf("HTTP/1.1 200 OK\nContent-Length: 2\n\nhi"), "hi");
    expectEqual("reason with spaces", parseHttpResponse("HTTP/1.1 404 Not Found\r\n\r\n")->reason, "Not Found");
    expectEqual("304 has no body", bodyOf("HTTP/1.1 304 Not Modified\r\n\r\nignored"), "");
    expectEqual("HEAD has no body", parseHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\n", true)->body, "");

    expectEqual("chunked",
                bodyOf("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                       "5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\n\r\n"),
                "hello world");
    expectEqual("chunked hex sizes", decodeChunked("a\r\n0123456789\r\n0\r\n\r\n").value_or("?"), "0123456789");
    expect("chunked incomplete", !decodeChunked("5\r\nhel").has_value());
    expect("chunked missing terminator", !decodeChunked("5\r\nhello\r\n").has_value());
    expect("chunked bad size", !decodeChunked("zz\r\nhello\r\n0\r\n\r\n").has_value());

    std::string page = "<!doctype html><p>compressed page</p>";
    std::string gz = compress(page, 15 + 16);
    expectEqual("gzip",
                bodyOf("HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " + std::to_string(gz.size())
                       + "\r\n\r\n" + gz),
                page);

    std::string chunkedGz = std::format("{:x}\r\n", gz.size()) + gz + "\r\n0\r\n\r\n";
    expectEqual("chunked + gzip",
                bodyOf("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Encoding: gzip\r\n\r\n" + chunkedGz),
                page);

    expectEqual("deflate (zlib)", decompress(compress(page, 15), "deflate").value_or("?"), page);
    expectEqual("deflate (raw)", decompress(compress(page, -15), "deflate").value_or("?"), page);
    expect("corrupt gzip", !decompress("definitely not gzip", "gzip").has_value());

    expect("not HTTP", !parseHttpResponse("SSH-2.0-OpenSSH\r\n\r\n").has_value());
    expect("bad status", !parseHttpResponse("HTTP/1.1 abc OK\r\n\r\n").has_value());
    expect("incomplete headers", !parseHttpResponse("HTTP/1.1 200 OK\r\nContent-").has_value());
    expect("unknown encoding", !parseHttpResponse("HTTP/1.1 200 OK\r\nContent-Encoding: br\r\n\r\nxx").has_value());

    Response redirect;
    redirect.status = 301;
    expect("301 is redirect", redirect.isRedirect());
    redirect.status = 200;
    expect("200 is not redirect", !redirect.isRedirect());

    return test::summary("http");
}
