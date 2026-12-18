// Интеграционный тест на гонку (п. 3 задания).
//
// 1. Создаёт объект через POST /items со value = 0.
// 2. Запускает N клиентов параллельно. Каждый открывает своё keep-alive
//    соединение и делает K запросов POST /items/{id}/increment с delta = 1.
// 3. Проверяет через GET /items/{id}, что value == N * K
//    и version == 1 + N * K (каждый инкремент увеличивает версию).
//
// Запуск: race_client [--host 127.0.0.1] [--port 8080]
//                     [--clients 1000] [--requests 100]
// Код возврата: 0 — итог верный, 1 — ошибка или неверный итог.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

struct Options {
    std::string host = "127.0.0.1";
    int port = 8080;
    int clients = 1000;
    int requests = 100;
};

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

// Одно keep-alive соединение с сервером.
class Connection {
public:
    bool open(const Options& options) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            return false;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<std::uint16_t>(options.port));
        if (::inet_pton(AF_INET, options.host.c_str(), &addr.sin_addr) != 1) {
            return false;
        }

        // 1000 клиентов подключаются одновременно: при переполнении
        // очереди listen() connect может не пройти с первого раза.
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
                break;
            }
            if (attempt == 49) {
                return false;
            }
            ::close(fd_);
            fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        int one = 1;
        ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        // Ответ дольше 30 с считаем зависанием сервера.
        timeval tv{};
        tv.tv_sec = 30;
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        return true;
    }

    ~Connection() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    // Отправляет запрос и читает один ответ. Возвращает код и тело.
    std::optional<std::pair<int, std::string>> request(
        std::string_view method,
        std::string_view path,
        std::string_view body
    ) {
        std::string data;
        data.reserve(128 + body.size());
        data.append(method).append(" ").append(path).append(" HTTP/1.1\r\n");
        data.append("Host: localhost\r\n");
        if (!body.empty()) {
            data.append("Content-Type: application/json\r\n");
        }
        data.append("Content-Length: ").append(std::to_string(body.size()));
        data.append("\r\n\r\n").append(body);

        std::string_view rest = data;
        while (!rest.empty()) {
            const ssize_t n = ::send(fd_, rest.data(), rest.size(), kSendFlags);
            if (n <= 0) {
                return std::nullopt;
            }
            rest.remove_prefix(static_cast<std::size_t>(n));
        }

        return read_response();
    }

private:
    std::optional<std::pair<int, std::string>> read_response() {
        std::size_t head_end;
        while ((head_end = buffer_.find("\r\n\r\n")) == std::string::npos) {
            if (!fill()) {
                return std::nullopt;
            }
        }
        head_end += 4;

        // "HTTP/1.1 200 OK"
        if (buffer_.size() < 12) {
            return std::nullopt;
        }
        const int status = std::atoi(buffer_.c_str() + 9);

        std::size_t body_len = 0;
        constexpr std::string_view key = "Content-Length: ";
        const std::size_t pos = buffer_.find(key);
        if (pos != std::string::npos && pos < head_end) {
            body_len = std::strtoul(buffer_.c_str() + pos + key.size(), nullptr, 10);
        }

        while (buffer_.size() < head_end + body_len) {
            if (!fill()) {
                return std::nullopt;
            }
        }

        std::string body = buffer_.substr(head_end, body_len);
        buffer_.erase(0, head_end + body_len);
        return std::make_pair(status, std::move(body));
    }

    bool fill() {
        char chunk[4096];
        const ssize_t n = ::recv(fd_, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            return false;
        }
        buffer_.append(chunk, static_cast<std::size_t>(n));
        return true;
    }

    int fd_ = -1;
    std::string buffer_;
};

// Достаёт целое поле из плоского JSON вида {"id":1,"value":5,...}.
std::optional<long long> json_int(const std::string& json, std::string_view field) {
    const std::string key = "\"" + std::string(field) + "\":";
    const std::size_t pos = json.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    return std::strtoll(json.c_str() + pos + key.size(), nullptr, 10);
}

bool parse_options(int argc, char** argv, Options& options) {
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string_view name = argv[i];
        const char* value = argv[i + 1];
        if (name == "--host") {
            options.host = value;
        } else if (name == "--port") {
            options.port = std::atoi(value);
        } else if (name == "--clients") {
            options.clients = std::atoi(value);
        } else if (name == "--requests") {
            options.requests = std::atoi(value);
        } else {
            return false;
        }
    }
    return argc % 2 == 1 && options.clients > 0 && options.requests > 0;
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse_options(argc, argv, options)) {
        std::fprintf(stderr,
            "usage: %s [--host H] [--port P] [--clients N] [--requests K]\n", argv[0]);
        return 1;
    }

    // 1. Создаём объект.
    Connection setup;
    if (!setup.open(options)) {
        std::fprintf(stderr, "FAIL: cannot connect to %s:%d\n",
                     options.host.c_str(), options.port);
        return 1;
    }

    const auto created = setup.request("POST", "/items", R"({"name":"race","value":0})");
    if (!created || created->first != 201) {
        std::fprintf(stderr, "FAIL: POST /items -> %d\n", created ? created->first : -1);
        return 1;
    }

    const auto id = json_int(created->second, "id");
    if (!id) {
        std::fprintf(stderr, "FAIL: no id in %s\n", created->second.c_str());
        return 1;
    }

    const std::string path = "/items/" + std::to_string(*id) + "/increment";

    // 2. N клиентов параллельно, у каждого своё соединение.
    std::atomic<long long> ok{0};
    std::atomic<long long> failed{0};

    // Клиенты стартуют одновременно, чтобы нагрузка была параллельной.
    std::atomic<bool> go{false};

    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(options.clients));

    for (int c = 0; c < options.clients; ++c) {
        threads.emplace_back([&] {
            Connection connection;
            if (!connection.open(options)) {
                failed.fetch_add(options.requests);
                return;
            }

            while (!go.load()) {
                std::this_thread::yield();
            }

            for (int r = 0; r < options.requests; ++r) {
                const auto response = connection.request("POST", path, R"({"delta":1})");
                if (!response) {
                    failed.fetch_add(options.requests - r);
                    return;
                }
                if (response->first == 200) {
                    ok.fetch_add(1);
                } else {
                    failed.fetch_add(1);
                }
            }
        });
    }

    const auto start = std::chrono::steady_clock::now();
    go.store(true);

    for (auto& thread : threads) {
        thread.join();
    }

    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();

    // 3. Проверяем итог.
    const long long expected = 1LL * options.clients * options.requests;

    Connection check;
    if (!check.open(options)) {
        std::fprintf(stderr, "FAIL: cannot connect for final check\n");
        return 1;
    }

    const auto final_item = check.request("GET", "/items/" + std::to_string(*id), "");
    if (!final_item || final_item->first != 200) {
        std::fprintf(stderr, "FAIL: GET /items/%lld -> %d\n",
                     *id, final_item ? final_item->first : -1);
        return 1;
    }

    const auto value = json_int(final_item->second, "value");
    const auto version = json_int(final_item->second, "version");

    std::printf("clients=%d requests=%d ok=%lld failed=%lld time=%.2fs (%.0f req/s)\n",
                options.clients, options.requests, ok.load(), failed.load(),
                seconds, static_cast<double>(ok.load()) / seconds);
    std::printf("value=%lld (expected %lld), version=%lld (expected %lld)\n",
                value.value_or(-1), expected, version.value_or(-1), expected + 1);

    if (failed.load() != 0 || value != expected || version != expected + 1) {
        std::printf("FAIL\n");
        return 1;
    }

    std::printf("OK\n");
    return 0;
}
