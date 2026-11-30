// Cookies (RFC 6265 rules) and POST requests, including a round trip
// through a small HTTP server running inside the test.

#include <chrono>
#include <string>
#include <thread>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "Test.h"
#include "talon/net/Cookies.h"
#include "talon/net/Loader.h"

using namespace talon::net;
using test::expect;
using test::expectEqual;
using Clock = std::chrono::system_clock;

namespace {

URL u(const char* text) { return *URL::parse(text); }

// Answers each request with a page that echoes the method, Cookie header and
// body. /login sets a cookie and redirects (303) to /home.
class EchoServer {
public:
    EchoServer()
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
        m_thread = std::jthread([this](std::stop_token stop) { serve(stop); });
    }
    ~EchoServer()
    {
        m_thread.request_stop();
        ::shutdown(m_fd, SHUT_RDWR);
        ::close(m_fd);
    }
    std::string base() const { return "http://127.0.0.1:" + std::to_string(m_port); }

private:
    void serve(std::stop_token stop)
    {
        while (!stop.stop_requested()) {
            int client = ::accept(m_fd, nullptr, nullptr);
            if (client < 0)
                return;
            std::string request;
            char buffer[4096];
            size_t headerEnd = std::string::npos;
            size_t contentLength = 0;
            while (true) {
                ssize_t n = ::recv(client, buffer, sizeof buffer, 0);
                if (n <= 0)
                    break;
                request.append(buffer, static_cast<size_t>(n));
                if (headerEnd == std::string::npos && (headerEnd = request.find("\r\n\r\n")) != std::string::npos) {
                    if (size_t cl = request.find("Content-Length: "); cl != std::string::npos && cl < headerEnd)
                        contentLength = std::stoul(request.substr(cl + 16));
                }
                if (headerEnd != std::string::npos && request.size() >= headerEnd + 4 + contentLength)
                    break;
            }
            std::string method = request.substr(0, request.find(' '));
            std::string path = request.substr(request.find(' ') + 1, request.find(' ', request.find(' ') + 1) - request.find(' ') - 1);
            std::string cookie;
            if (size_t c = request.find("Cookie: "); c != std::string::npos)
                cookie = request.substr(c + 8, request.find("\r\n", c) - c - 8);
            std::string body = headerEnd == std::string::npos ? "" : request.substr(headerEnd + 4);

            std::string response;
            if (path == "/login") {
                response = "HTTP/1.1 303 See Other\r\nLocation: /home\r\nSet-Cookie: session=abc123; Path=/; HttpOnly\r\n"
                           "Set-Cookie: theme=dark; Max-Age=3600\r\nContent-Length: 0\r\n\r\n";
            } else {
                std::string page = method + "|" + path + "|" + cookie + "|" + body;
                response = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(page.size()) + "\r\n\r\n" + page;
            }
            ::send(client, response.data(), response.size(), MSG_NOSIGNAL);
            ::close(client);
        }
    }

    int m_fd = -1;
    int m_port = 0;
    std::jthread m_thread;
};

} // namespace

int main()
{
    auto now = Clock::now();

    // --- Storing and sending ---
    {
        CookieJar jar;
        jar.store(u("https://www.example.com/a/b"), "id=1", now);
        expectEqual("host cookie sent back", jar.header(u("https://www.example.com/a/x"), now), "id=1");
        expectEqual("default path is the directory", jar.header(u("https://www.example.com/other"), now), "");
        expectEqual("host-only: not for subdomains", jar.header(u("https://sub.www.example.com/a/b"), now), "");
    }
    {
        CookieJar jar;
        jar.store(u("https://www.example.com/"), "d=1; Domain=.example.com; Path=/", now);
        expectEqual("domain cookie for the parent", jar.header(u("https://example.com/"), now), "d=1");
        expectEqual("domain cookie for siblings", jar.header(u("https://mail.example.com/x"), now), "d=1");
        expectEqual("not for other sites", jar.header(u("https://evilexample.com/"), now), "");
        jar.store(u("https://www.example.com/"), "x=1; Domain=com", now);
        jar.store(u("https://www.example.com/"), "y=1; Domain=other.org", now);
        expectEqual("top-level and foreign domains rejected", jar.size(), 1u);
    }
    {
        CookieJar jar;
        jar.store(u("https://a.com/"), "s=1; Secure", now);
        jar.store(u("http://a.com/"), "t=1; Secure", now);
        expectEqual("secure only over https", jar.header(u("http://a.com/"), now), "");
        expectEqual("secure over https", jar.header(u("https://a.com/"), now), "s=1");
        expectEqual("http can't set secure cookies", jar.size(), 1u);
    }
    {
        CookieJar jar;
        jar.store(u("https://a.com/"), "a=1; Path=/docs", now);
        jar.store(u("https://a.com/"), "b=2; Path=/", now);
        expectEqual("path match, longest path first", jar.header(u("https://a.com/docs/x"), now), "a=1; b=2");
        expectEqual("/docs doesn't match /docsx", jar.header(u("https://a.com/docsx"), now), "b=2");
        jar.store(u("https://a.com/"), "b=3; Path=/", now);
        expectEqual("same name replaces", jar.header(u("https://a.com/"), now), "b=3");
    }
    {
        CookieJar jar;
        jar.store(u("https://a.com/"), "short=1; Max-Age=60", now);
        jar.store(u("https://a.com/"), "dated=1; Expires=Wed, 01 Jan 2120 00:00:00 GMT", now);
        jar.store(u("https://a.com/"), "past=1; Expires=Thu, 01 Jan 1970 00:00:00 GMT", now);
        expectEqual("expired cookies aren't kept", jar.size(), 2u);
        expectEqual("max-age expires", jar.header(u("https://a.com/"), now + std::chrono::seconds(120)), "dated=1");
        jar.store(u("https://a.com/"), "dated=1; Max-Age=0", now);
        expectEqual("max-age=0 deletes", jar.header(u("https://a.com/"), now), "short=1");
    }
    {
        CookieJar jar;
        jar.store(u("https://a.com/"), "keep=1; Max-Age=3600; Secure", now);
        jar.store(u("https://a.com/"), "session=1", now);
        CookieJar restored;
        restored.deserialize(jar.serialize(now), now);
        expectEqual("only persistent cookies are saved", restored.size(), 1u);
        expectEqual("restored cookie works", restored.header(u("https://a.com/"), now), "keep=1");
        expectEqual("restored cookie stays secure", restored.header(u("http://a.com/"), now), "");
    }
    expect("http date", parseHttpDate("Sun, 06 Nov 1994 08:49:37 GMT").has_value());
    expect("old cookie date format", parseHttpDate("Sunday, 06-Nov-94 08:49:37 GMT").has_value());
    expect("garbage date", !parseHttpDate("not a date"));

    // --- Over HTTP: POST, Set-Cookie, 303 redirect, Cookie sent back ---
    {
        EchoServer server;
        CookieJar jar;
        LoadOptions options;
        options.cookies = &jar;

        Request post;
        post.url = *URL::parse(server.base() + "/login");
        post.method = "POST";
        post.body = "user=ann&pass=x";
        post.headers.add("Content-Type", "application/x-www-form-urlencoded");
        auto result = load(post, options);
        expect("login request works", result.has_value());
        if (result) {
            expectEqual("303 turns POST into GET, cookies sent", result->body, "GET|/home|session=abc123; theme=dark|");
            expectEqual("final URL", result->url.path(), "/home");
        }

        Request echo;
        echo.url = *URL::parse(server.base() + "/echo");
        echo.method = "POST";
        echo.body = "a=1&b=two";
        auto posted = load(echo, options);
        expectEqual("POST body arrives", posted ? posted->body : posted.error(), "POST|/echo|session=abc123; theme=dark|a=1&b=two");
    }

    return test::summary("cookie");
}
