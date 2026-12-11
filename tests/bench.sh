#!/usr/bin/env bash
# bench.sh —— 交互式压测：手动输入连接数，看服务器能扛多少 QPS
#
# 用 wrk2 压 HTTP 回显服务器 bin/http_echo（复用阶段四 reactor 框架）。
# wrk2 强制恒定速率 -R：这里用饱和速率，让服务器跑到自身上限，
# 实际完成请求数 / 时长 = 该连接数下的真实吞吐上限。
# 注意：饱和时延迟会因排队而变大，重点看 QPS；要测低延迟下的可用 QPS，
# 另用 docs/TESTING.md 第 4.2 节的恒定 -R 方法。
#
# 用法: ./tests/bench.sh                          （交互输入 IP 与连接数）
#       ./tests/bench.sh 20 50 100                （本机，命令行给连接数）
#       ./tests/bench.sh 10:100:10                （范围：从 10 到 100，步长 10）
#       ./tests/bench.sh 192.168.1.100 20 50 100  （跨设备：首个参数为服务端 IP）
#
# 跨设备时脚本不启动本地服务器（服务器在远端），只跑客户端 wrk2；
# 需保证远端已启动 bin/http_echo 且端口可达（防火墙放行）。

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST="127.0.0.1"
PORT=8083
DURATION=6
RATE=1000000          # 饱和速率：远超服务器能力，实际完成数即上限
WRK_DIR="$ROOT/tools/wrk2"
WRK="$WRK_DIR/wrk"

cd "$ROOT"

# 第一个参数若含 . 或主机名字符且不是纯数字/范围，视为服务端 IP
if [ $# -ge 1 ] && [[ "$1" == *.* ]] && [[ ! "$1" =~ ^[0-9]+:[0-9]+:[0-9]+$ ]]; then
    HOST="$1"
    shift
fi

# ---------- 依赖检查 ----------
if [ ! -x "$WRK" ]; then
    echo "错误: 未找到 wrk2，请先编译："
    echo "  git clone https://github.com/giltene/wrk2.git tools/wrk2"
    echo "  cd tools/wrk2 && make -j2"
    exit 1
fi
if [ ! -x bin/http_echo ]; then
    echo "错误: 未找到 bin/http_echo，请先 ./build.sh"
    exit 1
fi

# ---------- 解析连接数 ----------
INTERACTIVE=1
if [ $# -ge 1 ]; then
    ARGS=("$@")
    INTERACTIVE=0
else
    echo "压测 HTTP 回显服务器（饱和速率测吞吐上限）"
    read -r -p "服务端 IP（默认 127.0.0.1，跨设备填局域网 IP）: " H_IN || true
    [ -n "${H_IN:-}" ] && HOST="$H_IN"
    echo "连接数格式：单个(20)、多个(20 50 100)、范围(10:100:10)"
    read -r -p "请输入连接数: " INPUT
    read -r -a ARGS <<< "$INPUT"
fi

COUNTS=()
for a in "${ARGS[@]}"; do
    if [[ "$a" =~ ^[0-9]+:[0-9]+:[0-9]+$ ]]; then
        IFS=: read -r start stop step <<< "$a"
        for ((c = start; c <= stop; c += step)); do COUNTS+=("$c"); done
    elif [[ "$a" =~ ^[0-9]+$ ]]; then
        COUNTS+=("$a")
    else
        echo "错误: 无法解析连接数 '$a'" >&2
        exit 1
    fi
done
if [ ${#COUNTS[@]} -eq 0 ]; then
    echo "错误: 没有有效的连接数" >&2
    exit 1
fi
if [ "$INTERACTIVE" -eq 1 ]; then
    read -r -p "每轮时长(秒，默认 $DURATION): " D_IN || true
    [ -n "${D_IN:-}" ] && DURATION="$D_IN"
fi

# ---------- 服务器：本机则自动启停；跨设备则预检远端可达 ----------
SERVER_STARTED=0
if [ "$HOST" = "127.0.0.1" ] || [ "$HOST" = "localhost" ]; then
    if ss -ltn 2>/dev/null | grep -q ":$PORT "; then
        echo "检测到本机 $PORT 已有服务，复用之"
    else
        echo "启动本机 bin/http_echo :$PORT ..."
        ./bin/http_echo "$PORT" >/dev/null 2>&1 &
        SRV_PID=$!
        SERVER_STARTED=1
        sleep 1
        if ! kill -0 "$SRV_PID" 2>/dev/null; then
            echo "错误: 服务器启动失败" >&2
            exit 1
        fi
    fi
else
    echo "跨设备模式：压测目标 http://$HOST:$PORT/（不会启动本机服务器）"
    if ! curl -s -m 3 "http://$HOST:$PORT/" >/dev/null 2>&1; then
        echo "错误: 连不上 $HOST:$PORT —— 检查远端服务器是否启动、防火墙是否放行 $PORT" >&2
        exit 1
    fi
    echo "连通性预检通过"
fi
cleanup() {
    if [ "$SERVER_STARTED" -eq 1 ] && [ -n "${SRV_PID:-}" ]; then
        kill "$SRV_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT

# ---------- 逐连接数压测 ----------
echo ""
echo "目标: http://$HOST:$PORT/   参数: 饱和速率 -R$RATE, 每轮 ${DURATION}s"
echo "----------------------------------------------------------------------"
printf "%-8s %-12s %-12s %-12s %-10s\n" "连接数" "QPS" "延迟p50" "延迟p99" "错误"
echo "----------------------------------------------------------------------"

for c in "${COUNTS[@]}"; do
    OUT=$(cd "$WRK_DIR" && LUA_PATH="./src/?.lua;;" \
        ./wrk -t2 -c"$c" -d"${DURATION}s" -R"$RATE" --latency \
        "http://$HOST:$PORT/" 2>&1 || true)

    # wrk 输出: "26084 requests in 6.00s, 1.64MB read"
    # 所有 grep 加 || true，避免无匹配时 set -e 误退出
    REQ=$(echo "$OUT" | grep -oE '[0-9]+ requests in' | awk '{print $1}' | head -1 || true)
    SECS=$(echo "$OUT" | grep -oE 'in [0-9]+\.[0-9]+s' | grep -oE '[0-9]+\.[0-9]+' | head -1 || true)
    [ -z "${REQ:-}" ] && REQ=0
    [ -z "${SECS:-}" ] && SECS="$DURATION"

    QPS=$(awk -v r="$REQ" -v s="$SECS" 'BEGIN { printf "%.0f", r/s }')

    # 延迟行: "99.000%  5.87s" 取百分位值
    P50=$(echo "$OUT" | grep '50.000%' | awk '{print $2}' | head -1 || true)
    P99=$(echo "$OUT" | grep '99.000%' | awk '{print $2}' | head -1 || true)
    [ -z "${P50:-}" ] && P50="-"
    [ -z "${P99:-}" ] && P99="-"

    ERR=$(echo "$OUT" | grep -oE 'Socket errors:[^)]*' | head -1 || true)
    [ -z "${ERR:-}" ] && ERR="0"

    printf "%-8s %-12s %-12s %-12s %-10s\n" "$c" "$QPS" "$P50" "$P99" "$ERR"
done

echo "----------------------------------------------------------------------"
echo "说明: QPS 为该连接数下的吞吐上限（饱和压测）；延迟因排队偏大属正常。"
echo "      找拐点：连接数增加但 QPS 不再上升，即为服务器容量上限。"
