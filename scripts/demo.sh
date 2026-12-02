#!/usr/bin/env bash
# Локальная демонстрация: один сервер, пять философов, два наблюдателя.
set -euo pipefail
project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$project_dir"
port=${1:-5050}
if [[ $# -gt 1 || ! $port =~ ^[0-9]+$ || ${#port} -gt 5 ]] || ((10#$port < 1 || 10#$port > 65535)); then
    echo "Использование: $0 [PORT: 1..65535]" >&2
    exit 1
fi
if [[ ! -x bin/philosophers_udp_server || ! -x bin/philosophers_udp_client || ! -x bin/philosophers_udp_observer ]]; then
    echo 'Сначала выполните: cmake -S . -B build && cmake --build build -j 4' >&2
    exit 1
fi
mkdir -p tests/logs
log_dir=$(mktemp -d "$project_dir/tests/logs/demo-XXXXXX")
cleanup() {
    local child
    while read -r child; do
        kill -TERM "$child" 2>/dev/null || true
    done < <(jobs -pr)
    wait 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
./bin/philosophers_udp_server 127.0.0.1 "$port" 5 3 100 200 100 200 10000 50 42 fifo 20000 > "$log_dir/server.txt" 2>&1 &
server_pid=$!
for ((i=0; i<100; i++)); do
    if grep -q 'ГОТОВО' "$log_dir/server.txt"; then break; fi
    if ! kill -0 "$server_pid" 2>/dev/null; then cat "$log_dir/server.txt"; exit 1; fi
    sleep .02
done
if ! grep -q 'ГОТОВО' "$log_dir/server.txt"; then echo 'Сервер не запустился.' >&2; exit 1; fi
clients=()
for ((i=1; i<=2; i++)); do
    ./bin/philosophers_udp_observer 127.0.0.1 "$port" > "$log_dir/observer-$i.txt" 2>&1 &
    clients+=("$!")
done
for ((i=1; i<=5; i++)); do
    ./bin/philosophers_udp_client 127.0.0.1 "$port" "$i" > "$log_dir/client-$i.txt" 2>&1 &
    clients+=("$!")
done
status=0
wait "$server_pid" || status=$?
for child in "${clients[@]}"; do wait "$child" || status=$?; done
cat "$log_dir/server.txt"
echo "Логи сервера, философов и наблюдателей: $log_dir"
exit "$status"
