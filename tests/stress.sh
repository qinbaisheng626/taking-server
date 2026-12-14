#!/usr/bin/env bash
# stress.sh —— 一眼能看懂的 HTTP 压测脚本
#
# 它做什么：
#   让客户端不停给服务端发 HTTP 请求，量出每秒能处理多少（QPS）和延迟。
#
# 怎么用（三种）：
#   ./tests/stress.sh                          # 压本机
#   ./tests/stress.sh 192.168.1.100            # 压另一台机器（填它的 IP）
#   ./tests/stress.sh 192.168.1.100 500 20     # 500 个连接，压 20 秒
#
# 要改参数：只改下面【可改】区里的值。
#
# 前提：服务端机器上要先启动 ./bin/http_echo 8083
# 想看服务端哪个核忙：在服务端机器上跑 mpstat -P ALL 1

set -euo pipefail

# ========== 【可改】区 ==========
PORT=8083           # 服务端端口
THREADS=$(nproc)    # 客户端线程数 = 本机核数（原来写死 2，所以只有 2 核忙）
RATE=3000           # 每秒发多少请求：先填小一点，调大直到 QPS 不再涨就是到顶了
# ================================

# -v / --verbose 可放在任意位置，先摘出来再解析位置参数
VERBOSE=0
ARGS=()
for a in "$@"; do
    if [ "$a" = "-v" ] || [ "$a" = "--verbose" ]; then
        VERBOSE=1
    else
        ARGS+=("$a")
    fi
done
set -- "${ARGS[@]}"

HOST="${1:-127.0.0.1}"
CONN="${2:-100}"
DUR="${3:-10}"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WRK_DIR="$ROOT/tools/wrk2"
WRK="$WRK_DIR/wrk"

if [ ! -x "$WRK" ]; then
    echo "错误：找不到 wrk2，先在 tools/wrk2 目录执行 make -j2"
    exit 1
fi

echo "目标:       http://$HOST:$PORT/"
echo "客户端线程: $THREADS（本机核数）"
echo "连接数:     $CONN"
echo "发送速率:   每秒 $RATE 个请求"
echo "持续时间:   $DUR 秒"
echo "----------------------------------------"

# wrk2 自带的 Lua 字节码在新版 binutils 下会坏，
# 必须 cd 到 tools/wrk2 用源码方式加载（否则 PANIC）
cd "$WRK_DIR"
OUT=$(LUA_PATH="./src/?.lua;;" ./wrk \
    -t"$THREADS" -c"$CONN" -d"${DUR}s" -R"$RATE" --latency \
    "http://$HOST:$PORT/" 2>&1)

if [ "$VERBOSE" -eq 1 ]; then
    echo "$OUT"
    exit 0
fi

# 只提取 5 个关键指标，避免 wrk2 几十行百分位谱看不过来
REQ=$(echo "$OUT" | grep -oE '[0-9]+ requests in' | awk '{print $1}' | head -1 || true)
QPS=$(echo "$OUT" | grep 'Requests/sec:' | awk '{print $2}' | head -1 || true)
P50=$(echo "$OUT" | grep '50.000%' | awk '{print $2}' | head -1 || true)
P99=$(echo "$OUT" | grep '99.000%' | awk '{print $2}' | head -1 || true)
ERR=$(echo "$OUT" | grep -oE 'Socket errors:[^)]*' | head -1 || true)
[ -z "${REQ:-}" ] && REQ="0"
[ -z "${QPS:-}" ] && QPS="0"
[ -z "${P50:-}" ] && P50="-"
[ -z "${P99:-}" ] && P99="-"
[ -z "${ERR:-}" ] && ERR="无"

echo "========== 结果 =========="
printf "%-10s %s\n" "总请求:"   "$REQ"
printf "%-10s %s req/s\n" "QPS:"  "$QPS"
printf "%-10s %s\n" "延迟p50:"  "$P50"
printf "%-10s %s\n" "延迟p99:"  "$P99"
printf "%-10s %s\n" "错误:"     "$ERR"
echo "--------------------------"
echo "想看完整输出：./stress.sh -v"
echo "服务端各核忙不忙：在服务端机器上跑 mpstat -P ALL 1"
echo "测吞吐上限：调大上面【可改】区的 RATE，QPS 不再涨就是到顶；"
echo "            此时延迟变大是排队，正常。"
