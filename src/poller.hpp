#pragma once

#include <vector>

// На Linux Acceptor ждёт событий через epoll, на остальных системах
// (например, macOS для локальной разработки) — через poll.
// Сборка с -DHTTP_FORCE_POLL=ON включает poll и на Linux:
// так можно сравнить два способа под одинаковой нагрузкой.
#if defined(__linux__) && !defined(HTTP_FORCE_POLL)
#define HTTP_POLLER_EPOLL 1
#endif

#ifndef HTTP_POLLER_EPOLL
#include <poll.h>

#include <unordered_set>
#endif

namespace http {

// Ожидание готовности сокетов для потока Acceptor.
//
// Слушающий сокет и self-pipe отслеживаются постоянно.
// Клиентские соединения — в режиме one-shot: после события соединение
// снимается с наблюдения и уходит Worker. Пока Worker его обслуживает,
// Poller о нём не сообщает. Когда Worker вернёт соединение, Acceptor
// вызывает rearm().
//
// Все методы вызываются только из потока Acceptor.
class Poller {
public:
    struct Events {
        bool listen_ready = false;
        bool wake_ready = false;

        // Клиентские соединения, в которых есть данные,
        // разрыв или ошибка. Они уже сняты с наблюдения.
        std::vector<int> ready;
    };

    Poller(int listen_fd, int wake_fd);

    ~Poller();

    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    // Начать следить за новым соединением.
    // false — не удалось, соединение нужно закрыть.
    bool add(int fd);

    // Снова следить за соединением, которое вернул Worker.
    bool rearm(int fd);

    // Перестать следить за соединением перед его закрытием.
    void remove(int fd);

    // Ждёт событий не дольше timeout_ms. Прерывание сигналом (EINTR)
    // считается пустым результатом.
    void wait(int timeout_ms, Events& out);

    static constexpr const char* backend() {
#ifdef HTTP_POLLER_EPOLL
        return "epoll";
#else
        return "poll";
#endif
    }

private:
    int listen_fd_;
    int wake_fd_;

#ifdef HTTP_POLLER_EPOLL
    int epoll_fd_ = -1;
#else
    // Соединения, за которыми сейчас следим.
    std::unordered_set<int> armed_;

    std::vector<pollfd> fds_;
#endif
};

} // namespace http
