#pragma once

#include <atomic>
#include <cstdint>

#include "storage.hpp"

namespace http {

struct Connection;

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
    //
    // Acceptor (вызывающий поток) через poll() следит за слушающим
    // сокетом и за всеми простаивающими keep-alive соединениями.
    // Соединение, в котором появились данные, кладётся в общую
    // очередь пула. Worker отвечает на все уже пришедшие запросы
    // и возвращает соединение Acceptor, а не держит его до закрытия.
    void run(const std::atomic<bool>& stop);

private:
    // Выполняется в Worker. Читает доступные данные и отвечает
    // на все полностью пришедшие запросы.
    // true — соединение нужно вернуть Acceptor для ожидания
    // следующих запросов, false — соединение нужно закрыть.
    bool serve_ready(
        Connection& connection,
        const std::atomic<bool>& stop
    );

    int listen_fd_ = -1;
    std::uint16_t port_ = 0;

    unsigned threads_ = 1;

    Storage storage_;
};

} // namespace http
