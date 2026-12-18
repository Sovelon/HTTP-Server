-- Сценарий D. Hot key: 100% POST /items/1/increment.
-- Контеншн на одном объекте. bench/run.sh сравнивает прирост value
-- с числом успешных ответов.
dofile("bench/common.lua")

local req = json_request("POST", "/items/1/increment", '{"delta":1}')

function request()
    return req
end
