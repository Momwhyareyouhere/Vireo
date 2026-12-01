#include "talon/net/Connection.h"

#include <cerrno>
#include <cstring>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

namespace talon::net {

namespace {

std::string errnoString(int error)
{
    if (error == EAGAIN || error == EWOULDBLOCK || error == EINPROGRESS || error == ETIMEDOUT)
        return "timed out";
    return std::strerror(error);
}

std::string takeSslError()
{
    unsigned long error = ERR_get_error();
    ERR_clear_error();
    if (error == 0)
        return "unknown TLS error";
    char buffer[256];
    ERR_error_string_n(error, buffer, sizeof buffer);
    return buffer;
}

// One TLS context for the whole process: loading the system CA store is
// the slow part of setting up TLS, so it only happens once.
SSL_CTX* sharedTlsContext()
{
    static SSL_CTX* context = [] () -> SSL_CTX* {
        SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
        if (!ctx)
            return nullptr;
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_default_verify_paths(ctx);
        // Many servers close without a TLS close_notify; treat that as EOF.
        SSL_CTX_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
        static const unsigned char alpn[] = "\x08http/1.1";
        SSL_CTX_set_alpn_protos(ctx, alpn, sizeof alpn - 1);
        return ctx;
    }();
    return context;
}

void setTimeouts(int fd, std::chrono::milliseconds timeout)
{
    timeval tv {};
    tv.tv_sec = static_cast<time_t>(timeout.count() / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv); // on Linux this also bounds connect()
}

} // namespace

std::expected<std::unique_ptr<Connection>, std::string>
Connection::open(const std::string& host, uint16_t port, bool useTls, std::chrono::milliseconds timeout, std::stop_token stop)
{
    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* results = nullptr;
    std::string portString = std::to_string(port);
    if (int rc = getaddrinfo(host.c_str(), portString.c_str(), &hints, &results); rc != 0)
        return std::unexpected("cannot resolve " + host + ": " + gai_strerror(rc));

    // Try every address (IPv6 and IPv4) until one connects.
    int fd = -1;
    std::string lastError = "no addresses";
    for (addrinfo* ai = results; ai && !stop.stop_requested(); ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            lastError = errnoString(errno);
            continue;
        }
        setTimeouts(fd, timeout);
        if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        lastError = errnoString(errno);
        ::close(fd);
        fd = -1;
    }
    freeaddrinfo(results);

    if (fd < 0)
        return std::unexpected("cannot connect to " + host + ":" + portString + ": " + lastError);

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    if (stop.stop_requested()) {
        if (fd >= 0)
            ::close(fd);
        return std::unexpected("cancelled");
    }

    std::unique_ptr<Connection> connection(new Connection(fd, timeout, std::move(stop)));
    if (useTls) {
        if (auto result = connection->startTls(host); !result)
            return std::unexpected(result.error());
    }
    return connection;
}

std::expected<void, std::string> Connection::startTls(const std::string& host)
{
    SSL_CTX* ctx = sharedTlsContext();
    if (!ctx)
        return std::unexpected("TLS is unavailable: " + takeSslError());

    m_ssl = SSL_new(ctx);
    if (!m_ssl)
        return std::unexpected("TLS setup failed: " + takeSslError());
    SSL_set_fd(m_ssl, m_fd);

    bool isIpAddress = host.find(':') != std::string::npos
        || host.find_first_not_of("0123456789.") == std::string::npos;
    if (isIpAddress) {
        X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(m_ssl), host.c_str());
    } else {
        SSL_set_tlsext_host_name(m_ssl, host.c_str()); // SNI
        // The certificate must match the host name.
        X509_VERIFY_PARAM_set1_host(SSL_get0_param(m_ssl), host.c_str(), host.size());
    }

    if (SSL_connect(m_ssl) != 1) {
        long verify = SSL_get_verify_result(m_ssl);
        if (verify != X509_V_OK) {
            ERR_clear_error();
            return std::unexpected("certificate error for " + host + ": " + X509_verify_cert_error_string(verify));
        }
        return std::unexpected("TLS handshake with " + host + " failed: " + takeSslError());
    }
    return {};
}

Connection::~Connection()
{
    if (m_ssl)
        SSL_free(m_ssl);
    if (m_fd >= 0)
        ::close(m_fd);
}

std::expected<void, std::string> Connection::writeAll(std::string_view data)
{
    while (!data.empty()) {
        size_t written = 0;
        if (m_ssl) {
            if (SSL_write_ex(m_ssl, data.data(), data.size(), &written) != 1)
                return std::unexpected("TLS write failed: " + takeSslError());
        } else {
            ssize_t n = ::send(m_fd, data.data(), data.size(), MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return std::unexpected("write failed: " + errnoString(errno));
            }
            written = static_cast<size_t>(n);
        }
        data.remove_prefix(written);
    }
    return {};
}

// Waits for data in short slices so a stop request is noticed quickly.
bool Connection::idleAndOpen() const
{
    if (m_ssl && SSL_pending(m_ssl) > 0)
        return false;
    char byte;
    ssize_t n = ::recv(m_fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0)
        return false; // the server closed it
    if (n < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK; // nothing waiting: open
    // Bytes waiting: with TLS 1.3 that's normal (session tickets sent after
    // the handshake, which OpenSSL reads along with the next response);
    // on plain HTTP it's unasked-for junk.
    return m_ssl != nullptr;
}

std::expected<void, std::string> Connection::waitReadable()
{
    if (m_ssl && SSL_pending(m_ssl) > 0)
        return {};
    auto deadline = std::chrono::steady_clock::now() + m_timeout;
    for (;;) {
        if (m_stop.stop_requested())
            return std::unexpected("cancelled");
        pollfd p { m_fd, POLLIN, 0 };
        int rc = ::poll(&p, 1, 100);
        if (rc > 0)
            return {};
        if (rc < 0 && errno != EINTR)
            return std::unexpected("read failed: " + errnoString(errno));
        if (std::chrono::steady_clock::now() > deadline)
            return std::unexpected("timed out");
    }
}

std::expected<size_t, std::string> Connection::read(char* buffer, size_t size)
{
    if (auto ready = waitReadable(); !ready)
        return std::unexpected(ready.error());

    if (m_ssl) {
        size_t got = 0;
        errno = 0;
        int rc = SSL_read_ex(m_ssl, buffer, size, &got);
        if (rc == 1)
            return got;
        switch (SSL_get_error(m_ssl, rc)) {
        case SSL_ERROR_ZERO_RETURN:
            return 0;
        case SSL_ERROR_SYSCALL:
            if (errno == 0)
                return 0;
            return std::unexpected("read failed: " + errnoString(errno));
        default:
            return std::unexpected("TLS read failed: " + takeSslError());
        }
    }

    for (;;) {
        ssize_t n = ::recv(m_fd, buffer, size, 0);
        if (n >= 0)
            return static_cast<size_t>(n);
        if (errno != EINTR)
            return std::unexpected("read failed: " + errnoString(errno));
    }
}

} // namespace talon::net
