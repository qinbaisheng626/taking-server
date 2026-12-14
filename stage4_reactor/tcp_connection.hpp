// tcp_connection.hpp —— TcpConnection：一条连接的状态机（阶段四）
//
// 为什么要单独抽象连接：阶段三的 struct Conn 只装了 fd 和缓冲区，
// 收发逻辑全写在 main 的 if/else 里。这里把「一条连接」变成一个
// 自洽对象：持 Channel + 收发缓冲，自己处理半包粘包与写出。
//
// 生命周期：用 shared_ptr 自保活，回调执行期间对象不会被析构；
// 所有状态只在所属 EventLoop 线程里修改，因此无需加锁。
//
// 本步定缓冲与回调接口；收包解帧、发包开关分后续两步补齐。

#pragma once

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "eventloop.hpp"
#include "protocol.hpp"

class TcpConnection : public std::enable_shared_from_this<TcpConnection> {
public:
    using MessageCallback = std::function<void(
        const std::shared_ptr<TcpConnection>&, const chatproto::Message&)>;
    using CloseCallback = std::function<void(
        const std::shared_ptr<TcpConnection>&)>;

    TcpConnection(EventLoop* loop, int fd);
    ~TcpConnection();

    TcpConnection(const TcpConnection&) = delete;
    TcpConnection& operator=(const TcpConnection&) = delete;

    void start();
    // 线程安全：任意线程可调用，内部投递到所属 loop 执行
    void send(const std::string& wire);

    void setMessageCallback(MessageCallback cb) { messageCallback_ = std::move(cb); }
    void setCloseCallback(CloseCallback cb) { closeCallback_ = std::move(cb); }

    EventLoop* loop() const { return loop_; }
    int fd() const { return channel_->fd(); }

private:
    void handleRead();
    void handleWrite();
    void handleClose();

    EventLoop* loop_;
    std::unique_ptr<Channel> channel_;
    std::string inBuf_;
    std::string outBuf_;
    MessageCallback messageCallback_;
    CloseCallback closeCallback_;
    bool closing_ = false;   // 关闭只调度一次：延迟关闭排队期间可能多次触发
};

inline TcpConnection::TcpConnection(EventLoop* loop, int fd)
    : loop_(loop), channel_(new Channel(fd)) {
    loop_->registerChannel(channel_.get());

    // 回调里先取 shared_from_this 保活：连接可能在回调中被移除，
    // 但对象要等回调返回后才析构。
    channel_->setReadCallback([this]() {
        auto self = shared_from_this();
        handleRead();
        (void)self;
    });
    channel_->setWriteCallback([this]() {
        auto self = shared_from_this();
        handleWrite();
        (void)self;
    });
    channel_->setCloseCallback([this]() {
        auto self = shared_from_this();
        handleClose();
        (void)self;
    });
    channel_->setErrorCallback([this]() {
        auto self = shared_from_this();
        handleClose();
        (void)self;
    });
}

inline TcpConnection::~TcpConnection() {
    if (channel_) close(channel_->fd());
}

inline void TcpConnection::start() {
    loop_->assertInLoopThread();
    channel_->enableRead();
    channel_->update();
}

inline void TcpConnection::send(const std::string& wire) {
    loop_->runInLoop([this, wire]() {
        outBuf_.append(wire);
        handleWrite();
    });
}

// 关闭必须延迟到下一次 loop 迭代：Channel::handleEvent 在 readCallback
// 返回后还会访问 writeCallback_，若在此同步 remove/析构，Channel 被 delete
// 而 handleEvent 仍在用，造成 UAF（HTTP 版已被 ASan 证实，同源 bug）。
// queueInLoop 捕获 self 保活，等 handleEvent 安全返回后才真正关闭。
inline void TcpConnection::handleClose() {
    loop_->assertInLoopThread();
    if (closing_) return;
    closing_ = true;
    auto self = shared_from_this();
    loop_->queueInLoop([this, self]() {
        channel_->remove();
        if (closeCallback_) closeCallback_(self);
    });
}

// 读到 EAGAIN 为止；攒入 inBuf 后按 [4B len][cmd][seq][body] 解帧。
// 半包则 break 等下次数据，粘包则循环拆出多条——沿用阶段三的解帧思路。
inline void TcpConnection::handleRead() {
    loop_->assertInLoopThread();
    char buf[4096];

    while (true) {
        ssize_t n = recv(channel_->fd(), buf, sizeof(buf), 0);
        if (n > 0) {
            inBuf_.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n == 0) {           // 对端关闭
            handleClose();
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        handleClose();          // 真错误
        return;
    }

    while (inBuf_.size() >= chatproto::kLenSize) {
        uint32_t netLen = 0;
        memcpy(&netLen, inBuf_.data(), chatproto::kLenSize);
        uint32_t len = ntohl(netLen);

        const uint32_t kMaxLen = chatproto::kCmdSize + chatproto::kSeqSize
                               + chatproto::kMaxBodySize;
        if (len == 0 || len > kMaxLen) {
            handleClose();      // 非法长度，防御性关闭
            return;
        }
        if (inBuf_.size() < chatproto::kLenSize + len) break;  // 半包：等下次

        chatproto::Message msg;
        if (!chatproto::decode(inBuf_.data() + chatproto::kLenSize, len, &msg)) {
            handleClose();
            return;
        }
        inBuf_.erase(0, chatproto::kLenSize + len);

        // 业务只拿到完整消息，不必再处理字节流边界
        if (messageCallback_) messageCallback_(shared_from_this(), msg);
    }
}

// 尽量把 outBuf 写完；写空就取消 EPOLLOUT，避免「几乎总是可写」
// 导致 epoll_wait 持续返回而空转。MSG_NOSIGNAL 避免对端关闭时
// 触发 SIGPIPE 终止进程——比全局 signal(SIGPIPE, SIG_IGN) 更局部。
inline void TcpConnection::handleWrite() {
    loop_->assertInLoopThread();

    while (!outBuf_.empty()) {
        // 用 ::send 避开成员函数 TcpConnection::send 的名字遮蔽
        ssize_t n = ::send(channel_->fd(), outBuf_.data(), outBuf_.size(), MSG_NOSIGNAL);
        if (n > 0) {
            outBuf_.erase(0, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        handleClose();          // 真错误
        return;
    }

    if (outBuf_.empty() && (channel_->events() & EPOLLOUT)) {
        channel_->disableWrite();
        channel_->update();
    } else if (!outBuf_.empty() && !(channel_->events() & EPOLLOUT)) {
        channel_->enableWrite();
        channel_->update();
    }
}
