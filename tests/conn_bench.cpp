// conn_bench.cpp —— 长连接容量 + 请求-响应延迟压测（阶段四聊天协议）
//
// 它解决什么问题：
//   cs 是「一连接一线程」，1 万连接要 1 万线程，客户端机器先撑不住。
//   本工具用多线程 + epoll（one loop per thread）：N 个 worker 线程各有
//   独立 epoll 与一批连接，连接轮询分配、线程间无共享状态无锁，避免客户端
//   自己成为瓶颈。每个连接低频地「发一个请求 → 等一个响应」，测的是真实
//   聊天场景：一条连接从建连、收发到关闭整个过程的延迟与存活率。
//
// 和 wrk2 的区别：
//   wrk2 是饱和速率（-R1000000），请求排队、P99 涨到秒级，不是聊天场景。
//   本工具每个连接按固定间隔发请求（默认 200ms 一次），量的是真实往返延迟。
//
// 编译: g++ tests/conn_bench.cpp -o bin/conn_bench -std=c++11 -lpthread -I include
// 用法: ./bin/conn_bench <连接数> <服务端IP> <端口> <持续秒数> [间隔ms=200] [线程数=核数]
// 示例:
//   ./bin/conn_bench 1000 127.0.0.1 8082 10        # 1000 连接，每 200ms 一次
//   ./bin/conn_bench 10000 127.0.0.1 8082 30 200 8 # 1万连接，8 个客户端线程
//   ./bin/conn_bench 10000 192.168.1.100 8082 30   # 跨设备 1 万连接压 30 秒
//
// 输出：
//   建连成功/失败数、请求成功/失败数（连接存活率）
//   延迟 min/avg/p50/p99/max —— 只看 p99，长尾卡顿它才暴露

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "protocol.hpp"

// 一条连接的状态机：建连中 → 空闲(可发) → 等响应
enum class State { Connecting, Idle, Waiting, Closed };

struct Conn {
    int fd = -1;
    State state = State::Connecting;
    uint32_t seq = 0;
    std::string inBuf;
    int64_t sendUs = 0;      // 本请求发出时刻（算延迟用）
    int64_t nextSendUs = 0;  // 下次允许发请求的时刻
    std::string body;        // 当前请求 body，校验回显
};

// 单个 worker 的全部状态：独立 epoll、一批连接、独立统计。
// 线程间不共享（连接按 id % N 轮询分配），所以无需加锁。
struct Worker {
    int id = 0;
    int epfd = -1;
    std::vector<Conn> conns;
    int built = 0;
    int connectedOk = 0, connectedFail = 0;
    int reqOk = 0, reqFail = 0;
    std::vector<double> latencies;
};

static int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 从 inBuf 解出一条完整聊天帧；半包返回 false 等下次，粘包由调用方循环
static bool popMessage(Conn& c, chatproto::Message* out) {
    while (c.inBuf.size() >= chatproto::kLenSize) {
        uint32_t netLen = 0;
        memcpy(&netLen, c.inBuf.data(), chatproto::kLenSize);
        uint32_t len = ntohl(netLen);
        const uint32_t kMax = chatproto::kCmdSize + chatproto::kSeqSize
                            + chatproto::kMaxBodySize;
        if (len == 0 || len > kMax) return false;  // 非法帧，交由上层关闭
        if (c.inBuf.size() < chatproto::kLenSize + len) return false;  // 半包
        if (!chatproto::decode(c.inBuf.data() + chatproto::kLenSize, len, out))
            return false;
        c.inBuf.erase(0, chatproto::kLenSize + len);
        return true;
    }
    return false;
}

static void printHelp(const char* prog) {
    printf("用法: %s <连接数> <服务端IP> <端口> <持续秒数> [间隔ms=200] [线程数=核数]\n", prog);
    printf("\n参数:\n");
    printf("  连接数     同时保持的长连接条数\n");
    printf("  服务端IP   跨设备压测时填服务端的局域网 IP\n");
    printf("  端口       服务端端口，rs 默认 8082\n");
    printf("  持续秒数   压测时长\n");
    printf("  间隔ms     每条连接多久发一次请求（默认200），越大越像真实聊天的空闲连接\n");
    printf("  线程数     客户端 epoll 线程数（默认=核数），连接轮询分配到各线程\n");
    printf("\n示例:\n");
    printf("  %s 1000 127.0.0.1 8082 10              # 本机1000连接\n", prog);
    printf("  %s 10000 192.168.1.100 8082 30 200 8   # 跨设备1万连接，8客户端线程\n", prog);
    printf("\n输出:\n");
    printf("  连接成功/失败 = 能同时挂住多少条连接（容量）\n");
    printf("  请求成功/失败 = 连接存活率\n");
    printf("  延迟 p99      = 长尾卡顿，只看它\n");
    printf("\n不带参数或参数不足时也会显示本帮助；运行时用 -h 可随时查看。\n");
}

// 一个 worker 线程的完整生命周期：建连 → 收发 → 到时收尾。
// total/nthreads 个连接分配给本线程（按全局 id = w.id + k*nthreads）。
static void workerThread(Worker& w, const struct sockaddr_in& addr,
                         int total, int nthreads, int intervalMs,
                         int64_t deadline, int perBatch) {
    w.epfd = epoll_create1(EPOLL_CLOEXEC);
    if (w.epfd < 0) { perror("epoll_create1"); return; }

    // 本线程负责的连接数：整除余下的前几个线程各多承担 1 个
    int mine = total / nthreads + (w.id < total % nthreads ? 1 : 0);
    w.conns.resize(mine);

    epoll_event evs[2048];

    while (nowUs() < deadline) {
        // 分批建连：每线程每轮建 perBatch 个，避免瞬间 SYN 打满 listen 队列
        for (int k = 0; k < perBatch && w.built < mine; ++k, ++w.built) {
            Conn& c = w.conns[w.built];
            c.fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (c.fd < 0) { w.connectedFail++; c.state = State::Closed; continue; }
            if (connect(c.fd, (const struct sockaddr*)&addr, sizeof(addr)) < 0 &&
                errno != EINPROGRESS) {
                w.connectedFail++; close(c.fd); c.fd = -1; c.state = State::Closed;
                continue;
            }
            epoll_event ev;
            ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP;
            ev.data.ptr = &c;
            epoll_ctl(w.epfd, EPOLL_CTL_ADD, c.fd, &ev);
        }

        int n = epoll_wait(w.epfd, evs, 2048, 5);
        for (int i = 0; i < n; ++i) {
            Conn& c = *static_cast<Conn*>(evs[i].data.ptr);
            uint32_t ev = evs[i].events;

            // 建连完成：EPOLLOUT 表示 connect 结束，用 SO_ERROR 判断成败
            if (c.state == State::Connecting && (ev & EPOLLOUT)) {
                int err = 0;
                socklen_t len = sizeof(err);
                getsockopt(c.fd, SOL_SOCKET, SO_ERROR, &err, &len);
                if (err == 0) {
                    c.state = State::Idle;
                    c.nextSendUs = nowUs();  // 连上立即发第一条
                    w.connectedOk++;
                } else {
                    w.connectedFail++;
                    c.state = State::Closed;
                    epoll_ctl(w.epfd, EPOLL_CTL_DEL, c.fd, nullptr);
                    close(c.fd); c.fd = -1;
                    continue;
                }
            }

            if (c.state == State::Closed) continue;

            // 对端关闭 / 错误：记为一次失败请求，关闭连接
            if ((ev & EPOLLRDHUP) || (ev & EPOLLERR) || (ev & EPOLLHUP)) {
                w.reqFail++;
                c.state = State::Closed;
                epoll_ctl(w.epfd, EPOLL_CTL_DEL, c.fd, nullptr);
                close(c.fd); c.fd = -1;
                continue;
            }

            // 空闲且到点了：发一个请求
            if (c.state == State::Idle && nowUs() >= c.nextSendUs) {
                c.seq++;
                c.body = "ping-" + std::to_string(c.seq);
                std::string wire = chatproto::encode(chatproto::Cmd::kEcho,
                                                     c.seq, c.body);
                ssize_t sent = ::send(c.fd, wire.data(), wire.size(), MSG_NOSIGNAL);
                if (sent != static_cast<ssize_t>(wire.size())) {
                    w.reqFail++;
                    c.state = State::Closed;
                    epoll_ctl(w.epfd, EPOLL_CTL_DEL, c.fd, nullptr);
                    close(c.fd); c.fd = -1;
                    continue;
                }
                c.sendUs = nowUs();
                c.state = State::Waiting;
            }

            // 等响应：读到 EAGAIN 为止，解帧校验后记延迟
            if ((c.state == State::Waiting) && (ev & EPOLLIN)) {
                char buf[4096];
                bool closed = false;
                while (true) {
                    ssize_t nr = recv(c.fd, buf, sizeof(buf), 0);
                    if (nr > 0) { c.inBuf.append(buf, static_cast<size_t>(nr)); continue; }
                    if (nr == 0) { closed = true; break; }
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    closed = true; break;
                }
                if (closed) {
                    w.reqFail++;
                    c.state = State::Closed;
                    epoll_ctl(w.epfd, EPOLL_CTL_DEL, c.fd, nullptr);
                    close(c.fd); c.fd = -1;
                    continue;
                }

                chatproto::Message msg;
                while (popMessage(c, &msg)) {
                    if (msg.cmd == chatproto::Cmd::kEcho &&
                        msg.seq == c.seq && msg.body == c.body) {
                        int64_t us = nowUs() - c.sendUs;
                        w.latencies.push_back(us / 1000.0);
                        w.reqOk++;
                    } else {
                        w.reqFail++;
                    }
                    c.state = State::Idle;
                    c.nextSendUs = nowUs() + static_cast<int64_t>(intervalMs) * 1000;
                }
            }
        }
    }

    for (Conn& c : w.conns) {
        if (c.fd >= 0) { epoll_ctl(w.epfd, EPOLL_CTL_DEL, c.fd, nullptr); close(c.fd); }
    }
    close(w.epfd);
}

int main(int argc, char* argv[]) {
    // 打印用法：-h / --help，或参数不足时
    if (argc > 1 && (strcmp(argv[1], "-h") == 0 ||
                     strcmp(argv[1], "--help") == 0)) {
        printHelp(argv[0]);
        return 0;
    }
    if (argc < 5) {
        printHelp(argv[0]);
        return 1;
    }
    int nconn = atoi(argv[1]);
    const char* ip = argv[2];
    int port = atoi(argv[3]);
    int duration = atoi(argv[4]);
    int intervalMs = (argc >= 6) ? atoi(argv[5]) : 200;
    unsigned int hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    int nthreads = (argc >= 7) ? atoi(argv[6]) : static_cast<int>(hw);

    if (nconn <= 0 || duration <= 0 || intervalMs <= 0 || nthreads <= 0) {
        fprintf(stderr, "错误: 连接数/秒数/间隔/线程数必须为正数\n");
        return 1;
    }
    if (nthreads > nconn) nthreads = nconn;  // 线程数不超过连接数

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, ip, &addr.sin_addr);

    auto deadline = nowUs() + static_cast<int64_t>(duration) * 1000000;

    // 每线程每轮建连数：总批大小控制在 ~200，分摊到各线程，不瞬间打满 SYN 队列
    int perBatch = 200 / nthreads;
    if (perBatch < 1) perBatch = 1;

    printf("目标 %s:%d，连接数 %d，%d 客户端线程，每 %dms 一次请求，持续 %d 秒\n",
           ip, port, nconn, nthreads, intervalMs, duration);
    printf("（用 -h 查看用法与输出说明）\n");

    std::vector<Worker> workers(nthreads);
    std::vector<std::thread> threads;
    threads.reserve(nthreads);
    for (int i = 0; i < nthreads; ++i) {
        workers[i].id = i;
        workers[i].latencies.reserve(1024 * 1024 / nthreads);
        threads.emplace_back(workerThread, std::ref(workers[i]), std::cref(addr),
                             nconn, nthreads, intervalMs, deadline, perBatch);
    }
    for (auto& t : threads) t.join();

    // 汇总各线程统计（join 后无并发，直接累加）
    int connectedOk = 0, connectedFail = 0, reqOk = 0, reqFail = 0;
    std::vector<double> latencies;
    size_t totalLat = 0;
    for (auto& w : workers) {
        connectedOk += w.connectedOk;
        connectedFail += w.connectedFail;
        reqOk += w.reqOk;
        reqFail += w.reqFail;
        totalLat += w.latencies.size();
    }
    latencies.reserve(totalLat);
    for (auto& w : workers) {
        latencies.insert(latencies.end(), w.latencies.begin(), w.latencies.end());
    }

    printf("\n========== 结果 ==========\n");
    printf("连接: 成功 %d / 失败 %d\n", connectedOk, connectedFail);
    printf("请求: 成功 %d / 失败 %d（失败含连接被关闭）\n", reqOk, reqFail);

    if (!latencies.empty()) {
        std::sort(latencies.begin(), latencies.end());
        double sum = 0;
        for (double v : latencies) sum += v;
        size_t n = latencies.size();
        printf("延迟(ms): min %.3f, avg %.3f, p50 %.3f, p99 %.3f, max %.3f\n",
               latencies.front(), sum / n,
               latencies[n * 50 / 100], latencies[n * 99 / 100],
               latencies.back());
        printf("（看 p99：长尾卡顿它才暴露；p50 低不代表没卡顿）\n");
    } else {
        printf("无成功请求——检查协议是否匹配（本工具用聊天协议，服务端须为 rs）\n");
    }
    return 0;
}
