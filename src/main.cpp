#include "tcp.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <csignal>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

std::string required_line(TcpClient& client) {
    auto line = client.receive_line();
    if (!line) throw std::runtime_error("Соединение закрыто до получения данных");
    return std::move(*line);
}

int gesture(const std::string& name) {
    const std::array<std::string, 3> names{"rock", "paper", "scissors"};
    const auto it = std::find(names.begin(), names.end(), name);
    if (it == names.end()) throw std::invalid_argument("Жест: rock, paper или scissors");
    return static_cast<int>(it - names.begin());
}

void play(TcpServer& server) {
    auto first = server.accept_client();
    auto second = server.accept_client();
    try {
        const auto a = gesture(required_line(first));
        const auto b = gesture(required_line(second));
        const int difference = (a - b + 3) % 3;
        first.send_line(difference == 0 ? "draw" : difference == 1 ? "win" : "lose");
        second.send_line(difference == 0 ? "draw" : difference == 1 ? "lose" : "win");
        std::cout << "Раунд завершён\n";
    } catch (const std::invalid_argument&) {
        first.send_line("error: invalid gesture");
        second.send_line("error: invalid gesture");
    }
}

struct Ticket {
    std::string name;
    std::string description;
    int priority;
    double hours;
};

std::string encode(const Ticket& value) {
    std::ostringstream line;
    line.precision(17);
    line << std::quoted(value.name) << ' ' << std::quoted(value.description)
         << ' ' << value.priority << ' ' << value.hours;
    return line.str();
}

Ticket decode(const std::string& packet) {
    std::istringstream input(packet);
    Ticket value{};
    if (!(input >> std::quoted(value.name) >> std::quoted(value.description)
                >> value.priority >> value.hours) ||
        value.name.empty() || value.description.empty() || value.priority < 1 ||
        value.priority > 5 || !std::isfinite(value.hours) || value.hours <= 0)
        throw std::invalid_argument("Неверные поля заявки");
    input >> std::ws;
    if (!input.eof()) throw std::invalid_argument("Лишние данные в заявке");
    return value;
}

void save_ticket(TcpClient& client) {
    try {
        const auto value = decode(required_line(client));
        std::ostringstream text;
        text << "Имя: " << value.name << "\nПроблема: " << value.description
             << "\nПриоритет: " << value.priority << "\nЧасы: " << value.hours << '\n';
        std::ofstream log("tickets.log", std::ios::app);
        if (!(log << text.str() << '\n' << std::flush)) {
            client.send_line("error: log not saved");
            return;
        }
        std::cout << text.str() << std::flush;
        client.send_line("ok: saved");
    } catch (const std::invalid_argument&) {
        client.send_line("error: invalid ticket");
    }
}

struct Peer {
    explicit Peer(TcpClient client) : socket(std::move(client)) {}
    TcpClient socket;
    std::string name;
    std::mutex writing;
};

class Room {
    bool broadcast_;
    std::mutex mutex_;
    std::vector<std::shared_ptr<Peer>> peers_;

public:
    explicit Room(bool broadcast) : broadcast_(broadcast) {}

    void join(const std::shared_ptr<Peer>& peer) {
        std::lock_guard lock(mutex_);
        peers_.push_back(peer);
        std::cout << "Клиент подключён" << std::endl;
    }

    void leave(const std::shared_ptr<Peer>& peer) {
        std::lock_guard lock(mutex_);
        peers_.erase(std::remove(peers_.begin(), peers_.end(), peer), peers_.end());
    }

    void receive(const std::shared_ptr<Peer>& sender, const std::string& line) {
        if (sender->name.empty()) {
            if (line.empty() || line.size() > 64)
                throw std::invalid_argument("Имя должно содержать 1–64 байта");
            sender->name = line;
            return;
        }
        if (line.size() > 4096) throw std::invalid_argument("Сообщение слишком длинное");
        const auto message = sender->name + ": " + line;
        std::vector<std::shared_ptr<Peer>> snapshot;
        {
            std::lock_guard lock(mutex_);
            std::cout << message << std::endl;
            if (broadcast_) snapshot = peers_;
        }
        for (const auto& peer : snapshot) {
            if (peer == sender) continue;
            std::lock_guard lock(peer->writing);
            try { peer->socket.send_line(message); }
            catch (const std::exception&) { peer->socket.disconnect(); }
        }
    }
};

void threaded(TcpServer& server, bool broadcast) {
    auto room = std::make_shared<Room>(broadcast);
    while (true) {
        auto peer = std::make_shared<Peer>(server.accept_client());
        room->join(peer);
        std::thread([room, peer] {
            try {
                while (auto line = peer->socket.receive_line()) room->receive(peer, *line);
            } catch (const std::exception&) {
                peer->socket.disconnect();
            }
            room->leave(peer);
        }).detach();
    }
}

void polling(TcpServer& server) {
    Room room(true);
    std::vector<std::shared_ptr<Peer>> peers;
    while (true) {
        std::vector<TcpClient*> sockets;
        for (const auto& peer : peers) sockets.push_back(&peer->socket);
        const auto ready = server.ready(sockets);
        for (std::size_t i = sockets.size(); i > 0; --i) {
            if (!ready[i]) continue;
            const auto& peer = peers[i - 1];
            try {
                if (peer->socket.receive_chunk()) {
                    while (auto line = peer->socket.take_line()) room.receive(peer, *line);
                    continue;
                }
            } catch (const std::exception&) {
                peer->socket.disconnect();
            }
            room.leave(peer);
            peers.erase(peers.begin() + static_cast<std::ptrdiff_t>(i - 1));
        }
        if (ready[0]) {
            auto peer = std::make_shared<Peer>(server.accept_client());
            room.join(peer);
            peers.push_back(std::move(peer));
        }
    }
}

std::string prompt(const char* label) {
    std::cout << label << ": " << std::flush;
    std::string text;
    if (!std::getline(std::cin, text)) throw std::runtime_error("Ввод прерван");
    return text;
}

void chat_client(TcpClient& socket, const std::string& name) {
    socket.send_line(name);
    std::thread incoming([&] {
        try {
            while (auto line = socket.receive_line()) std::cout << *line << std::endl;
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
        }
    });
    try {
        std::string line;
        while (std::getline(std::cin, line) && line != "/quit") socket.send_line(line);
        socket.finish_writing();
    } catch (...) {
        socket.disconnect();
        incoming.join();
        throw;
    }
    incoming.join();
}

std::uint16_t read_port(const std::string& text) {
    std::size_t end;
    const auto port = std::stoi(text, &end);
    if (end != text.size() || port < 0 || port > 65535)
        throw std::invalid_argument("Неверный порт");
    return static_cast<std::uint16_t>(port);
}

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    try {
        if (argc < 4) {
            std::cerr << "network server echo|game|tickets|log|threads|poll PORT\n"
                         "network client echo|game|tickets|chat PORT [VALUE] [IP]\n";
            return 2;
        }
        const std::string role = argv[1], mode = argv[2];
        const auto port = read_port(argv[3]);
        if (role == "server") {
            TcpServer server(port);
            std::cout << "READY " << server.port() << std::endl;
            if (mode == "game") play(server);
            else if (mode == "poll") polling(server);
            else if (mode == "threads" || mode == "log") threaded(server, mode == "threads");
            else if (mode == "echo" || mode == "tickets") {
                auto peer = server.accept_client();
                if (mode == "echo") peer.send_line("echo: " + required_line(peer));
                else save_ticket(peer);
            } else throw std::invalid_argument("Неизвестный режим сервера");
        } else if (role == "client") {
            TcpClient socket(argc > 5 ? argv[5] : "127.0.0.1", port);
            if (mode == "chat") {
                chat_client(socket, argc > 4 ? argv[4] : prompt("Имя"));
            } else {
                if (mode == "tickets") {
                    Ticket ticket{prompt("Имя"), prompt("Проблема"),
                                  std::stoi(prompt("Приоритет 1–5")),
                                  std::stod(prompt("Часы"))};
                    socket.send_line(encode(decode(encode(ticket))));
                } else if (mode == "game" || mode == "echo") {
                    const std::string value = argc > 4 ? argv[4] : prompt("Данные");
                    if (mode == "game") gesture(value);
                    socket.send_line(value);
                } else throw std::invalid_argument("Неизвестный режим клиента");
                std::cout << required_line(socket) << '\n';
            }
        } else throw std::invalid_argument("Ожидается server или client");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
