#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace http {

class ThreadPool {
public:
    explicit ThreadPool(std::size_t thread_count);

    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    bool enqueue(std::function<void()> task);

    void shutdown();

    std::size_t size() const noexcept {
        return workers_.size();
    }

private:
    void worker_loop();

    std::vector<std::thread> workers_;

    std::queue<std::function<void()>> tasks_;

    mutable std::mutex mutex_;
    std::condition_variable condition_;

    bool stopping_ = false;
};

} // namespace http