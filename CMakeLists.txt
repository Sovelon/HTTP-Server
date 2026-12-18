cmake_minimum_required(VERSION 3.20)

project(HTTP-Server CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Тесты по умолчанию выключены, чтобы стандартная сборка не требовала сети:
#   cmake -B build -DBUILD_TESTS=ON
option(BUILD_TESTS "Build unit tests (downloads GoogleTest)" OFF)

find_package(Threads REQUIRED)

# JSON библиотека.
find_package(nlohmann_json 3.11 QUIET)

if(NOT nlohmann_json_FOUND)
    include(FetchContent)

    FetchContent_Declare(
        nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )

    FetchContent_MakeAvailable(nlohmann_json)
endif()

# Логика сервера собирается в библиотеку, её используют и сервер, и тесты.
add_library(http_core STATIC
    src/config.cpp
    src/handler.cpp
    src/http_parser.cpp
    src/poller.cpp
    src/response.cpp
    src/server.cpp
    src/storage.cpp
    src/thread_pool.cpp
)
target_include_directories(http_core PUBLIC src)

target_link_libraries(http_core 
    PUBLIC 
        Threads::Threads
        nlohmann_json::nlohmann_json
)

target_compile_options(http_core PRIVATE -Wall -Wextra -Wpedantic)

# На Linux Acceptor использует epoll. Эта опция включает poll и на Linux,
# чтобы сравнить два способа ожидания событий (см. PERF.md):
#   cmake -B build-poll -DCMAKE_BUILD_TYPE=Release -DHTTP_FORCE_POLL=ON
option(HTTP_FORCE_POLL "Use poll() instead of epoll() on Linux" OFF)
if(HTTP_FORCE_POLL)
    target_compile_definitions(http_core PUBLIC HTTP_FORCE_POLL)
endif()

# Хранилище по умолчанию на одном std::mutex. Эта опция включает
# std::shared_mutex, чтобы сравнить две стратегии блокировки (см. PERF.md).
option(HTTP_STORAGE_SHARED_MUTEX "Use std::shared_mutex instead of std::mutex in Storage" OFF)
if(HTTP_STORAGE_SHARED_MUTEX)
    target_compile_definitions(http_core PUBLIC HTTP_STORAGE_SHARED_MUTEX)
endif()

# Итоговый бинарник: ./build/server (требование задания).
add_executable(server
    src/main.cpp
)
target_link_libraries(server PRIVATE http_core Threads::Threads)
target_compile_options(server PRIVATE -Wall -Wextra -Wpedantic)

# Клиент интеграционного теста на гонку: ./build/race_client,
# запускается через scripts/race_test.sh.
add_executable(race_client
    tools/race_client.cpp
)
target_link_libraries(race_client PRIVATE Threads::Threads)
target_compile_options(race_client PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    enable_testing()
    add_executable(unit_tests
        tests/test_config.cpp
        tests/test_http_parser.cpp
        tests/test_server.cpp
        tests/test_storage.cpp
        tests/test_handler.cpp
        tests/test_thread_pool.cpp
    )
    target_link_libraries(unit_tests PRIVATE http_core GTest::gtest_main)
    include(GoogleTest)
    gtest_discover_tests(unit_tests)
endif()
