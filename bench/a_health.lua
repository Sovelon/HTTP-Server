-- Сценарий A. Health: 100% GET /health.
-- Чистая пропускная способность сетевого слоя.
dofile("bench/common.lua")

local req = wrk.format("GET", "/health")

function request()
    return req
end
