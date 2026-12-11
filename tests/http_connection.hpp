// http_connection.hpp —— HTTP 回显用的连接类（压测工具，不属于阶段四框架）
//
// 为什么单独写一个连接类而不是改 TcpConnection：
//   TcpConnection::handleRead 把 [4B len][cmd][seq][body] 解帧写死，且
//   MessageCallback 绑定 chatproto::Message。HTTP 是文本协议，若往里注入
//   解码器会改动已验证的阶段四代码。这里复用协议无关的 Channel/EventLoop/
//   Poller/Acceptor，另起一个只认 HTTP 的连接类，与现有框架并存互不干扰。
//
// 生命周期与线程模型同 TcpConnection：shared_ptr 自保活，状态只在所属
// loop 线程修改，无需加锁。

#pragma once

#include <netinet/in.h>
#include <netinet/tcp.h>   // TCP_NODELAY
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "eventloop.hpp"

class HttpConnection : public std::enable_shared_from_this<HttpConnection> {
public:
    using CloseCallback = std::function<void(const std::shared_ptr<HttpConnection>&)>;

    HttpConnection(EventLoop* loop, int fd);
    ~HttpConnection();

    HttpConnection(const HttpConnection&) = delete;
    HttpConnection& operator=(const HttpConnection&) = delete;

    void start();
    void send(const std::string& bytes);   // 任意线程可调用，投递到所属 loop
    void setCloseCallback(CloseCallback cb) { closeCallback_ = std::move(cb); }

    int fd() const { return channel_->fd(); }

private:
    void handleRead();
    void handleWrite();
    void handleClose();

    EventLoop* loop_;
    std::unique_ptr<Channel> channel_;
    std::string inBuf_;
    std::string outBuf_;
    CloseCallback closeCallback_;
};

inline HttpConnection::HttpConnection(EventLoop* loop, int fd)
    : loop_(loop), channel_(new Channel(fd)) {
    // 小响应多：关 Nagle，避免 ACK 延迟把回显拖到 40ms，污染延迟数据
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    loop_->registerChannel(channel_.get());

    // 四类回调都先取 shared_from_this 保活：连接可能在回调中被移除，
    // 但对象要等回调返回后才析构（与 TcpConnection 同一套约定）。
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

inline HttpConnection::~HttpConnection() {
    if (channel_) close(channel_->fd());
}

inline void HttpConnection::start() {
    loop_->assertInLoopThread();
    channel_->enableRead();
    channel_->update();
}

inline void HttpConnection::send(const std::string& bytes) {
    loop_->runInLoop([this, bytes]() {
        outBuf_.append(bytes);
        handleWrite();
    });
}

// 下一步填充：处理关闭事件
inline void HttpConnection::handleClose() {
    loop_->assertInLoopThread();
    channel_->remove();
    if (closeCallback_) closeCallback_(shared_from_this());
}

// 下一步填充：读请求、拆帧、回显（HTTP 解析）
inline void HttpConnection::handleRead() {}

// 下一步填充：缓冲发送 + EPOLLOUT 按需开关
inline void HttpConnection::handleWrite() {}
