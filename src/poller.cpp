#include "poller.hpp"

#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#ifdef HTTP_POLLER_EPOLL
#include <sys/epoll.h>
#endif

namespace http {
namespace {

[[noreturn]] void throw_errno(const std::string& what) {
    throw std::runtime_error(
        what + ": " + std::strerror(errno)
    );
}

} // namespace

#ifdef HTTP_POLLER_EPOLL

// --------------------------------------------------
// EPOLL (Linux)
// --------------------------------------------------
//
// Ядро само хранит набор отслеживаемых сокетов, поэтому epoll_wait
// возвращает только готовые соединения: работа зависит от числа
// событий, а не от числа открытых соединений.

namespace {

// Сколько событий забирать за один вызов epoll_wait.
// Остальные вернутся при следующем вызове.
constexpr int kMaxEvents = 1024;

// Level-triggered: о сокете сообщается, пока в нём есть данные.
// EPOLLONESHOT: после первого события сокет снимается с наблюдения
// до EPOLL_CTL_MOD. Это гарантирует, что соединение не уйдёт
// второму Worker, пока первый его обслуживает.
constexpr std::uint32_t kConnectionEvents =
    EPOLLIN | EPOLLRDHUP | EPOLLONESHOT;

} // namespace

Poller::Poller(int listen_fd, int wake_fd)
    : listen_fd_(listen_fd), wake_fd_(wake_fd) {

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);

    if (epoll_fd_ < 0) {
        throw_errno("epoll_create1");
    }

    for (int fd : {listen_fd_, wake_fd_}) {
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = fd;

        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
            const int saved = errno;
            ::close(epoll_fd_);
            errno = saved;
            throw_errno("epoll_ctl(ADD)");
        }
    }
}

Poller::~Poller() {
    ::close(epoll_fd_);
}

bool Poller::add(int fd) {
    epoll_event ev{};
    ev.events = kConnectionEvents;
    ev.data.fd = fd;

    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) == 0;
}

bool Poller::rearm(int fd) {
    epoll_event ev{};
    ev.events = kConnectionEvents;
    ev.data.fd = fd;

    // Если в сокете уже есть данные, событие придёт сразу.
    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0;
}

void Poller::remove(int fd) {
    // close() и так убрал бы сокет из epoll, но явное удаление
    // не зависит от того, есть ли у fd копии (dup).
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
}

void Poller::wait(int timeout_ms, Events& out) {
    out.listen_ready = false;
    out.wake_ready = false;
    out.ready.clear();

    epoll_event events[kMaxEvents];

    const int n = ::epoll_wait(
        epoll_fd_,
        events,
        kMaxEvents,
        timeout_ms
    );

    if (n < 0) {
        if (errno == EINTR) {
            return;
        }

        throw_errno("epoll_wait");
    }

    for (int i = 0; i < n; ++i) {
        const int fd = events[i].data.fd;

        if (fd == listen_fd_) {
            if (events[i].events & EPOLLERR) {
                throw std::runtime_error(
                    "listening socket epoll error"
                );
            }

            out.listen_ready = true;
        } else if (fd == wake_fd_) {
            out.wake_ready = true;
        } else {
            out.ready.push_back(fd);
        }
    }
}

#else

// --------------------------------------------------
// POLL (macOS и другие системы)
// --------------------------------------------------
//
// poll не хранит состояния в ядре, поэтому массив отслеживаемых
// сокетов собирается заново на каждый вызов: O(число соединений).
// One-shot повторяется вручную: готовое соединение убирается
// из armed_ до rearm().

Poller::Poller(int listen_fd, int wake_fd)
    : listen_fd_(listen_fd), wake_fd_(wake_fd) {}

Poller::~Poller() = default;

bool Poller::add(int fd) {
    armed_.insert(fd);
    return true;
}

bool Poller::rearm(int fd) {
    armed_.insert(fd);
    return true;
}

void Poller::remove(int fd) {
    armed_.erase(fd);
}

void Poller::wait(int timeout_ms, Events& out) {
    out.listen_ready = false;
    out.wake_ready = false;
    out.ready.clear();

    fds_.clear();
    fds_.push_back({listen_fd_, POLLIN, 0});
    fds_.push_back({wake_fd_, POLLIN, 0});

    for (int fd : armed_) {
        fds_.push_back({fd, POLLIN, 0});
    }

    const int n = ::poll(
        fds_.data(),
        static_cast<nfds_t>(fds_.size()),
        timeout_ms
    );

    if (n < 0) {
        if (errno == EINTR) {
            return;
        }

        throw_errno("poll");
    }

    if (n == 0) {
        return;
    }

    if (fds_[0].revents & (POLLERR | POLLNVAL)) {
        throw std::runtime_error(
            "listening socket poll error"
        );
    }

    out.listen_ready = (fds_[0].revents & POLLIN) != 0;
    out.wake_ready = (fds_[1].revents & POLLIN) != 0;

    for (std::size_t i = 2; i < fds_.size(); ++i) {
        if (fds_[i].revents != 0) {
            out.ready.push_back(fds_[i].fd);
            armed_.erase(fds_[i].fd);
        }
    }
}

#endif

} // namespace http
