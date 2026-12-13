#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "thread_pool.hpp"

using namespace http;
using namespace std::chrono_literals;

// --------------------------------------------------
// BASIC EXECUTION
// --------------------------------------------------

TEST(ThreadPool, ExecutesAllTasks) {

    ThreadPool pool(4);

    std::atomic<int> counter{0};

    constexpr int task_count = 100;

    for (int i = 0; i < task_count; ++i) {

        ASSERT_TRUE(
            pool.enqueue([&counter]() {
                counter.fetch_add(1);
            })
        );
    }

    pool.shutdown();

    EXPECT_EQ(counter.load(), task_count);
}

// --------------------------------------------------
// CONCURRENT EXECUTION
// --------------------------------------------------

TEST(ThreadPool, ExecutesTasksConcurrently) {

    constexpr int worker_count = 4;

    ThreadPool pool(worker_count);

    std::mutex mutex;
    std::condition_variable condition;

    int active = 0;
    int max_active = 0;

    bool release = false;

    for (int i = 0; i < worker_count; ++i) {

        ASSERT_TRUE(pool.enqueue([&]() {

            std::unique_lock<std::mutex> lock(mutex);

            ++active;

            if (active > max_active) {
                max_active = active;
            }

            condition.notify_all();

            condition.wait(
                lock,
                [&]() {
                    return release;
                }
            );

            --active;
        }));
    }

    {
        std::unique_lock<std::mutex> lock(mutex);

        condition.wait_for(
            lock,
            3s,
            [&]() {
                return active == worker_count;
            }
        );

        EXPECT_EQ(active, worker_count);
        EXPECT_EQ(max_active, worker_count);

        release = true;
    }

    condition.notify_all();

    pool.shutdown();
}

// --------------------------------------------------
// EXCEPTION SAFETY
// --------------------------------------------------

TEST(ThreadPool, WorkerSurvivesTaskException) {

    ThreadPool pool(1);

    std::atomic<int> counter{0};

    ASSERT_TRUE(pool.enqueue([]() {
        throw std::runtime_error("test exception");
    }));

    ASSERT_TRUE(pool.enqueue([&counter]() {
        counter.fetch_add(1);
    }));

    pool.shutdown();

    EXPECT_EQ(counter.load(), 1);
}

// --------------------------------------------------
// SHUTDOWN
// --------------------------------------------------

TEST(ThreadPool, ShutdownExecutesQueuedTasks) {

    ThreadPool pool(2);

    std::atomic<int> counter{0};

    for (int i = 0; i < 50; ++i) {

        ASSERT_TRUE(pool.enqueue([&counter]() {
            counter.fetch_add(1);
        }));
    }

    pool.shutdown();

    EXPECT_EQ(counter.load(), 50);
}

TEST(ThreadPool, RejectsTasksAfterShutdown) {

    ThreadPool pool(2);

    pool.shutdown();

    EXPECT_FALSE(
        pool.enqueue([]() {})
    );
}

TEST(ThreadPool, ShutdownCanBeCalledTwice) {

    ThreadPool pool(2);

    pool.shutdown();
    pool.shutdown();

    EXPECT_FALSE(
        pool.enqueue([]() {})
    );
}

// --------------------------------------------------
// VALIDATION
// --------------------------------------------------

TEST(ThreadPool, RejectsZeroWorkers) {

    EXPECT_THROW(
        ThreadPool pool(0),
        std::invalid_argument
    );
}