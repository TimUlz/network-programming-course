// Основа учебных комментариев — ветка tftp_proto. Форматы ERROR и WRQ уточнены.
// https://github.com/worriedlemon/TOPCollege-SysNet/tree/tftp_proto
// TFTP - Trivial FTP, описан в RFC 1350
// TFTP - бинарный, формат пакета:
//
// +--------------+--------------------------------+
// | OC (2 б. BE) |          DATA (514 б.)         |
// +--------------+--------------------------------+
//
// TFTP построен поверх протокола UDP и для него выделен основной порт 69.
// Команды посылаются вместе с данными:
// 0x0001 = RRQ (Read Request) - запрос на чтение (получение файла с удаленного ресурса)
// 0x0002 = WRQ (Write Request) - запрос на запись (передача файла на удаленный ресурс)
// 0x0003 = DATA - отправляемые данные файла
// 0x0004 = ACK (Acknowledged) - подтверждение получения данных
// 0x0005 = ERROR - пакет данных, хранящий ошибочное сообщение
//
// 1) Для RRQ/WRQ:
// +--------------+-----------------+----+-----------------+----+
// | OC (2 б. BE) | PATH (C-string) | \0 | MODE (C-string) | \0 | ...
// +--------------+-----------------+----+-----------------+----+
// 2) Для ERROR:
// 2) Для ERROR:
// | OC (2 б. BE) | Код ошибки (2 б. BE) | Сообщение | \0 |
// 3) Для DATA:
// +--------------+--------------+---------------------------+
// | OC (2 б. BE) | PN (2 б. BE) | BYTES (512 б. или меньше) |
// +--------------+--------------+---------------------------+
//
// Здесь:
// PN — номер блока. У запроса WRQ первый ответ — ACK 0, а DATA начинается с 1.
// BYTES — полезная нагрузка; длина меньше 512 байт означает конец файла.
// При размере файла, кратном 512 байтам, последний блок DATA пустой.
// 4) Для ACK
// +--------------+--------------+
// | OC (2 б. BE) | PN (2 б. BE) |
// +--------------+--------------+

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;
using Bytes = std::vector<unsigned char>;
using Clock = std::chrono::steady_clock;
constexpr int block_size = 512, timeout_ms = 1000, retries = 4;
enum Opcode : std::uint16_t { RRQ = 1, WRQ, DATA, ACK, ERROR };

[[noreturn]] void fail(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

class FileDescriptor {
    int fd_;
public:
    explicit FileDescriptor(int fd) : fd_(fd) { if (fd < 0) fail("open/socket"); }
    ~FileDescriptor() { ::close(fd_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    int get() const { return fd_; }
};

// Двухбайтовые поля TFTP передаются в сетевом порядке (Big Endian).
std::uint16_t word(const Bytes& p, std::size_t offset) {
    return static_cast<std::uint16_t>((p.at(offset) << 8) | p.at(offset + 1));
}

Bytes packet(Opcode opcode, std::uint16_t number) {
    return {0, static_cast<unsigned char>(opcode),
            static_cast<unsigned char>(number >> 8), static_cast<unsigned char>(number)};
}

Bytes error_packet(std::uint16_t code, const std::string& message) {
    auto p = packet(ERROR, code);
    p.insert(p.end(), message.begin(), message.end());
    p.push_back(0);
    return p;
}

void send_packet(int fd, const Bytes& p) {
    if (::send(fd, p.data(), p.size(), 0) != static_cast<ssize_t>(p.size())) fail("send");
}

Bytes receive(int fd, int milliseconds) {
    pollfd poller{fd, POLLIN, 0};
    int ready;
    do { ready = ::poll(&poller, 1, milliseconds); } while (ready < 0 && errno == EINTR);
    if (ready < 0) fail("poll");
    if (ready == 0) return {};
    std::array<unsigned char, 65536> buffer{};
    const auto length = ::recv(fd, buffer.data(), buffer.size(), 0);
    if (length < 0) fail("recv");
    if (length == 0) return {0}; // Не путать пустую дейтаграмму с тайм-аутом.
    return Bytes(buffer.begin(), buffer.begin() + length);
}

// RRQ и WRQ содержат имя и режим, разделённые нулевыми байтами.
std::string filename(const Bytes& p) {
    if (p.size() < 5 || p.size() > 516 || p.back() != 0)
        throw std::invalid_argument("Malformed request");
    const auto first = std::find(p.begin() + 2, p.end(), 0);
    if (first == p.end() - 1) throw std::invalid_argument("Missing mode");
    const auto last = std::find(first + 1, p.end(), 0);
    std::string name(p.begin() + 2, first), mode(first + 1, last);
    for (auto& ch : mode) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    // Не согласованные опции клиента игнорируются, размер блока остаётся 512.
    if (mode != "octet") throw std::invalid_argument("Only octet mode is supported");
    if (name.empty() || name.front() == '.' || name.size() > 200 ||
        name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        std::any_of(name.begin(), name.end(), [](unsigned char ch) { return ch < 32 || ch == 127; }))
        throw std::invalid_argument("Invalid filename");
    return name;
}

void write_all(int fd, const Bytes& p) {
    std::size_t pos = 4;
    while (pos < p.size()) {
        const auto written = ::write(fd, p.data() + pos, p.size() - pos);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) fail("write");
        pos += static_cast<std::size_t>(written);
    }
}

// Неполная загрузка остаётся во временном файле в той же папке.
class Upload {
    std::string temporary_;
    FileDescriptor file_;

    static int create(std::string& path) {
        const auto fd = ::mkstemp(path.data());
        if (fd < 0) fail("mkstemp");
        return fd;
    }

public:
    explicit Upload(const fs::path& directory)
        : temporary_((directory / ".upload-XXXXXX").string()), file_(create(temporary_)) {}
    ~Upload() { ::unlink(temporary_.c_str()); }
    void append(const Bytes& p) { write_all(file_.get(), p); }

    // Создаём итоговое имя атомарно. При совпадении пробуем суффикс _1, _2 и далее.
    fs::path publish(const fs::path& requested) {
        if (::fsync(file_.get()) < 0) fail("fsync");
        auto result = requested;
        for (int n = 1; n <= 10000; ++n) {
            if (::link(temporary_.c_str(), result.c_str()) == 0) return result;
            if (errno != EEXIST) fail("link");
            result = requested.parent_path() /
                (requested.stem().string() + "_" + std::to_string(n) + requested.extension().string());
        }
        throw std::runtime_error("Too many files with the same name");
    }
};

// Отправляем пакет и ждём ответ с нужным номером. По тайм-ауту повторяем отправку.
Bytes exchange(int fd, const Bytes& outgoing, Opcode expected_opcode, std::uint16_t block) {
    for (int attempt = 0; attempt < retries; ++attempt) {
        send_packet(fd, outgoing);
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        while (Clock::now() < deadline) {
            const auto time_left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - Clock::now()).count();
            const auto p = receive(fd, static_cast<int>(std::max<long long>(1, time_left)));
            if (p.empty()) break;
            if (p.size() < 4) continue;
            const auto opcode = word(p, 0);
            if (opcode == ERROR) throw std::runtime_error("Client aborted transfer");
            if (opcode != expected_opcode) continue;
            if ((opcode == DATA && p.size() > 4 + block_size) ||
                (opcode == ACK && p.size() != 4))
                throw std::invalid_argument("Invalid block length");
            const auto number = word(p, 2);
            if (number == block) return p;
            if (opcode == DATA && number == static_cast<std::uint16_t>(block - 1))
                send_packet(fd, outgoing); // Повтор предыдущего DATA без повторной записи.
        }
    }
    throw std::runtime_error("Transfer timed out");
}

// WRQ: ACK 0 запускает передачу, следующие ACK подтверждают записанные блоки.
void write_request(int fd, const fs::path& requested) {
    Upload upload(requested.parent_path());
    auto ack = packet(ACK, 0);
    std::size_t total = 0;
    for (std::uint16_t n = 1;; ++n) {
        const auto p = exchange(fd, ack, DATA, n);
        upload.append(p);
        total += p.size() - 4;
        ack = packet(ACK, n);
        if (p.size() < 4 + block_size) {
            const auto saved = upload.publish(requested);
            send_packet(fd, ack);
            std::cout << "WRQ " << requested.filename().string() << " → "
                      << saved.filename().string() << " (" << total << " байт)" << std::endl;
            // После финального ACK повторяем его, если клиент повторил последний DATA.
            const auto deadline = Clock::now() + std::chrono::milliseconds(1250);
            while (Clock::now() < deadline) {
                try {
                    const auto time_left = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - Clock::now()).count();
                    const auto duplicate = receive(fd, static_cast<int>(std::max<long long>(1, time_left)));
                    if (duplicate.empty()) break;
                    if (duplicate == p) send_packet(fd, ack);
                } catch (const std::system_error&) { break; }
            }
            return;
        }
    }
}

// RRQ: отправляем DATA с последовательными номерами и ждём ACK каждого блока.
void read_request(int fd, const fs::path& path) {
    FileDescriptor input(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    struct stat status{};
    if (::fstat(input.get(), &status) < 0) fail("fstat");
    if (!S_ISREG(status.st_mode)) throw std::invalid_argument("Not a regular file");
    for (std::uint16_t n = 1;; ++n) {
        auto p = packet(DATA, n);
        std::array<unsigned char, block_size> data{};
        ssize_t size;
        do { size = ::read(input.get(), data.data(), data.size()); } while (size < 0 && errno == EINTR);
        if (size < 0) fail("read");
        p.insert(p.end(), data.begin(), data.begin() + size);
        exchange(fd, p, ACK, n);
        if (size < block_size) return;
    }
}

int main(int argc, char** argv) {
    try {
        const long port = argc > 1 ? std::stol(argv[1]) : 6969;
        if (port < 0 || port > 65535) throw std::invalid_argument("Invalid port");
        const fs::path directory = argc > 2 ? argv[2] : FILES_PATH;
        fs::create_directories(directory);
        // AF_INET выбирает IPv4, SOCK_DGRAM — UDP. Сокет слушает только localhost.
        const FileDescriptor listener(::socket(AF_INET, SOCK_DGRAM, 0));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<std::uint16_t>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0)
            fail("bind");
        socklen_t address_size = sizeof(address);
        if (::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &address_size) < 0)
            fail("getsockname");
        std::cout << "READY " << ntohs(address.sin_port) << std::endl;
        for (;;) {
            sockaddr_in peer{};
            socklen_t peer_size = sizeof(peer);
            std::array<unsigned char, 65536> buffer{};
            const auto n = ::recvfrom(listener.get(), buffer.data(), buffer.size(), 0,
                                      reinterpret_cast<sockaddr*>(&peer), &peer_size);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) fail("recvfrom");
            const Bytes request(buffer.begin(), buffer.begin() + n);
            // У каждой передачи свой UDP-порт, с него же отправляется первый ответ.
            FileDescriptor transfer(::socket(AF_INET, SOCK_DGRAM, 0));
            if (::connect(transfer.get(), reinterpret_cast<sockaddr*>(&peer), sizeof(peer)) < 0)
                fail("connect");
            try {
                if (request.size() < 2) throw std::invalid_argument("Missing opcode");
                const auto op = word(request, 0);
                if (op != RRQ && op != WRQ) throw std::invalid_argument("Unsupported opcode");
                const auto path = directory / filename(request);
                if (op == WRQ) write_request(transfer.get(), path);
                else read_request(transfer.get(), path);
            } catch (const std::exception& e) {
                std::cerr << e.what() << '\n';
                const auto* system = dynamic_cast<const std::system_error*>(&e);
                const auto code = dynamic_cast<const std::invalid_argument*>(&e) ? 4 :
                    (system && system->code().value() == ENOSPC) ? 3 :
                    (system && system->code().value() == ENOENT) ? 1 : 0;
                try { send_packet(transfer.get(), error_packet(code, "Transfer failed")); }
                catch (const std::system_error&) {}
            }
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
