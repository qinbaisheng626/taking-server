// eventloop.hpp —— EventLoop：one loop per thread（阶段四）
//
// 为什么每个线程一个 EventLoop：阶段三单线程里业务计算会阻塞所有连接。
// 把连接绑定到固定 IO 线程后，慢业务只影响本线程的连接，不阻塞 accept，
// 也利用了多核。
//
// 约定：EventLoop 必须在它所属线程里构造（构造函数记录线程 id），
// 之后所有对该 loop 的操作都应通过 runInLoop 投递到这个线程。
//
// 本步只定骨架与线程归属；事件循环和跨线程唤醒分后续两步补齐。

#pragma once

#include <cassert>
#include <functional>
#include <thread>
#include <vector>

#include "poller.hpp"

class EventLoop {
public:
    EventLoop()
        : threadId_(std::this_thread::get_id()), running_(false) {}

    ~EventLoop() = default;

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    void Run();
    void Stop();

    bool isInLoopThread() const {
        return std::this_thread::get_id() == threadId_;
    }
    void assertInLoopThread() const { assert(isInLoopThread()); }

    void updateChannel(Channel* channel) { poller_.updateChannel(channel); }
    void removeChannel(Channel* channel) { poller_.removeChannel(channel); }

private:
    void loop();

    Poller poller_;
    std::thread::id threadId_;
    bool running_;
    Poller::ChannelList activeChannels_;
};

inline void EventLoop::Run() {
    assertInLoopThread();
    running_ = true;
    loop();
    running_ = false;
}

inline void EventLoop::loop() {
    while (running_) {
        activeChannels_.clear();
        // 阻塞等待事件，空闲时线程休眠——阶段三 epoll 的 CPU 优势保留
        poller_.poll(-1, &activeChannels_);
        for (Channel* channel : activeChannels_) {
            channel->handleEvent();
        }
    }
}
