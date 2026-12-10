// eventloop.hpp —— EventLoop：one loop per thread（阶段四）
//
// 为什么每个线程一个 EventLoop：阶段三单线程里业务计算会阻塞所有连接。
// 把连接绑定到固定 IO 线程后，慢业务只影响本线程的连接，不阻塞 accept，
// 也利用了多核。
//
// 约定：EventLoop 必须在它所属线程里构造（构造函数记录线程 id），
// 之后所有对该 loop 的操作都应通过 runInLoop 投递到这个线程。
//
// 跨线程机制：loop 阻塞在 epoll_wait(-1)，主线程靠 eventfd 唤醒它，
// 把任务放进队列后由目标线程自己执行——因此连接对象无需加锁。

#pragma once

#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "channel.hpp"
#include "poller.hpp"

class EventLoop {
public:
    EventLoop()
        : threadId_(std::this_thread::get_id()),
          running_(false),
          wakeupFd_(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
        wakeupChannel_.reset(new Channel(wakeupFd_));
        registerChannel(wakeupChannel_.get());
        wakeupChannel_->setReadCallback([this]() { handleWakeup(); });
        wakeupChannel_->enableRead();
        wakeupChannel_->update();
    }

    ~EventLoop() {
        if (wakeupFd_ >= 0) close(wakeupFd_);
    }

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

    // 给 Channel 注入 update/remove：让 Channel 不必认识 EventLoop
    void registerChannel(Channel* channel) {
        channel->setUpdateCallback(
            [this](Channel* ch) { poller_.updateChannel(ch); });
        channel->setRemoveCallback(
            [this](Channel* ch) { poller_.removeChannel(ch); });
    }

    // 同线程立即执行；跨线程入队 + 唤醒，任务总在目标线程执行
    void runInLoop(std::function<void()> cb) {
        if (isInLoopThread()) {
            cb();
        } else {
            queueInLoop(std::move(cb));
        }
    }

    void queueInLoop(std::function<void()> cb) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pendingTasks_.push_back(std::move(cb));
        }
        wakeup();
    }

private:
    void loop();
    void wakeup();
    void handleWakeup();
    void doPendingTasks();

    Poller poller_;
    std::thread::id threadId_;
    std::atomic<bool> running_;
    int wakeupFd_;
    std::unique_ptr<Channel> wakeupChannel_;

    std::vector<std::function<void()>> pendingTasks_;
    std::mutex mutex_;
    Poller::ChannelList activeChannels_;
};

inline void EventLoop::Run() {
    assertInLoopThread();
    running_ = true;
    loop();
    running_ = false;
}

inline void EventLoop::Stop() {
    running_ = false;
    wakeup();  // 唤醒阻塞在 epoll_wait 的循环，让它检查 running_
}

inline void EventLoop::wakeup() {
    uint64_t one = 1;
    ssize_t n = write(wakeupFd_, &one, sizeof(one));
    (void)n;
}

inline void EventLoop::handleWakeup() {
    uint64_t one = 0;
    ssize_t n = read(wakeupFd_, &one, sizeof(one));
    (void)n;
}

inline void EventLoop::doPendingTasks() {
    std::vector<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // swap 出队列再执行：回调时不必持锁，避免死锁与长临界区
        tasks.swap(pendingTasks_);
    }
    for (auto& task : tasks) task();
}

inline void EventLoop::loop() {
    while (running_) {
        activeChannels_.clear();
        // 阻塞等待事件，空闲时线程休眠——阶段三 epoll 的 CPU 优势保留
        poller_.poll(-1, &activeChannels_);
        for (Channel* channel : activeChannels_) {
            channel->handleEvent();
        }
        doPendingTasks();
    }
}
