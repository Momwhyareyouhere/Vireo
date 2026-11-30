#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>

struct ssl_st;

namespace talon::net {

// A TCP connection, optionally wrapped in TLS (via OpenSSL). Blocking I/O
// with a timeout on every operation.
class Connection {
public:
    static std::expected<std::unique_ptr<Connection>, std::string>
    open(const std::string& host, uint16_t port, bool useTls, std::chrono::milliseconds timeout);

    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    std::expected<void, std::string> writeAll(std::string_view data);

    // Reads up to `size` bytes. Returns 0 when the peer closed the connection.
    std::expected<size_t, std::string> read(char* buffer, size_t size);

private:
    explicit Connection(int fd) : m_fd(fd) {}
    std::expected<void, std::string> startTls(const std::string& host);

    int m_fd = -1;
    ssl_st* m_ssl = nullptr;
};

} // namespace talon::net
