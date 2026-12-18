-- Сценарий E. Mixed: все 8 ручек.
-- Пропорции (чтение преобладает, как в типичном API):
--   GET /items/{id}      35%     POST /items             10%
--   GET /items?...       10%     PUT /items/{id}          5%
--   GET /health          10%     PATCH /items/{id}       10%
--   POST .../increment   15%     DELETE /items/{id}       5%
--
-- Запросы к /items/{id} адресуются к живым объектам потока wrk
-- (см. common.lua), поэтому 404 почти не бывает.
dofile("bench/common.lua")

local function create()
    return json_request("POST", "/items",
        string.format('{"name":"m%d","value":0}', next_counter()))
end

function request()
    local roll = math.random(100)

    if roll <= 45 and roll > 35 then
        return wrk.format("GET", "/items?offset=" .. math.random(0, ITEMS - 10) .. "&limit=10")
    elseif roll > 45 and roll <= 55 then
        return wrk.format("GET", "/health")
    elseif roll > 70 and roll <= 80 then
        return create()
    end

    if roll > 95 then
        local id = pool_take()
        if not id then
            return create()
        end
        return wrk.format("DELETE", "/items/" .. id)
    end

    local id = pool_pick()
    if not id then
        return create()
    end

    if roll <= 35 then
        return wrk.format("GET", "/items/" .. id)
    elseif roll <= 70 then
        return json_request("POST", "/items/" .. id .. "/increment", '{"delta":1}')
    elseif roll <= 85 then
        return json_request("PUT", "/items/" .. id,
            string.format('{"name":"m%d","value":%d}', next_counter(), roll))
    end
    return json_request("PATCH", "/items/" .. id,
        string.format('{"value":%d}', roll))
end

function response(status, headers, body)
    remember_created(status, body)
end
