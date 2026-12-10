// poller.hpp —— Poller：独立的 epoll 封装（阶段四）
//
// 为什么单独抽象 Poller：阶段三把 epoll 调用和事件循环混在 main 里。
// 拆开后 EventLoop 只负责「何时循环、任务怎么投递」，Poller 只负责
// 「哪些 fd 就绪」。换 IO 多路复用实现时只改这一个文件。
//
// 本步只固定接口与 epoll 实例，下一步补全实现——接口先定下来，
// EventLoop 就能按它编写，不必等实现完成。

#pragma once

#include <sys/epoll.h>
#include <unistd.h>

#include <unordered_map>
#include <vector>

#include "channel.hpp"

class Poller {
public:
    using ChannelList = std::vector<Channel*>;

    Poller() : epfd_(epoll_create1(EPOLL_CLOEXEC)) {}
    ~Poller() { if (epfd_ >= 0) close(epfd_); }

    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    void poll(int timeoutMs, ChannelList* activeChannels);
    void updateChannel(Channel* channel);
    void removeChannel(Channel* channel);

private:
    int epfd_;
    // fd → Channel：判断 ADD 还是 MOD，并防止重复注册
    std::unordered_map<int, Channel*> channels_;
};

inline void Poller::updateChannel(Channel* channel) {
    struct epoll_event ev;
    ev.events = channel->events();
    // 直接存 Channel 指针：事件返回时 O(1) 找回对象，省去 fd→Channel 查找
    ev.data.ptr = channel;

    auto it = channels_.find(channel->fd());
    if (it == channels_.end()) {
        channels_[channel->fd()] = channel;
        epoll_ctl(epfd_, EPOLL_CTL_ADD, channel->fd(), &ev);
    } else {
        epoll_ctl(epfd_, EPOLL_CTL_MOD, channel->fd(), &ev);
    }
}

inline void Poller::removeChannel(Channel* channel) {
    channels_.erase(channel->fd());
    epoll_ctl(epfd_, EPOLL_CTL_DEL, channel->fd(), nullptr);
}

inline void Poller::poll(int timeoutMs, ChannelList* activeChannels) {
    epoll_event events[1024];
    int n = epoll_wait(epfd_, events, 1024, timeoutMs);
    for (int i = 0; i < n; ++i) {
        Channel* channel = static_cast<Channel*>(events[i].data.ptr);
        channel->setRevents(events[i].events);
        activeChannels->push_back(channel);
    }
}
