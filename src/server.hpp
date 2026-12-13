#pragma once

#include <atomic>
#include <cstdint>

#include "storage.hpp"

namespace http {

class Server {
public:
    // port = 0 означает автоматический выбор свободного порта.
    // threads — количество Worker в ThreadPool.
    explicit Server(
        std::uint16_t port,
        unsigned threads = 1
    );

    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    std::uint16_t port() const {
        return port_;
    }

    // Запускает Acceptor и фиксированный пул Worker.
    void run(const std::atomic<bool>& stop);

private:
    void serve_connection(
        int fd,
        const std::atomic<bool>& stop
    );

    int listen_fd_ = -1;
    std::uint16_t port_ = 0;

    unsigned threads_ = 1;

    Storage storage_;
};

} // namespace http