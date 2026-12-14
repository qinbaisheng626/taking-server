// reactor_server.cpp —— 阶段四：事件驱动回显服务器（one loop per thread）
//
// 编译: g++ reactor_server.cpp -o rs -std=c++11 -lpthread
// 运行: ./rs [port]        （默认 8082）
// 协议: [4B len][2B cmd][4B seq][body]，见 protocol.hpp
//   阶段四所有 cmd 都回显；阶段六注册 handler 即可接入真实业务。
//
// 线程模型：主线程跑 mainLoop + Acceptor，N 个 IO 线程各跑一个 EventLoop。
//   accept 得到的 fd 轮询分配给 IO loop，连接生命周期内固定在一个线程，
//   因此连接状态无需加锁。

#include <pthread.h>
#include <sched.h>

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "acceptor.hpp"
#include "eventloop.hpp"
#include "protocol.hpp"
#include "tcp_connection.hpp"

// 把当前线程绑定到指定核：Linux 调度器不会自动把多个 IO 线程均匀铺开，
// 实测 8 个线程会挤在少数几个核上。绑核后线程固定，避免扎堆和迁移导致
// 的缓存失效。线程数是核数的 2 倍，故每核分到 2 个线程（i % ncores）。
static void bindCurrentThreadToCore(int core) {
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core, &cpuset);
    pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);
}

class Server {
public:
    Server(EventLoop* mainLoop, int port)
        : mainLoop_(mainLoop), acceptor_(mainLoop, port) {
        acceptor_.setNewConnectionCallback(
            [this](int fd) { onNewConnection(fd); });
    }

    void start() {
        startIoThreads();
        // 主线程只跑 Acceptor，不处理业务
        mainLoop_->Run();
    }

private:
    // EventLoop 必须在所属线程构造（构造函数记录线程 id），
    // 所以不能在 Server 构造时于主线程创建，而要放进各 IO 线程里建。
    void startIoThreads();
    void onNewConnection(int fd);  // 下一步实现分发

    EventLoop* mainLoop_;
    Acceptor acceptor_;
    std::vector<std::unique_ptr<EventLoop>> loops_;
    std::vector<std::thread> threads_;
    size_t next_ = 0;
    chatproto::Dispatcher dispatcher_;

    // 仅在建连/断开时加锁，收发数据的热路径仍是无锁的
    std::mutex connMutex_;
    std::unordered_map<int, std::shared_ptr<TcpConnection>> connections_;
};

inline void Server::startIoThreads() {
    // IO 线程数取核心数的 2 倍：IO 线程阻塞在 epoll_wait，几乎不占 CPU，
    // 多开一些可让某线程偶发阻塞（如页错误、调度延迟）时不影响整体吞吐；
    // 但线程过多会增加上下文切换与每线程栈内存，故设 64 上限。
    size_t ncores = std::thread::hardware_concurrency();
    if (ncores == 0) ncores = 4;
    size_t n = ncores * 2;
    if (n > 64) n = 64;

    std::mutex mu;
    std::condition_variable cv;
    size_t ready = 0;

    for (size_t i = 0; i < n; ++i) {
        threads_.emplace_back([&, i]() {
            // 绑核必须在线程刚启动、构造 EventLoop 之前完成
            bindCurrentThreadToCore(static_cast<int>(i % ncores));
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

    // 等所有 IO loop 构造完成并开始运行，再让主线程 accept
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return ready == n; });
    printf("启动 %zu 个 IO 线程\n", n);
}

// accept 在 mainLoop 线程发生，但 fd 与缓冲区必须在目标 IO 线程里创建，
// 这样连接后续的所有操作都在同一线程，无需加锁。用 runInLoop 投递。
inline void Server::onNewConnection(int fd) {
    if (loops_.empty()) { close(fd); return; }

    EventLoop* ioLoop = loops_[next_++ % loops_.size()].get();
    ioLoop->runInLoop([this, ioLoop, fd]() {
        auto conn = std::make_shared<TcpConnection>(ioLoop, fd);

        conn->setMessageCallback(
            [this](const std::shared_ptr<TcpConnection>& c,
                   const chatproto::Message& msg) {
                // 阶段四所有 cmd 都回显；阶段六注册 handler 后由此分发
                c->send(dispatcher_.dispatch(msg));
            });
        conn->setCloseCallback(
            [this](const std::shared_ptr<TcpConnection>& c) {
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
    int port = (argc > 1) ? atoi(argv[1]) : 8082;
    EventLoop mainLoop;
    Server server(&mainLoop, port);

    printf("事件驱动服务器监听端口 %d ...\n", port);
    server.start();
    return 0;
}
