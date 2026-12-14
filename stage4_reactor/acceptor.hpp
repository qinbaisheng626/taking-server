// acceptor.hpp —— Acceptor：只负责「接受新连接」（阶段四）
//
// 为什么把 accept 单独拆出来：阶段三里 main 循环既 accept 又处理业务，
// 突发建连会打断已有连接的处理。拆开后 mainLoop 只跑 Acceptor，
// IO loop 只处理已建立连接的读写，两者互不干扰。
//
// 绑定 INADDR_ANY 以保留局域网设备压测的能力。
//
// 本步完成 listen socket 的建立；非阻塞 accept 与回调下一步补齐。

#pragma once

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <utility>

#include "channel.hpp"
#include "eventloop.hpp"

class Acceptor {
public:
    using NewConnectionCallback = std::function<void(int fd)>;

    Acceptor(EventLoop* loop, int port)
        : loop_(loop), listenFd_(::socket(AF_INET, SOCK_STREAM, 0)) {
        int opt = 1;
        ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        int flags = ::fcntl(listenFd_, F_GETFL, 0);
        ::fcntl(listenFd_, F_SETFL, flags | O_NONBLOCK);

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);  // 局域网设备可访问
        addr.sin_port = htons(static_cast<uint16_t>(port));
        if (::bind(listenFd_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            perror("bind");
            exit(1);
        }
        // backlog 从 128 提到系统上限：瞬时大量建连时，128 的完成队列
        // 会被迅速填满，多余连接的 SYN-ACK 反复重传、迟迟入不了 ESTABLISHED，
        // 客户端 EPOLLOUT 永远不来。accept 单线程循环到 EAGAIN 足够快，
        // 瓶颈是队列容量而非线程数。
        if (::listen(listenFd_, SOMAXCONN) < 0) {
            perror("listen");
            exit(1);
        }

        listenChannel_.reset(new Channel(listenFd_));
        loop_->registerChannel(listenChannel_.get());
        listenChannel_->setReadCallback([this]() { handleRead(); });
        listenChannel_->enableRead();
        listenChannel_->update();
    }

    ~Acceptor() {
        if (listenFd_ >= 0) close(listenFd_);
    }

    Acceptor(const Acceptor&) = delete;
    Acceptor& operator=(const Acceptor&) = delete;

    void setNewConnectionCallback(NewConnectionCallback cb) {
        newConnectionCallback_ = std::move(cb);
    }

private:
    void handleRead();

    EventLoop* loop_;
    int listenFd_;
    std::unique_ptr<Channel> listenChannel_;
    NewConnectionCallback newConnectionCallback_;
};

// 非阻塞 listen fd 一次事件可能对应多个待建连接，必须循环 accept 到
// EAGAIN 为止，否则残留连接要等下一轮事件（LT 下会反复通知）才被处理。
inline void Acceptor::handleRead() {
    loop_->assertInLoopThread();
    while (true) {
        int connFd = ::accept4(listenFd_, nullptr, nullptr,
                               SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (connFd >= 0) {
            if (newConnectionCallback_) newConnectionCallback_(connFd);
            continue;
        }
        if (errno == EINTR) continue;
        break;  // EAGAIN：本轮建连已收完
    }
}
