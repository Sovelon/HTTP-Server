-- Сценарий B. Read-heavy: 90% GET /items/{id}, 10% PATCH /items/{id}.
-- Работа под конкурентным чтением.
dofile("bench/common.lua")

function request()
    local id = random_id()
    if math.random(100) <= 90 then
        return wrk.format("GET", "/items/" .. id)
    end
    return json_request("PATCH", "/items/" .. id,
        string.format('{"value":%d}', next_counter()))
end
