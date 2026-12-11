// protocol.hpp —— 聊天协议雏形（阶段四）
//
// 帧格式: [4B len(BE)] [2B cmd(BE)] [4B seq(BE)] [body]
//   len = 6 + body.size()   即 cmd + seq + body 的字节数
//   外层 4 字节长度与阶段三一致，便于对比压测；cmd/seq 为阶段六铺路。
//
// 为什么把协议单独成文件：阶段六要实现注册/登录/私聊/群聊等业务，
// 消息类型会不断增多。把 cmd 与帧结构集中在这里，连接层只负责收发帧，
// 新增消息类型时无需改动网络框架——这是「协议与传输解耦」的边界。

#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <utility>

namespace chatproto {

// 消息类型：阶段四只实现 ECHO，其余为阶段六预留
enum class Cmd : uint16_t {
    kEcho        = 0,
    kRegister    = 1,
    kLogin       = 2,
    kPrivateChat = 3,
    kGroupChat   = 4,
    kFriendAdd   = 5,
    kOfflineMsg  = 6,
};

// 各字段字节数，编解码时统一从这里取，避免魔法数字散落
constexpr size_t kLenSize    = 4;
constexpr size_t kCmdSize    = 2;
constexpr size_t kSeqSize    = 4;
constexpr size_t kHeaderSize = kLenSize + kCmdSize + kSeqSize;  // 10 字节
constexpr size_t kMaxBodySize = 65536;

// 一条已解帧的完整消息
struct Message {
    Cmd cmd = Cmd::kEcho;
    uint32_t seq = 0;
    std::string body;
};

// 编码：生成完整线上帧（含 4 字节长度前缀）
// 为什么要网络字节序：跨设备压测时两端可能字节序不同，统一大端才能互通
inline std::string encode(Cmd cmd, uint32_t seq, const std::string& body) {
    const uint32_t payloadLen = (uint32_t)(kCmdSize + kSeqSize + body.size());
    std::string wire(kLenSize + payloadLen, '\0');
    char* p = &wire[0];

    uint32_t netLen = htonl(payloadLen);
    memcpy(p, &netLen, kLenSize);
    p += kLenSize;

    uint16_t netCmd = htons(static_cast<uint16_t>(cmd));
    memcpy(p, &netCmd, kCmdSize);
    p += kCmdSize;

    uint32_t netSeq = htonl(seq);
    memcpy(p, &netSeq, kSeqSize);
    p += kSeqSize;

    if (!body.empty()) memcpy(p, body.data(), body.size());
    return wire;
}

// 解码：输入是已去掉 4 字节长度前缀的部分（cmd + seq + body）
inline bool decode(const char* data, size_t len, Message* out) {
    if (len < kCmdSize + kSeqSize) return false;

    uint16_t netCmd = 0;
    uint32_t netSeq = 0;
    memcpy(&netCmd, data, kCmdSize);
    memcpy(&netSeq, data + kCmdSize, kSeqSize);

    out->cmd = static_cast<Cmd>(ntohs(netCmd));
    out->seq = ntohl(netSeq);
    out->body.assign(data + kCmdSize + kSeqSize, len - kCmdSize - kSeqSize);
    return true;
}

// Dispatcher：cmd → handler 的注册表
// 为什么用注册表而不是 if-else：阶段六每加一种业务只注册一个 handler，
// 框架骨架（连接、分帧、线程模型）完全不用动。
class Dispatcher {
public:
    // handler 返回响应 body；seq 透传用于异步响应匹配
    using Handler = std::function<std::string(uint32_t seq, const std::string& body)>;

    void registerHandler(Cmd cmd, Handler handler) {
        handlers_[cmd] = std::move(handler);
    }

    // 返回已编码的响应帧。未注册的 cmd 一律原样回显——阶段四所有业务
    // 都是回显，阶段六只需注册真正的 handler 覆盖这个默认行为。
    std::string dispatch(const Message& msg) const {
        auto it = handlers_.find(msg.cmd);
        if (it != handlers_.end()) {
            return encode(msg.cmd, msg.seq, it->second(msg.seq, msg.body));
        }
        return encode(msg.cmd, msg.seq, msg.body);
    }

private:
    std::map<Cmd, Handler> handlers_;
};

}  // namespace chatproto
