#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

class TcpServer;

class TcpSocket {
    friend class TcpServer;
    friend class TcpClient;
    int fd_ = -1;
    std::string input_;

protected:
    static constexpr std::size_t max_line = 16384;

    [[noreturn]] static void fail(const char* operation) {
        throw std::system_error(errno, std::generic_category(), operation);
    }

    explicit TcpSocket(int fd) : fd_(fd) {
        if (fd < 0) fail("socket");
    }

    TcpSocket() : TcpSocket(::socket(AF_INET, SOCK_STREAM, 0)) {}

    TcpSocket(TcpSocket&& other) noexcept
        : fd_(std::exchange(other.fd_, -1)), input_(std::move(other.input_)) {}

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    ~TcpSocket() {
        if (fd_ >= 0) ::close(fd_);
    }

    static sockaddr_in address(std::uint16_t port, const std::string& ip) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        if (::inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1)
            throw std::invalid_argument("Требуется числовой адрес IPv4");
        return a;
    }

    void send_line(const std::string& text) const {
        if (text.size() > max_line || text.find('\n') != std::string::npos)
            throw std::invalid_argument("Недопустимая длина или перевод строки");
        const auto packet = text + '\n';
        std::size_t offset = 0;
        while (offset < packet.size()) {
            const auto sent = ::send(fd_, packet.data() + offset, packet.size() - offset, 0);
            if (sent < 0 && errno == EINTR) continue;
            if (sent <= 0) fail("send");
            offset += static_cast<std::size_t>(sent);
        }
    }

    // Вычитывает один кусок TCP-потока. Пустое чтение означает EOF.
    bool receive_chunk() {
        char bytes[4096];
        ssize_t size;
        do { size = ::recv(fd_, bytes, sizeof(bytes), 0); } while (size < 0 && errno == EINTR);
        if (size < 0) fail("recv");
        if (size == 0) {
            if (!input_.empty()) throw std::runtime_error("Незавершённая строка");
            return false;
        }
        input_.append(bytes, static_cast<std::size_t>(size));
        return true;
    }

    std::optional<std::string> take_line() {
        const auto end = input_.find('\n');
        if ((end == std::string::npos && input_.size() > max_line) ||
            (end != std::string::npos && end > max_line))
            throw std::runtime_error("Слишком длинная строка");
        if (end == std::string::npos) return std::nullopt;
        auto line = input_.substr(0, end);
        input_.erase(0, end + 1);
        return line;
    }

    std::optional<std::string> receive_line() {
        while (true) {
            if (auto line = take_line()) return line;
            if (!receive_chunk()) return std::nullopt;
        }
    }

    void finish_writing() const { ::shutdown(fd_, SHUT_WR); }
    void disconnect() const { ::shutdown(fd_, SHUT_RDWR); }
};

class TcpClient final : private TcpSocket {
    friend class TcpServer;

    explicit TcpClient(int fd) : TcpSocket(fd) {}

public:
    TcpClient(const std::string& ip, std::uint16_t port) {
        const auto a = address(port, ip);
        if (::connect(fd_, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) < 0)
            fail("connect");
    }

    TcpClient(TcpClient&&) noexcept = default;
    using TcpSocket::disconnect;
    using TcpSocket::finish_writing;
    using TcpSocket::receive_chunk;
    using TcpSocket::receive_line;
    using TcpSocket::send_line;
    using TcpSocket::take_line;
};

class TcpServer final : private TcpSocket {
public:
    explicit TcpServer(std::uint16_t port) {
        const int yes = 1;
        if (::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0)
            fail("setsockopt");
        const auto a = address(port, "127.0.0.1");
        if (::bind(fd_, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) < 0)
            fail("bind");
        if (::listen(fd_, 32) < 0) fail("listen");
    }

    std::uint16_t port() const {
        sockaddr_in a{};
        socklen_t length = sizeof(a);
        if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &length) < 0)
            fail("getsockname");
        return ntohs(a.sin_port);
    }

    TcpClient accept_client() const {
        int fd;
        do { fd = ::accept(fd_, nullptr, nullptr); } while (fd < 0 && errno == EINTR);
        TcpClient client(fd);
        const timeval limit{2, 0};
        if (::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)) < 0)
            fail("setsockopt");
        return client;
    }

    // Индекс 0 соответствует слушающему сокету, остальные — клиентам.
    std::vector<bool> ready(const std::vector<TcpClient*>& clients) const {
        std::vector<pollfd> watches{{fd_, POLLIN, 0}};
        for (const auto* client : clients) watches.push_back({client->fd_, POLLIN, 0});
        int count;
        do { count = ::poll(watches.data(), watches.size(), -1); } while (count < 0 && errno == EINTR);
        if (count < 0) fail("poll");
        std::vector<bool> result;
        for (const auto& watch : watches) result.push_back(watch.revents != 0);
        return result;
    }
};
