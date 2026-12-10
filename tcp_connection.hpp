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

#include <unistd.h>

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

inline void TcpConnection::handleClose() {
    loop_->assertInLoopThread();
    channel_->remove();
    if (closeCallback_) closeCallback_(shared_from_this());
}
