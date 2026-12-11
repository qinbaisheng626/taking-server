// epoll_server.cpp —— 阶段三：IO 多路复用（epoll）回显服务器
// 编译: g++ epoll_server.cpp -o es -std=c++11 -lpthread
// 运行: ./es [port]        （默认 8082）
// 协议: 4 字节大端长度 + payload（与阶段二一致）
//
// 与阶段二的对比：
//   阶段二（非阻塞 + 忙等轮询）：无连接时 CPU 也接近 100%
//   阶段三（epoll）：单线程阻塞在 epoll_wait，有事件才处理，空闲 CPU 接近 0%
// 本版本使用水平触发(LT)，读写仍为非阻塞，并保留应用层缓冲区处理 EAGAIN。

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#define PORT        8082
#define BACKLOG     128
#define MAX_EVENTS  1024
#define MAX_FRAME   65536
#define READ_CHUNK  4096

struct Conn {
    int fd;
    uint32_t events;
    std::string inBuf;
    std::string outBuf;
};

static void setNonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void ctl(int epfd, int op, int fd, uint32_t events) {
    epoll_event ev;
    ev.events = events;
    ev.data.fd = fd;
    if (epoll_ctl(epfd, op, fd, &ev) < 0) {
        perror("epoll_ctl");
    }
}

static bool handleWrite(int epfd, Conn& c);

// 读事件：读到 EAGAIN 为止，攒入 inBuf 后解帧，把回显追加到 outBuf
static bool handleRead(int epfd, Conn& c) {
    char buf[READ_CHUNK];
    while (true) {
        ssize_t n = recv(c.fd, buf, sizeof(buf), 0);
        if (n > 0) {
            c.inBuf.append(buf, (size_t)n);
            continue;
        }
        if (n == 0) return false;                       // 对端关闭
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        return false;                                   // 真错误
    }

    while (c.inBuf.size() >= 4) {
        uint32_t len;
        memcpy(&len, c.inBuf.data(), 4);
        len = ntohl(len);
        if (len > MAX_FRAME) return false;
        if (c.inBuf.size() < 4 + (size_t)len) break;    // 半包：等下次
        std::string payload(c.inBuf.data() + 4, len);
        uint32_t net = htonl(len);
        c.outBuf.append((const char*)&net, 4);
        c.outBuf.append(payload);
        c.inBuf.erase(0, 4 + (size_t)len);
    }

    // 有数据要发：尝试立即写，写不完再注册 EPOLLOUT
    if (!c.outBuf.empty() && !handleWrite(epfd, c)) return false;
    return true;
}

// 写事件：尽量把 outBuf 写完；写空后取消 EPOLLOUT，避免无谓的写就绪通知
static bool handleWrite(int epfd, Conn& c) {
    while (!c.outBuf.empty()) {
        ssize_t n = send(c.fd, c.outBuf.data(), c.outBuf.size(), MSG_NOSIGNAL);
        if (n > 0) {
            c.outBuf.erase(0, (size_t)n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        return false;
    }

    if (c.outBuf.empty() && (c.events & EPOLLOUT)) {
        c.events &= ~EPOLLOUT;
        ctl(epfd, EPOLL_CTL_MOD, c.fd, c.events);
    } else if (!c.outBuf.empty() && !(c.events & EPOLLOUT)) {
        c.events |= EPOLLOUT;
        ctl(epfd, EPOLL_CTL_MOD, c.fd, c.events);
    }
    return true;
}

int main(int argc, char* argv[]) {
    int port = (argc > 1) ? atoi(argv[1]) : PORT;
    signal(SIGPIPE, SIG_IGN);

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); return 1; }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    setNonblock(listen_fd);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(listen_fd, BACKLOG) < 0) { perror("listen"); return 1; }

    int epfd = epoll_create1(0);
    if (epfd < 0) { perror("epoll_create1"); return 1; }
    ctl(epfd, EPOLL_CTL_ADD, listen_fd, EPOLLIN);
    printf("epoll IO 多路复用服务器监听端口 %d ...\n", port);

    std::map<int, Conn> conns;
    epoll_event events[MAX_EVENTS];

    while (true) {
        // 阻塞等待事件：没有事件时线程休眠，CPU 不忙等
        int n = epoll_wait(epfd, events, MAX_EVENTS, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t ev = events[i].events;

            if (fd == listen_fd) {
                while (true) {
                    int cfd = accept(listen_fd, nullptr, nullptr);
                    if (cfd >= 0) {
                        setNonblock(cfd);
                        Conn c;
                        c.fd = cfd;
                        c.events = EPOLLIN;
                        conns[cfd] = c;
                        ctl(epfd, EPOLL_CTL_ADD, cfd, EPOLLIN);
                        printf("新连接 fd=%d, 当前连接数=%zu\n", cfd, conns.size());
                        continue;
                    }
                    if (errno == EINTR) continue;
                    break;  // EAGAIN：收完
                }
                continue;
            }

            auto it = conns.find(fd);
            if (it == conns.end()) continue;
            Conn& c = it->second;
            bool alive = true;

            if (ev & (EPOLLERR | EPOLLHUP)) {
                alive = false;
            } else {
                if (ev & EPOLLIN) alive = handleRead(epfd, c);
                if (alive && (ev & EPOLLOUT)) {
                    if (!handleWrite(epfd, c)) alive = false;
                }
            }

            if (!alive) {
                printf("连接关闭 fd=%d\n", fd);
                ctl(epfd, EPOLL_CTL_DEL, fd, 0);
                close(fd);
                conns.erase(it);
            }
        }
    }
    close(epfd);
    close(listen_fd);
    return 0;
}
