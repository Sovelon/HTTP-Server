-- Общие функции для сценариев wrk (bench/*.lua).
-- Подключается из сценария: dofile("bench/common.lua")

-- Сколько объектов заранее создаёт bench/run.sh (id 1..ITEMS).
ITEMS = tonumber(os.getenv("BENCH_ITEMS") or "1000")

local counter = 0

-- Случайный id среди заранее созданных объектов.
function random_id()
    return math.random(1, ITEMS)
end

function next_counter()
    counter = counter + 1
    return counter
end

function json_request(method, path, body)
    local headers = { ["Content-Type"] = "application/json" }
    return wrk.format(method, path, headers, body)
end

-- Каждый поток wrk получает свой номер: от него зависят зерно
-- случайных чисел и доля заранее созданных объектов.
local thread_index = 0
function setup(thread)
    thread:set("tid", thread_index)
    thread_index = thread_index + 1
end

-- Живые объекты этого потока (для сценариев с удалением).
-- Заранее созданные id делятся между потоками wrk по остатку от деления,
-- поэтому поток удаляет только свои объекты и почти не получает 404.
-- Объекты, созданные потоком через POST, добавляются в его список.
pool = {}

function init(args)
    math.randomseed((tid or 0) * 7919 + 1)
    local threads = tonumber(os.getenv("BENCH_WRK_THREADS") or "1")
    for id = 1, ITEMS do
        if id % threads == (tid or 0) % threads then
            pool[#pool + 1] = id
        end
    end
end

-- Случайный живой id из списка потока (nil, если список пуст).
function pool_pick()
    if #pool == 0 then
        return nil
    end
    return pool[math.random(#pool)]
end

-- Убрать случайный id из списка (для DELETE): обмен с последним.
function pool_take()
    if #pool == 0 then
        return nil
    end
    local i = math.random(#pool)
    local id = pool[i]
    pool[i] = pool[#pool]
    pool[#pool] = nil
    return id
end

-- Ответ 201 на POST /items: запоминаем id нового объекта.
function remember_created(status, body)
    if status == 201 then
        local id = tonumber(string.match(body, '"id":(%d+)'))
        if id then
            pool[#pool + 1] = id
        end
    end
end

-- Итог прогона одной строкой: её разбирает bench/run.sh.
function done(summary, latency, requests)
    local seconds = summary.duration / 1e6
    local errors = summary.errors
    io.write(string.format(
        "RESULT rps=%.0f p50_ms=%.2f p99_ms=%.2f p999_ms=%.2f "
        .. "requests=%d non2xx=%d connect=%d read=%d write=%d timeout=%d\n",
        summary.requests / seconds,
        latency:percentile(50) / 1000,
        latency:percentile(99) / 1000,
        latency:percentile(99.9) / 1000,
        summary.requests,
        errors.status, errors.connect, errors.read, errors.write, errors.timeout))
end
