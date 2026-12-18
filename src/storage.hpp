#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

namespace http {

// Объект, хранящийся в сервере.
struct Item {
    std::uint64_t id = 0;
    std::string name;
    std::int64_t value = 0;
    std::uint64_t version = 1;
};

// Результат операции над хранилищем.
enum class StorageStatus {
    Ok,
    NotFound,
    VersionConflict,
    ValueOverflow
};

// Результат операции, возвращающей Item.
struct StorageResult {
    StorageStatus status = StorageStatus::Ok;
    std::optional<Item> item;
};

// Стратегия блокировки хранилища.
// По умолчанию один std::mutex на всё хранилище: критические секции
// короткие (поиск в std::map и копирование Item), и на замерах обычный
// mutex быстрее std::shared_mutex и при чтении, и при смешанной нагрузке
// (см. PERF.md). Сборка с -DHTTP_STORAGE_SHARED_MUTEX=ON включает
// std::shared_mutex (параллельные чтения) для сравнения.
#ifdef HTTP_STORAGE_SHARED_MUTEX
using StorageMutex = std::shared_mutex;
using StorageReadLock = std::shared_lock<std::shared_mutex>;
#else
using StorageMutex = std::mutex;
using StorageReadLock = std::unique_lock<std::mutex>;
#endif
using StorageWriteLock = std::unique_lock<StorageMutex>;

// Хранилище объектов Item.
class Storage {
public:
    Storage() = default;

    // Запрещаем копирование хранилища.
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    // Создание объекта. ID выдаётся сервером.
    Item create(const std::string& name, std::int64_t value);

    // Получение объекта по ID.
    std::optional<Item> get(std::uint64_t id) const;

    // Получение списка объектов с пагинацией.
    std::vector<Item> get_all(
        std::size_t offset,
        std::size_t limit
    ) const;

    // Полная замена объекта.
    StorageResult update(
        std::uint64_t id,
        const std::string& name,
        std::int64_t value,
        std::optional<std::uint64_t> expected_version = std::nullopt
    );

    // Частичное изменение объекта.
    StorageResult patch(
        std::uint64_t id,
        std::optional<std::string> name,
        std::optional<std::int64_t> value,
        std::optional<std::uint64_t> expected_version = std::nullopt
    );

    // Удаление объекта.
    StorageStatus remove(std::uint64_t id);

    // Атомарное увеличение value.
    StorageResult increment(
        std::uint64_t id,
        std::int64_t delta
    );

private:
    // Все объекты хранятся по ID в порядке возрастания.
    // std::map, а не unordered_map: GET /items отдаёт страницу по порядку id,
    // и с упорядоченным контейнером не нужно копировать и сортировать
    // всё хранилище на каждый запрос списка (см. PERF.md).
    std::map<std::uint64_t, Item> items_;

    // Следующий свободный ID.
    std::uint64_t next_id_ = 1;

    // Защищает items_ и next_id_. Все методы держат его только на время
    // работы с контейнером и возвращают копии Item.
    mutable StorageMutex mutex_;
};

} // namespace http