#!/usr/bin/env bash
# Нагрузочные замеры по сценариям A–E из задания (раздел 8).
# Только Linux: память сервера читается из /proc.
#
#   bench/run.sh                         # все сценарии, 100/1000/10000 соединений
#   SCENARIOS="a d" CONNS="100 1000" DURATION=10s bench/run.sh
#
# Переменные:
#   BUILD_DIR    каталог сборки с ./server          (build)
#   THREADS      --threads сервера, можно список    (число ядер)
#   CONNS        число соединений wrk, список       (100 1000 10000)
#   SCENARIOS    a b c d e                          (все)
#   DURATION     длительность одного прогона wrk    (60s, как в задании)
#   WRK_THREADS  потоков у wrk                      (число ядер)
#   BENCH_ITEMS  сколько объектов создать заранее   (1000)
#
# Каждый прогон начинается со свежего сервера, поэтому результаты
# сценариев не влияют друг на друга. Печатает строки таблицы Markdown.
set -euo pipefail

BUILD_DIR=${BUILD_DIR:-build}
NPROC=$(getconf _NPROCESSORS_ONLN)
THREADS=${THREADS:-$NPROC}
CONNS=${CONNS:-100 1000 10000}
SCENARIOS=${SCENARIOS:-a b c d e}
DURATION=${DURATION:-60s}
WRK_THREADS=${WRK_THREADS:-$NPROC}
export BENCH_ITEMS=${BENCH_ITEMS:-1000}
export BENCH_WRK_THREADS=$WRK_THREADS
PORT=${PORT:-18080}
URL="http://127.0.0.1:$PORT"

declare -A SCRIPT=(
    [a]=bench/a_health.lua
    [b]=bench/b_read_heavy.lua
    [c]=bench/c_write_heavy.lua
    [d]=bench/d_hot_key.lua
    [e]=bench/e_mixed.lua
)
declare -A TITLE=(
    [a]="A. Health"
    [b]="B. Read-heavy"
    [c]="C. Write-heavy"
    [d]="D. Hot key"
    [e]="E. Mixed"
)

ulimit -n "$(ulimit -Hn)" 2>/dev/null || true

start_server() {
    "$BUILD_DIR/server" --port "$PORT" --threads "$1" >/dev/null &
    SERVER_PID=$!
    for _ in $(seq 1 100); do
        (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null && return 0
        sleep 0.05
    done
    echo "server did not start" >&2
    exit 1
}

stop_server() {
    kill -INT "$SERVER_PID"
    wait "$SERVER_PID" || { echo "server exit status $?" >&2; exit 1; }
}

# Создаёт объекты id 1..BENCH_ITEMS одним keep-alive соединением curl.
prepare_items() {
    local urls=()
    for _ in $(seq 1 "$BENCH_ITEMS"); do urls+=("$URL/items"); done
    curl -s -X POST -H "Content-Type: application/json" \
        -d '{"name":"bench","value":0}' "${urls[@]}" >/dev/null
}

item_value() {
    curl -s "$URL/items/$1" | sed -n 's/.*"value":\(-\{0,1\}[0-9]*\).*/\1/p'
}

field() { sed -n "s/.* $1=\([^ ]*\).*/\1/p" <<<"$2"; }

echo "| Сценарий | Потоки | Соединения | RPS | p50, мс | p99, мс | p99.9, мс | Не 2xx | Ошибки сокетов | Память, МБ |"
echo "|---|---|---|---|---|---|---|---|---|---|"

for s in $SCENARIOS; do
    for t in $THREADS; do
        for c in $CONNS; do
            start_server "$t"
            prepare_items
            before=$( [[ $s == d ]] && item_value 1 || echo 0 )

            out=$(wrk -t"$WRK_THREADS" -c"$c" -d"$DURATION" --timeout 5s \
                  -s "${SCRIPT[$s]}" "$URL" 2>&1)
            line=$(grep '^RESULT' <<<"$out" || true)
            if [[ -z $line ]]; then
                echo "wrk failed: $out" >&2
                exit 1
            fi

            # Пиковое потребление памяти сервером за прогон.
            rss_kb=$(awk '/VmHWM/{print $2}' "/proc/$SERVER_PID/status")

            note=""
            if [[ $s == d ]]; then
                # Каждый успешный ответ — ровно один инкремент. Запросы,
                # которые были в полёте при остановке wrk, тоже могли
                # выполниться, поэтому прирост не меньше числа ответов.
                after=$(item_value 1)
                ok=$(( $(field requests "$line") - $(field non2xx "$line") ))
                delta=$(( after - before ))
                if (( delta >= ok && delta <= ok + c )); then
                    note=" (value +$delta, ответов 200: $ok — OK)"
                else
                    note=" (value +$delta, ответов 200: $ok — ОШИБКА)"
                fi
            fi

            sock=$(( $(field connect "$line") + $(field read "$line") + $(field write "$line") ))
            printf '| %s%s | %s | %s | %s | %s | %s | %s | %s | %s (timeout %s) | %s |\n' \
                "${TITLE[$s]}" "$note" "$t" "$c" \
                "$(field rps "$line")" "$(field p50_ms "$line")" \
                "$(field p99_ms "$line")" "$(field p999_ms "$line")" \
                "$(field non2xx "$line")" "$sock" "$(field timeout "$line")" \
                "$(( rss_kb / 1024 ))"

            stop_server
        done
    done
done
