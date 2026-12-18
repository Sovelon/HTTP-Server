-- Сценарий C. Write-heavy: 50% POST, 30% PUT/PATCH, 20% DELETE.
-- Конкуренция писателей.
--
-- PUT, PATCH и DELETE адресуются к живым объектам потока wrk:
-- заранее созданным и созданным им же через POST (см. common.lua).
dofile("bench/common.lua")

local function create()
    return json_request("POST", "/items",
        string.format('{"name":"w%d","value":%d}', next_counter(), math.random(100)))
end

function request()
    local roll = math.random(100)

    if roll <= 50 then
        return create()
    elseif roll <= 80 then
        local id = pool_pick()
        if not id then
            return create()
        end
        if roll <= 65 then
            return json_request("PUT", "/items/" .. id,
                string.format('{"name":"p%d","value":%d}', next_counter(), roll))
        end
        return json_request("PATCH", "/items/" .. id,
            string.format('{"value":%d}', roll))
    end

    local id = pool_take()
    if not id then
        return create()
    end
    return wrk.format("DELETE", "/items/" .. id)
end

function response(status, headers, body)
    remember_created(status, body)
end
