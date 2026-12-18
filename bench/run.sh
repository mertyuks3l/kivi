#!/usr/bin/env bash
# Benchmark kivi with redis-benchmark, and redis-server too if it is installed.
#
#   ./bench/run.sh ./build/kivi [requests] [clients]
#
# Both servers run with persistence off, single-threaded, on localhost.
set -euo pipefail

KIVI=${1:-./build/kivi}
REQUESTS=${2:-200000}
CLIENTS=${3:-50}
TESTS=set,get,incr,lpush,rpush,lpop,rpop,mset
KIVI_PORT=17379
REDIS_PORT=17380

command -v redis-benchmark >/dev/null || { echo "redis-benchmark not found (apt install redis-tools)"; exit 1; }

pids=()
cleanup() { for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done; }
trap cleanup EXIT

"$KIVI" --port "$KIVI_PORT" --loglevel warning & pids+=($!)
if command -v redis-server >/dev/null; then
    redis-server --port "$REDIS_PORT" --save "" --appendonly no --loglevel warning >/dev/null & pids+=($!)
fi
sleep 0.5

run() { # name port pipeline
    redis-benchmark -p "$2" -n "$REQUESTS" -c "$CLIENTS" -P "$3" -t "$TESTS" --csv 2>/dev/null |
        tail -n +2 | tr -d '"' | awk -F, -v name="$1" -v p="$3" '{printf "%s,%s,%s,%s\n", name, p, $1, $2}'
}

results=$( {
    run kivi "$KIVI_PORT" 1
    run kivi "$KIVI_PORT" 16
    if command -v redis-server >/dev/null; then
        run redis "$REDIS_PORT" 1
        run redis "$REDIS_PORT" 16
    fi
} )

echo "requests=$REQUESTS clients=$CLIENTS cpu=\"$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs)\""
echo
echo "| command | pipeline | kivi req/s | redis req/s | kivi / redis |"
echo "|---|---|---|---|---|"
echo "$results" | awk -F, '
    { key = $3 "," $2; v[$1 "," key] = $4; if (!(key in seen)) { seen[key] = 1; order[n++] = key } }
    END {
        for (i = 0; i < n; i++) {
            split(order[i], k, ",")
            kv = v["kivi," order[i]]; rv = v["redis," order[i]]
            ratio = (rv > 0) ? sprintf("%.2f", kv / rv) : "-"
            printf "| %s | %s | %.0f | %s | %s |\n", k[1], k[2], kv, (rv > 0 ? sprintf("%.0f", rv) : "-"), ratio
        }
    }'
