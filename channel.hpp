// channel.hpp —— Channel：一个 fd 的「关注事件 + 回调」封装（阶段四）
//
// 为什么把它做成最小单元：Poller 只管 epoll，EventLoop 只管循环，
// TcpConnection 只管业务。Channel 是三者之间唯一的共同语言，
// 把 epoll 事件翻译成回调，让上层不接触裸 fd 与 epoll_event。

#pragma once

#include <sys/epoll.h>

#include <cstdint>
#include <functional>
#include <utility>

class Channel {
public:
    using EventCallback = std::function<void()>;
    using UpdateCallback = std::function<void(Channel*)>;

    explicit Channel(int fd, uint32_t events = 0)
        : fd_(fd), events_(events), revents_(0) {}

    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    int fd() const { return fd_; }
    uint32_t events() const { return events_; }
    uint32_t revents() const { return revents_; }
    void setRevents(uint32_t revents) { revents_ = revents; }

    void enableRead() { events_ |= EPOLLIN; }
    void enableWrite() { events_ |= EPOLLOUT; }
    void disableWrite() { events_ &= ~EPOLLOUT; }
    bool isReading() const { return (events_ & EPOLLIN) != 0; }

    void setReadCallback(EventCallback cb) { readCallback_ = std::move(cb); }
    void setWriteCallback(EventCallback cb) { writeCallback_ = std::move(cb); }
    void setCloseCallback(EventCallback cb) { closeCallback_ = std::move(cb); }
    void setErrorCallback(EventCallback cb) { errorCallback_ = std::move(cb); }

    // 由所属 EventLoop 注入，Channel 自身不调用 epoll、也不依赖 EventLoop
    // 的完整定义：这样 Channel 可独立编译、独立演进，保持「只有 Poller
    // 认识 epoll」这条边界。
    void setUpdateCallback(UpdateCallback cb) { updateCallback_ = std::move(cb); }
    void setRemoveCallback(UpdateCallback cb) { removeCallback_ = std::move(cb); }
    void update() { if (updateCallback_) updateCallback_(this); }
    void remove() { if (removeCallback_) removeCallback_(this); }

    // 按位分发就绪事件；连接保活由持有 Channel 的 TcpConnection 负责
    void handleEvent() {
        if (revents_ & EPOLLHUP) {
            if (closeCallback_) closeCallback_();
            return;
        }
        if (revents_ & EPOLLERR) {
            if (errorCallback_) errorCallback_();
            return;
        }
        if (revents_ & (EPOLLIN | EPOLLPRI | EPOLLRDHUP)) {
            if (readCallback_) readCallback_();
        }
        if (revents_ & EPOLLOUT) {
            if (writeCallback_) writeCallback_();
        }
    }

private:
    int fd_;
    uint32_t events_;   // 关注事件
    uint32_t revents_;  // 就绪事件（由 Poller 填入）

    EventCallback readCallback_;
    EventCallback writeCallback_;
    EventCallback closeCallback_;
    EventCallback errorCallback_;
    UpdateCallback updateCallback_;
    UpdateCallback removeCallback_;
};
