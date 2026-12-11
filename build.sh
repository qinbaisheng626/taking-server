#!/usr/bin/env bash
# build.sh —— 一键编译所有阶段的服务器与压测客户端
# 用法: ./build.sh          （从项目根目录执行）
# 产物: bin/tp  bin/nbs  bin/es  bin/rs  bin/cs  bin/http_echo
set -e

cd "$(dirname "$0")"
mkdir -p bin

CXX="g++ -std=c++11 -lpthread"

# 阶段一：每连接一线程回显服务器
$CXX stage1_thread_per/thread_per.cpp -o bin/tp
# 阶段二：非阻塞 IO + 长度前缀分帧
$CXX stage2_nonblock/nonblock_server.cpp -o bin/nbs
# 阶段三：epoll IO 多路复用
$CXX stage3_epoll/epoll_server.cpp -o bin/es
# 阶段四：事件驱动 one loop per thread（跨目录引用 include/protocol.hpp）
$CXX stage4_reactor/reactor_server.cpp -o bin/rs -I include
# 压测客户端（跨目录引用 include/protocol.hpp）
$CXX tests/client_stress.cpp -o bin/cs -I include
# HTTP 回显服务器（压测工具，复用 stage4_reactor 的协议无关组件）
$CXX tests/http_echo_server.cpp -o bin/http_echo -I stage4_reactor

echo "编译完成:"
ls -l bin/
