#include "server.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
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
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "handler.hpp"
#include "http_parser.hpp"
#include "response.hpp"
#include "thread_pool.hpp"

namespace http {

using Clock = std::chrono::steady_clock;

// Состояние одного клиентского соединения.
// В каждый момент соединением владеет ровно один поток:
// либо Acceptor (соединение ждёт данных), либо один Worker
// (соединение обслуживается). Поэтому полям не нужен mutex.
struct Connection {
    explicit Connection(int fd)
        : fd(fd), last_activity(Clock::now()) {}

    ~Connection() {
        if (fd >= 0) {
            ::close(fd);
        }
    }

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    int fd;

    // Прочитанные, но ещё не разобранные байты (начало следующего запроса).
    std::string buffer;

    Clock::time_point last_activity;
};

namespace {

using ConnectionPtr = std::shared_ptr<Connection>;

constexpr int kPollIntervalMs = 100;

// Простаивающее keep-alive соединение закрывается через это время.
constexpr std::chrono::seconds kIdleTimeout{10};

// Как часто Acceptor проверяет таймауты простоя.
constexpr std::chrono::milliseconds kSweepInterval{500};

constexpr std::size_t kReadChunk = 16 * 1024;

// За один заход Worker читает не больше одного запроса максимального
// размера. Остаток останется в сокете, и poll() снова отдаст соединение
// в очередь. Так один клиент не раздувает память и не занимает Worker
// бесконечно.
constexpr std::size_t kMaxReadPerDispatch =
    kMaxHeaderBytes + kMaxBodyBytes;

// Сколько соединений принимать за одно пробуждение Acceptor.
constexpr int kMaxAcceptsPerWakeup = 256;

[[noreturn]] void throw_errno(const std::string& what) {
    throw std::runtime_error(
        what + ": " + std::strerror(errno)
    );
}

void set_nonblocking(int fd, bool enabled) {
    const int flags = ::fcntl(fd, F_GETFL, 0);

    if (flags < 0) {
        throw_errno("fcntl(F_GETFL)");
    }

    const int updated = enabled
        ? (flags | O_NONBLOCK)
        : (flags & ~O_NONBLOCK);

    if (::fcntl(fd, F_SETFL, updated) < 0) {
        throw_errno("fcntl(F_SETFL)");
    }
}

void set_cloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD, 0);

    if (flags >= 0) {
        ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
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
    // На macOS/BSD принятый сокет наследует O_NONBLOCK слушающего,
    // на Linux — нет. Делаем поведение одинаковым: запись блокирующая
    // (с таймаутом SO_SNDTIMEO), чтение — через MSG_DONTWAIT.
    set_nonblocking(fd, false);
    set_cloexec(fd);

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

// Канал, по которому Worker возвращают соединения Acceptor.
// Список защищён mutex, а self-pipe будит Acceptor из poll().
class ReturnChannel {
public:
    ReturnChannel() {
        int fds[2];

        if (::pipe(fds) < 0) {
            throw_errno("pipe");
        }

        read_fd_ = fds[0];
        write_fd_ = fds[1];

        for (int fd : fds) {
            set_cloexec(fd);
            set_nonblocking(fd, true);
        }
    }

    ~ReturnChannel() {
        ::close(read_fd_);
        ::close(write_fd_);
    }

    ReturnChannel(const ReturnChannel&) = delete;
    ReturnChannel& operator=(const ReturnChannel&) = delete;

    int read_fd() const {
        return read_fd_;
    }

    void push(ConnectionPtr connection) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            items_.push_back(std::move(connection));
        }

        // Если pipe уже заполнен, write вернёт EAGAIN. Это нормально:
        // Acceptor и так проснётся, потому что pipe не пуст.
        const char byte = 1;
        [[maybe_unused]] const ssize_t n =
            ::write(write_fd_, &byte, 1);
    }

    std::vector<ConnectionPtr> take() {
        std::vector<ConnectionPtr> result;

        std::lock_guard<std::mutex> lock(mutex_);
        result.swap(items_);

        return result;
    }

    void drain_wakeups() {
        char sink[256];

        while (::read(read_fd_, sink, sizeof(sink)) > 0) {
        }
    }

private:
    int read_fd_ = -1;
    int write_fd_ = -1;

    std::mutex mutex_;
    std::vector<ConnectionPtr> items_;
};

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

    auto fail = [this](const std::string& what) {
        const int saved = errno;

        ::close(listen_fd_);
        listen_fd_ = -1;

        errno = saved;

        throw_errno(what);
    };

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
        fail("bind port " + std::to_string(port));
    }

    if (::listen(listen_fd_, SOMAXCONN) < 0) {
        fail("listen");
    }

    // Acceptor принимает соединения пачкой до EAGAIN,
    // поэтому accept() не должен блокироваться.
    try {
        set_nonblocking(listen_fd_, true);
        set_cloexec(listen_fd_);
    } catch (...) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw;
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

    // Порядок объявления важен: pool уничтожается первым,
    // поэтому Worker не обратятся к уже разрушенному returns.
    ReturnChannel returns;

    ThreadPool pool(threads_);

    // Соединения, которые ждут следующего запроса.
    // Ими владеет только поток Acceptor.
    std::unordered_map<int, ConnectionPtr> idle;

    std::vector<pollfd> fds;

    auto dispatch = [&](ConnectionPtr connection) {
        // Если пул уже остановлен, задача не будет принята,
        // лямбда уничтожится и закроет соединение.
        pool.enqueue(
            [this, connection, &returns, &stop]() {
                if (serve_ready(*connection, stop)) {
                    returns.push(connection);
                }
            }
        );
    };

    auto accept_new = [&]() {
        for (int i = 0; i < kMaxAcceptsPerWakeup; ++i) {

            const int client = ::accept(
                listen_fd_,
                nullptr,
                nullptr
            );

            if (client < 0) {
                if (errno == EINTR || errno == ECONNABORTED) {
                    continue;
                }

                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    // Например, EMFILE: закончились дескрипторы.
                    // Сервер не падает, а пробует снова позже.
                    std::cerr
                        << "accept failed: "
                        << std::strerror(errno)
                        << '\n';
                }

                return;
            }

            auto connection = std::make_shared<Connection>(client);

            try {
                configure_client_socket(client);
            } catch (const std::exception& e) {
                std::cerr << e.what() << '\n';
                continue;  // connection закроет fd
            }

            // Новое соединение ждёт первого запроса так же,
            // как и простаивающее keep-alive соединение.
            idle.emplace(client, std::move(connection));
        }
    };

    auto close_expired = [&]() {
        const auto now = Clock::now();

        for (auto it = idle.begin(); it != idle.end();) {
            if (now - it->second->last_activity > kIdleTimeout) {
                it = idle.erase(it);
            } else {
                ++it;
            }
        }
    };

    auto last_sweep = Clock::now();

    while (!stop.load()) {

        for (ConnectionPtr& connection : returns.take()) {
            const int fd = connection->fd;
            idle.emplace(fd, std::move(connection));
        }

        fds.clear();
        fds.push_back({listen_fd_, POLLIN, 0});
        fds.push_back({returns.read_fd(), POLLIN, 0});

        for (const auto& [fd, connection] : idle) {
            fds.push_back({fd, POLLIN, 0});
        }

        const int ready = ::poll(
            fds.data(),
            static_cast<nfds_t>(fds.size()),
            kPollIntervalMs
        );

        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }

            throw_errno("poll");
        }

        if (fds[0].revents & (POLLERR | POLLNVAL)) {
            throw std::runtime_error(
                "listening socket poll error"
            );
        }

        if (fds[1].revents & POLLIN) {
            returns.drain_wakeups();
        }

        // Данные, разрыв или ошибка — во всех случаях соединение
        // уходит Worker: он прочитает данные или увидит закрытие.
        for (std::size_t i = 2; i < fds.size(); ++i) {
            if (fds[i].revents == 0) {
                continue;
            }

            auto it = idle.find(fds[i].fd);

            if (it == idle.end()) {
                continue;
            }

            ConnectionPtr connection = std::move(it->second);
            idle.erase(it);

            if (fds[i].revents & POLLNVAL) {
                continue;
            }

            dispatch(std::move(connection));
        }

        if (fds[0].revents & POLLIN) {
            accept_new();
        }

        if (Clock::now() - last_sweep >= kSweepInterval) {
            close_expired();
            last_sweep = Clock::now();
        }
    }

    // Graceful shutdown:
    // 1. новые соединения больше не принимаются;
    // 2. простаивающие соединения закрываются (запросов в них нет);
    // 3. пул дорабатывает уже взятые и стоящие в очереди соединения
    //    и отвечает с Connection: close;
    // 4. Worker завершаются через join(), затем возвращённые
    //    соединения закрываются.
    idle.clear();

    pool.shutdown();

    returns.take();
}

// --------------------------------------------------
// WORKER: ОБРАБОТКА ГОТОВОГО СОЕДИНЕНИЯ
// --------------------------------------------------

bool Server::serve_ready(
    Connection& connection,
    const std::atomic<bool>& stop
) {
    const int fd = connection.fd;

    std::string& buffer = connection.buffer;

    // 1. Забираем всё, что уже пришло, не блокируясь.

    bool peer_closed = false;

    char chunk[kReadChunk];

    std::size_t read_now = 0;

    while (read_now < kMaxReadPerDispatch) {
        const ssize_t n = ::recv(
            fd,
            chunk,
            sizeof(chunk),
            MSG_DONTWAIT
        );

        if (n > 0) {
            buffer.append(
                chunk,
                static_cast<std::size_t>(n)
            );

            read_now += static_cast<std::size_t>(n);

            continue;
        }

        if (n == 0) {
            peer_closed = true;
            break;
        }

        if (errno == EINTR) {
            continue;
        }

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }

        return false;
    }

    // 2. Отвечаем на все полностью пришедшие запросы (pipelining).

    std::size_t offset = 0;

    bool keep_open = !peer_closed;

    while (offset < buffer.size()) {

        Request request;

        const ParseResult parsed = parse_request(
            std::string_view(buffer).substr(offset),
            request
        );

        if (parsed.status == ParseStatus::Incomplete) {
            break;
        }

        if (parsed.status == ParseStatus::Error) {
            Response response = json_response(
                parsed.error_status,
                R"({"error":"bad request"})"
            );

            response.keep_alive = false;

            send_all(fd, serialize(response));

            return false;
        }

        Response response =
            handle_request(request, storage_);

        // Во время остановки отвечаем на уже пришедшие запросы,
        // но просим клиента закрыть соединение.
        response.keep_alive =
            response.keep_alive &&
            request.keep_alive &&
            !stop.load();

        if (!send_all(fd, serialize(response))) {
            return false;
        }

        offset += parsed.consumed;

        if (!response.keep_alive) {
            return false;
        }
    }

    buffer.erase(0, offset);

    connection.last_activity = Clock::now();

    return keep_open;
}

} // namespace http
