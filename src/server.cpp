#include "server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "handler.hpp"
#include "http_parser.hpp"
#include "response.hpp"
#include "thread_pool.hpp"

namespace http {
namespace {

constexpr int kPollIntervalMs = 100;

constexpr std::chrono::seconds kIdleTimeout{10};

constexpr std::size_t kReadChunk = 4096;

// RAII для файловых дескрипторов.
class ScopedFd {
public:
    explicit ScopedFd(int fd) : fd_(fd) {}

    ~ScopedFd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    int get() const {
        return fd_;
    }

private:
    int fd_;
};

[[noreturn]] void throw_errno(const std::string& what) {
    throw std::runtime_error(
        what + ": " + std::strerror(errno)
    );
}

bool send_all(int fd, std::string_view data) {
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;
#endif

    while (!data.empty()) {
        const ssize_t n = ::send(
            fd,
            data.data(),
            data.size(),
            kFlags
        );

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }

            return false;
        }

        if (n == 0) {
            return false;
        }

        data.remove_prefix(
            static_cast<std::size_t>(n)
        );
    }

    return true;
}

void configure_client_socket(int fd) {
    int one = 1;

    ::setsockopt(
        fd,
        IPPROTO_TCP,
        TCP_NODELAY,
        &one,
        sizeof(one)
    );

#ifdef SO_NOSIGPIPE
    ::setsockopt(
        fd,
        SOL_SOCKET,
        SO_NOSIGPIPE,
        &one,
        sizeof(one)
    );
#endif

    timeval tv{};
    tv.tv_sec = 5;

    ::setsockopt(
        fd,
        SOL_SOCKET,
        SO_SNDTIMEO,
        &tv,
        sizeof(tv)
    );
}

} // namespace

// --------------------------------------------------
// CONSTRUCTOR
// --------------------------------------------------

Server::Server(
    std::uint16_t port,
    unsigned threads
) : threads_(threads) {

    if (threads_ == 0) {
        throw std::invalid_argument(
            "Server requires at least one worker"
        );
    }

    listen_fd_ = ::socket(
        AF_INET,
        SOCK_STREAM,
        0
    );

    if (listen_fd_ < 0) {
        throw_errno("socket");
    }

    int one = 1;

    ::setsockopt(
        listen_fd_,
        SOL_SOCKET,
        SO_REUSEADDR,
        &one,
        sizeof(one)
    );

    sockaddr_in addr{};

    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (::bind(
            listen_fd_,
            reinterpret_cast<sockaddr*>(&addr),
            sizeof(addr)
        ) < 0) {

        const int saved = errno;

        ::close(listen_fd_);
        listen_fd_ = -1;

        errno = saved;

        throw_errno(
            "bind port " + std::to_string(port)
        );
    }

    if (::listen(listen_fd_, SOMAXCONN) < 0) {
        const int saved = errno;

        ::close(listen_fd_);
        listen_fd_ = -1;

        errno = saved;

        throw_errno("listen");
    }

    socklen_t len = sizeof(addr);

    if (::getsockname(
            listen_fd_,
            reinterpret_cast<sockaddr*>(&addr),
            &len
        ) == 0) {

        port_ = ntohs(addr.sin_port);

    } else {
        port_ = port;
    }
}

// --------------------------------------------------
// DESTRUCTOR
// --------------------------------------------------

Server::~Server() {
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
    }
}

// --------------------------------------------------
// ACCEPTOR + THREAD POOL
// --------------------------------------------------

void Server::run(const std::atomic<bool>& stop) {

    ThreadPool pool(threads_);

    while (!stop.load()) {

        pollfd pfd{};

        pfd.fd = listen_fd_;
        pfd.events = POLLIN;

        const int ready = ::poll(
            &pfd,
            1,
            kPollIntervalMs
        );

        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }

            throw_errno("poll");
        }

        if (ready == 0) {
            continue;
        }

        if (pfd.revents & (POLLERR | POLLNVAL)) {
            throw std::runtime_error(
                "listening socket poll error"
            );
        }

        if (!(pfd.revents & POLLIN)) {
            continue;
        }

        const int client = ::accept(
            listen_fd_,
            nullptr,
            nullptr
        );

        if (client < 0) {
            if (
                errno == EINTR ||
                errno == ECONNABORTED ||
                errno == EAGAIN ||
                errno == EWOULDBLOCK
            ) {
                continue;
            }

            std::cerr
                << "accept failed: "
                << std::strerror(errno)
                << '\n';

            continue;
        }

        configure_client_socket(client);

        // Передаём владение fd рабочей задаче.
        // После успешного enqueue соединение закроет Worker.
        const bool accepted = pool.enqueue(
            [this, client, &stop]() {
                ScopedFd guard(client);

                serve_connection(client, stop);
            }
        );

        // Если пул уже остановлен, Worker не получит fd.
        // Поэтому закрываем его здесь.
        if (!accepted) {
            ::close(client);
        }
    }

    // После выхода из цикла:
    // 1. новые задачи больше не принимаются;
    // 2. очередь дорабатывается;
    // 3. Worker завершаются через join().
    pool.shutdown();
}

// --------------------------------------------------
// CONNECTION HANDLER
// --------------------------------------------------

void Server::serve_connection(
    int fd,
    const std::atomic<bool>& stop
) {
    using Clock = std::chrono::steady_clock;

    std::string buffer;

    char chunk[kReadChunk];

    auto last_activity = Clock::now();

    while (!stop.load()) {

        // 1. Сначала разбираем данные из буфера.

        if (!buffer.empty()) {

            Request request;

            const ParseResult parsed =
                parse_request(buffer, request);

            if (parsed.status == ParseStatus::Complete) {

                Response response =
                    handle_request(request, storage_);

                response.keep_alive =
                    response.keep_alive &&
                    request.keep_alive;

                if (!send_all(fd, serialize(response))) {
                    return;
                }

                buffer.erase(0, parsed.consumed);

                last_activity = Clock::now();

                if (!response.keep_alive) {
                    return;
                }

                continue;
            }

            if (parsed.status == ParseStatus::Error) {

                Response response = json_response(
                    parsed.error_status,
                    R"({"error":"bad request"})"
                );

                response.keep_alive = false;

                send_all(fd, serialize(response));

                return;
            }
        }

        // 2. Ожидаем новые данные.

        pollfd pfd{};

        pfd.fd = fd;
        pfd.events = POLLIN;

        const int ready = ::poll(
            &pfd,
            1,
            kPollIntervalMs
        );

        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }

            return;
        }

        if (ready == 0) {

            if (
                Clock::now() - last_activity >
                kIdleTimeout
            ) {
                return;
            }

            continue;
        }

        if (pfd.revents & (POLLERR | POLLNVAL)) {
            return;
        }

        if (!(pfd.revents & (POLLIN | POLLHUP))) {
            continue;
        }

        const ssize_t n = ::recv(
            fd,
            chunk,
            sizeof(chunk),
            0
        );

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }

            return;
        }

        if (n == 0) {
            return;
        }

        buffer.append(
            chunk,
            static_cast<std::size_t>(n)
        );

        last_activity = Clock::now();
    }
}

} // namespace http