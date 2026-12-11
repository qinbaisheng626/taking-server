// thread_per_conn.c  —— 每连接一线程 回显服务器
// 编译: gcc thread_per_conn.c -o tp -lpthread
// 测试: ./tp 8080   然后 telnet 127.0.0.1 8080

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>

#define PORT        8080
#define BACKLOG     128
#define BUF_SIZE    4096

// 每个连接线程的入口函数
void *handle_conn(void *arg) {
    int fd = (int)(intptr_t)arg;      // 从参数里取出连接 fd
    char buf[BUF_SIZE];

    printf("[thread %lu] 处理连接 fd=%d\n", (unsigned long)pthread_self(), fd);

    // 阻塞循环：一条连接一个线程，顺序处理
    while (1) {
        ssize_t n = read(fd, buf, sizeof(buf));   // 没数据就阻塞在这里
        if (n > 0) {
            // 回显：原样写回（简化版，未处理"写不完"的情况）
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, n - off);
                if (w <= 0) { goto done; }
                off += w;
            }
        } else if (n == 0) {
            // 对端关闭连接
            printf("[thread %lu] 对端关闭 fd=%d\n", (unsigned long)pthread_self(), fd);
            break;
        } else {
            if (errno == EINTR) continue;          // 被信号打断，重试
            perror("read");
            break;
        }
    }
done:
    close(fd);                         // 连接结束，关闭 fd
    printf("[thread %lu] 线程退出\n", (unsigned long)pthread_self());
    return NULL;
}

int main(int argc, char *argv[]) {
    int port = (argc > 1) ? atoi(argv[1]) : PORT;

    // 1. 创建监听 socket
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); exit(1); }

    // 允许端口复用，避免重启时报 Address already in use
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    // 2. bind + listen
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); exit(1);
    }
    if (listen(listen_fd, BACKLOG) < 0) {
        perror("listen"); exit(1);
    }
    printf("监听端口 %d ...\n", port);

    // 3. 主循环：只负责 accept，每来一个连接开一个线程
    while (1) {
        struct sockaddr_in cli;
        socklen_t len = sizeof(cli);

        int conn_fd = accept(listen_fd, (struct sockaddr *)&cli, &len);
        if (conn_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }

        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &cli.sin_addr, ip, sizeof(ip));
        printf("新连接来自 %s:%d, fd=%d\n", ip, ntohs(cli.sin_port), conn_fd);

        // 4. 为这个连接创建线程，把 fd 作为参数传进去
        pthread_t tid;
        // 注意：fd 是 int，转成 intptr_t 再转 void* 传递，避免指针截断警告
        int ret = pthread_create(&tid, NULL, handle_conn, (void *)(intptr_t)conn_fd);
        if (ret != 0) {
            fprintf(stderr, "pthread_create: %s\n", strerror(ret));
            close(conn_fd);            // 线程没起来，自己关掉 fd
            continue;
        }
        pthread_detach(tid);           // 分离线程，退出后资源自动回收，无需 join
    }

    close(listen_fd);
    return 0;
}