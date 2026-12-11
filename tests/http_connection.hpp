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
    // 路由回调：连接类只管拆帧/解析/格式化，业务逻辑（GET / 或 /n）由服务器注入。
    // 与 TcpConnection 的 MessageCallback 同构，保持职责边界一致。
    using RequestCallback = std::function<std::string(
        const std::string& method, const std::string& path)>;

    HttpConnection(EventLoop* loop, int fd);
    ~HttpConnection();

    HttpConnection(const HttpConnection&) = delete;
    HttpConnection& operator=(const HttpConnection&) = delete;

    void start();
    void send(const std::string& bytes);   // 任意线程可调用，投递到所属 loop
    void setCloseCallback(CloseCallback cb) { closeCallback_ = std::move(cb); }
    void setRequestCallback(RequestCallback cb) { requestCallback_ = std::move(cb); }

    int fd() const { return channel_->fd(); }

private:
    void handleRead();
    void handleWrite();
    void handleClose();
    void scheduleClose();   // 延迟到下次事件循环迭代关闭，避开 Channel::handleEvent 栈

    EventLoop* loop_;
    std::unique_ptr<Channel> channel_;
    std::string inBuf_;
    std::string outBuf_;
    CloseCallback closeCallback_;
    RequestCallback requestCallback_;
    bool closing_ = false;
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

// 关闭必须延迟到下一次 loop 迭代：
// Channel::handleEvent 在 readCallback 返回后还会访问 writeCallback_，
// 若在此同步 remove/析构，Channel 被 delete 而 handleEvent 仍在用，造成 UAF
// （ASan 已确认：EPOLLIN|EPOLLOUT 同时就绪时必现）。
// queueInLoop 捕获 self 保活，等 handleEvent 安全返回后才真正关闭。
inline void HttpConnection::handleClose() {
    loop_->assertInLoopThread();
    if (closing_) return;
    closing_ = true;
    auto self = shared_from_this();
    loop_->queueInLoop([this, self]() {
        channel_->remove();
        if (closeCallback_) closeCallback_(self);
    });
}

// 读到 EAGAIN 为止；攒入 inBuf_ 后按 \r\n\r\n 拆 HTTP 请求头。
// wrk2 默认 GET 无 body，找到空行即一条完整请求；用 while 循环兼容粘包。
// 热路径零日志：任何 printf 都会破坏延迟数据。
inline void HttpConnection::handleRead() {
    loop_->assertInLoopThread();
    char buf[8192];

    while (true) {
        ssize_t n = recv(channel_->fd(), buf, sizeof(buf), 0);
        if (n > 0) {
            inBuf_.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n == 0) { handleClose(); return; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        handleClose();
        return;
    }

    const std::string kSep = "\r\n\r\n";
    while (true) {
        size_t sep = inBuf_.find(kSep);
        if (sep == std::string::npos) break;          // 半包：等下次数据

        // 请求头第一行形如 "GET /4096 HTTP/1.1"
        size_t lineEnd = inBuf_.find("\r\n");
        if (lineEnd == std::string::npos || lineEnd > sep) { handleClose(); return; }
        std::string requestLine = inBuf_.substr(0, lineEnd);

        size_t sp1 = requestLine.find(' ');
        size_t sp2 = requestLine.find(' ', sp1 == std::string::npos ? 0 : sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) { handleClose(); return; }
        std::string method = requestLine.substr(0, sp1);
        std::string path = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);

        size_t consumed = sep + kSep.size();
        inBuf_.erase(0, consumed);                    // 消费这条请求头

        // 业务逻辑由服务器注入；未设回调时回空 body
        std::string body = requestCallback_ ? requestCallback_(method, path) : std::string();

        // Content-Length 必须精确，否则 wrk2 会错判响应边界，延迟数据作废。
        // HTTP/1.1 默认 keep-alive，不写 Connection: close。
        std::string resp = "HTTP/1.1 200 OK\r\n"
                           "Content-Type: text/plain\r\n"
                           "Content-Length: " + std::to_string(body.size()) + "\r\n"
                           "\r\n" + body;
        send(resp);                                   // 投递到本 loop，outBuf_ 排队
    }
}

// 尽量把 outBuf 写完；写空就取消 EPOLLOUT，避免 fd 几乎总可写导致
// epoll_wait 空转（阶段三已验证的坑）。MSG_NOSIGNAL 避免对端关闭时
// 触发 SIGPIPE 终止进程——比全局 signal(SIGPIPE, SIG_IGN) 更局部。
inline void HttpConnection::handleWrite() {
    loop_->assertInLoopThread();

    while (!outBuf_.empty()) {
        // 用 ::send 避开成员函数 send 的名字遮蔽
        ssize_t n = ::send(channel_->fd(), outBuf_.data(), outBuf_.size(), MSG_NOSIGNAL);
        if (n > 0) {
            outBuf_.erase(0, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        handleClose();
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
