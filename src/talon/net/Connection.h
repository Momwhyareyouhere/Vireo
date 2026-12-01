#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>

struct ssl_st;

namespace talon::net {

// A TCP connection, optionally wrapped in TLS (via OpenSSL). Blocking I/O
// with a timeout on every operation.
class Connection {
public:
    // `stop` cancels waiting for data within ~100 ms.
    static std::expected<std::unique_ptr<Connection>, std::string>
    open(const std::string& host, uint16_t port, bool useTls, std::chrono::milliseconds timeout, std::stop_token stop = {});

    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    std::expected<void, std::string> writeAll(std::string_view data);

    // Reads up to `size` bytes. Returns 0 when the peer closed the connection.
    std::expected<size_t, std::string> read(char* buffer, size_t size);

    // For a kept-alive connection used by another load: its cancellation
    // and timeout.
    void rebind(std::stop_token stop, std::chrono::milliseconds timeout)
    {
        m_stop = std::move(stop);
        m_timeout = timeout;
    }

    // An idle connection is still usable if the server hasn't closed it
    // (or sent anything unasked).
    bool idleAndOpen() const;

private:
    Connection(int fd, std::chrono::milliseconds timeout, std::stop_token stop)
        : m_fd(fd), m_timeout(timeout), m_stop(std::move(stop)) {}
    std::expected<void, std::string> startTls(const std::string& host);
    std::expected<void, std::string> waitReadable();

    int m_fd = -1;
    std::chrono::milliseconds m_timeout;
    std::stop_token m_stop;
    ssl_st* m_ssl = nullptr;
};

} // namespace talon::net
