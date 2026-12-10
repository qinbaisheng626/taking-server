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

#include <cstddef>
#include <cstdint>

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

}  // namespace chatproto
