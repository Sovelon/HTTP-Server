#include "thread_pool.hpp"

#include <stdexcept>
#include <utility>

namespace http {

ThreadPool::ThreadPool(std::size_t thread_count) {
    if (thread_count == 0) {
        throw std::invalid_argument(
            "ThreadPool requires at least one worker"
        );
    }

    workers_.reserve(thread_count);

    try {
        for (std::size_t i = 0; i < thread_count; ++i) {
            workers_.emplace_back(
                [this]() {
                    worker_loop();
                }
            );
        }
    } catch (...) {
        shutdown();
        throw;
    }
}

ThreadPool::~ThreadPool() {
    shutdown();
}

bool ThreadPool::enqueue(std::function<void()> task) {
    if (!task) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (stopping_) {
            return false;
        }

        tasks_.push(std::move(task));
    }

    condition_.notify_one();

    return true;
}

void ThreadPool::worker_loop() {
    while (true) {
        std::function<void()> task;

        {
            std::unique_lock<std::mutex> lock(mutex_);

            condition_.wait(
                lock,
                [this]() {
                    return stopping_ || !tasks_.empty();
                }
            );

            if (stopping_ && tasks_.empty()) {
                return;
            }

            task = std::move(tasks_.front());
            tasks_.pop();
        }

        // Задача выполняется вне mutex:
        // другие Worker могут одновременно брать задачи.
        try {
            task();
        } catch (...) {
            // Исключение одной задачи не должно
            // завершать рабочий поток.
        }
    }
}

void ThreadPool::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (stopping_) {
            // Если shutdown уже был вызван, повторный
            // вызов не должен менять состояние пула.
        } else {
            stopping_ = true;
        }
    }

    condition_.notify_all();

    for (std::thread& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

} // namespace http