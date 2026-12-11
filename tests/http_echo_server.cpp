// http_echo_server.cpp —— HTTP 回显服务器（压测工具，用 wrk2 压测）
//
// 编译: g++ tests/http_echo_server.cpp -o bin/http_echo -std=c++11 -lpthread -I stage4_reactor
// 运行: ./bin/http_echo [port]      （默认 8083）
// 路由: GET /        → 固定小 body "ok"，测纯协议开销
//       GET /<n>     → 返回 n 字节 body，测不同 body 大小下的协议开销收敛点
//
// 为什么另起一个服务器而不是给 rs 加 HTTP：复用 stage4 的 Channel/Poller/
// EventLoop/Acceptor 四个协议无关组件，但不动已验证的 TcpConnection 与
// 二进制协议服务器。HTTP 是文本协议，解析逻辑隔离在 http_connection.hpp。
//
// 线程模型同阶段四：主线程跑 Acceptor，N 个 IO 线程各跑一个 EventLoop，
// fd 轮询分发，连接生命周期内固定在一个线程。

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "acceptor.hpp"
#include "eventloop.hpp"
#include "http_connection.hpp"

class HttpServer {
public:
    HttpServer(EventLoop* mainLoop, int port)
        : mainLoop_(mainLoop), acceptor_(mainLoop, port) {
        acceptor_.setNewConnectionCallback(
            [this](int fd) { onNewConnection(fd); });
    }

    void start() {
        startIoThreads();
        mainLoop_->Run();
    }

private:
    void startIoThreads();
    void onNewConnection(int fd);

    // 路由业务：GET / → "ok"，GET /<n> → n 字节。连接类只管解析与格式化。
    std::string route(const std::string& method, const std::string& path) {
        if (method != "GET") return "bad method";
        if (path == "/" || path.empty()) return "ok";
        std::string num = path.substr(1);
        char* end = nullptr;
        long n = strtol(num.c_str(), &end, 10);
        if (*end != '\0' || n < 0 || n > 1024 * 1024) return "bad path";
        return std::string(static_cast<size_t>(n), 'x');
    }

    EventLoop* mainLoop_;
    Acceptor acceptor_;
    std::vector<std::unique_ptr<EventLoop>> loops_;
    std::vector<std::thread> threads_;
    size_t next_ = 0;

    std::mutex connMutex_;
    std::unordered_map<int, std::shared_ptr<HttpConnection>> connections_;
};

inline void HttpServer::startIoThreads() {
    size_t n = std::thread::hardware_concurrency();
    if (n == 0) n = 4;
    if (n > 8) n = 8;

    std::mutex mu;
    std::condition_variable cv;
    size_t ready = 0;

    for (size_t i = 0; i < n; ++i) {
        threads_.emplace_back([&, i]() {
            std::unique_ptr<EventLoop> loop(new EventLoop());  // 本线程构造
            EventLoop* p = loop.get();
            {
                std::lock_guard<std::mutex> lock(mu);
                loops_.push_back(std::move(loop));
                ++ready;
            }
            cv.notify_all();
            p->Run();
        });
    }

    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return ready == n; });
    printf("启动 %zu 个 IO 线程\n", n);
}

// accept 在 mainLoop 线程发生，连接对象必须在目标 IO 线程里创建，
// 用 runInLoop 投递，后续所有操作都在同一线程、无需加锁。
inline void HttpServer::onNewConnection(int fd) {
    if (loops_.empty()) { close(fd); return; }

    EventLoop* ioLoop = loops_[next_++ % loops_.size()].get();
    ioLoop->runInLoop([this, ioLoop, fd]() {
        auto conn = std::make_shared<HttpConnection>(ioLoop, fd);

        // 注入路由：连接类收到完整请求后回调这里拿 body
        conn->setRequestCallback(
            [this](const std::string& method, const std::string& path) {
                return route(method, path);
            });
        conn->setCloseCallback(
            [this](const std::shared_ptr<HttpConnection>& c) {
                std::lock_guard<std::mutex> lock(connMutex_);
                connections_.erase(c->fd());
            });

        {
            std::lock_guard<std::mutex> lock(connMutex_);
            connections_[fd] = conn;
        }
        conn->start();
    });
}

int main(int argc, char* argv[]) {
    int port = (argc > 1) ? atoi(argv[1]) : 8083;
    EventLoop mainLoop;
    HttpServer server(&mainLoop, port);

    printf("HTTP 回显服务器监听端口 %d ...\n", port);
    server.start();
    return 0;
}
