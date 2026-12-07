// nonblock_server.cpp —— 阶段二：非阻塞 IO 回显服务器（单线程 + 长度前缀分帧）
// 编译: g++ nonblock_server.cpp -o nbs -std=c++11 -lpthread
// 运行: ./nbs [port]        （默认 8081）
// 协议: 4 字节大端长度 + payload，解决粘包/半包
//
// 注意：本阶段只有非阻塞 IO，还没有 IO 多路复用。
//       没有 epoll/poll 时只能不断轮询所有 fd，空闲时 CPU 接近 100%。
//       这正是阶段三引入 IO 多路复用的动机。

#include <arpa/inet.h>
#include <netinet/in.h>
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
#include <string>
#include <vector>

#define PORT        8081
#define BACKLOG     128
#define MAX_FRAME   65536
#define READ_CHUNK  4096

struct Conn {
    int fd;
    std::string inBuf;
    std::string outBuf;
    bool closed = false;
};

static void setNonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// 非阻塞读：一次读到 EAGAIN 为止，数据全部攒入 inBuf
static void readEvents(Conn& c) {
    char buf[READ_CHUNK];
    while (true) {
        ssize_t n = recv(c.fd, buf, sizeof(buf), 0);
        if (n > 0) {
            c.inBuf.append(buf, (size_t)n);
            continue;
        }
        if (n == 0) { c.closed = true; return; }        // 对端关闭
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        c.closed = true;                                // 真错误
        return;
    }
}

// 非阻塞写：能写多少写多少，剩下的留在 outBuf，下次继续
static void writeEvents(Conn& c) {
    while (!c.outBuf.empty()) {
        ssize_t n = send(c.fd, c.outBuf.data(), c.outBuf.size(), MSG_NOSIGNAL);
        if (n > 0) {
            c.outBuf.erase(0, (size_t)n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        c.closed = true;
        return;
    }
}

// 从 inBuf 解析完整帧：[4字节大端长度][payload]，半包则等待下次数据
static void parseFrames(Conn& c) {
    while (c.inBuf.size() >= 4) {
        uint32_t len;
        memcpy(&len, c.inBuf.data(), 4);
        len = ntohl(len);
        if (len > MAX_FRAME) { c.closed = true; return; }
        if (c.inBuf.size() < 4 + (size_t)len) break;    // 半包：等下次
        std::string payload(c.inBuf.data() + 4, len);
        uint32_t net = htonl(len);
        c.outBuf.append((const char*)&net, 4);          // 按帧回显
        c.outBuf.append(payload);
        c.inBuf.erase(0, 4 + (size_t)len);
    }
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
    printf("非阻塞 IO 服务器监听端口 %d ...\n", port);

    std::vector<Conn> conns;
    while (true) {
        // 1) 非阻塞 accept：把 backlog 里的连接一次收完
        while (true) {
            int fd = accept(listen_fd, nullptr, nullptr);
            if (fd >= 0) {
                setNonblock(fd);
                Conn c;
                c.fd = fd;
                conns.push_back(c);
                printf("新连接 fd=%d, 当前连接数=%zu\n", fd, conns.size());
                continue;
            }
            if (errno == EINTR) continue;
            break;  // EAGAIN：暂无新连接
        }

        // 2) 忙等轮询所有连接：非阻塞 recv -> 解帧 -> 非阻塞 send
        for (size_t i = 0; i < conns.size(); ) {
            Conn& c = conns[i];
            readEvents(c);
            if (!c.closed) parseFrames(c);
            if (!c.closed) writeEvents(c);
            if (c.closed) {
                printf("连接关闭 fd=%d\n", c.fd);
                close(c.fd);
                conns[i] = conns.back();
                conns.pop_back();
            } else {
                ++i;
            }
        }
    }
    close(listen_fd);
    return 0;
}
