#!/usr/bin/env bash
# Интеграционный тест на гонку (п. 3 задания):
# N клиентов параллельно делают по K запросов POST /items/{id}/increment
# с delta=1, итоговое value должно быть ровно N * K.
#
# Скрипт запускает собранный сервер, гоняет tools/race_client
# и останавливает сервер по SIGINT, проверяя, что он завершился сам.
#
#   cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
#   scripts/race_test.sh                    # 1000 клиентов x 100 запросов
#   scripts/race_test.sh build 200 50       # каталог сборки, клиенты, запросы
#
# Переменная THREADS задаёт --threads сервера (по умолчанию — число ядер),
# CLIENT — путь к race_client (по умолчанию из того же каталога сборки).
set -euo pipefail

BUILD_DIR=${1:-build}
CLIENTS=${2:-1000}
REQUESTS=${3:-100}
THREADS=${THREADS:-$(getconf _NPROCESSORS_ONLN)}
PORT=${PORT:-$((20000 + RANDOM % 20000))}

SERVER="$BUILD_DIR/server"
# Клиент можно взять из другой сборки: под ASan 1000 потоков клиента
# требуют много памяти, а проверять санитайзером нужно сервер.
CLIENT=${CLIENT:-$BUILD_DIR/race_client}

for bin in "$SERVER" "$CLIENT"; do
    if [[ ! -x "$bin" ]]; then
        echo "not found: $bin (build the project first)" >&2
        exit 1
    fi
done

# 1000 соединений не помещаются в стандартный лимит 1024 дескриптора.
ulimit -n "$(ulimit -Hn)" 2>/dev/null || ulimit -n 8192 2>/dev/null || true

"$SERVER" --port "$PORT" --threads "$THREADS" &
SERVER_PID=$!
trap 'kill -9 "$SERVER_PID" 2>/dev/null || true' EXIT

# Ждём, пока сервер начнёт принимать соединения.
for _ in $(seq 1 100); do
    if (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null; then
        break
    fi
    sleep 0.05
done

STATUS=0
"$CLIENT" --port "$PORT" --clients "$CLIENTS" --requests "$REQUESTS" || STATUS=$?

# Graceful shutdown: сервер должен сам завершиться с кодом 0.
kill -INT "$SERVER_PID"
SERVER_STATUS=0
for _ in $(seq 1 100); do
    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        break
    fi
    sleep 0.05
done
if kill -0 "$SERVER_PID" 2>/dev/null; then
    echo "FAIL: server did not stop within 5 s after SIGINT" >&2
    SERVER_STATUS=1
else
    wait "$SERVER_PID" || SERVER_STATUS=$?
fi
trap - EXIT

if [[ $SERVER_STATUS -ne 0 ]]; then
    echo "FAIL: server exit status $SERVER_STATUS" >&2
    exit 1
fi

exit "$STATUS"
