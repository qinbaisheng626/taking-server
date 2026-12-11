# 集群聊天服务器 · 分阶段学习项目

从零手写网络服务器，按「每线程管理连接 → 非阻塞 IO → IO 多路复用 → 事件驱动 → 引入 muduo → 聊天业务 → 集群化」的路线逐阶段演进。每个阶段都是可独立编译、可独立压测的完整程序，后一阶段针对前一阶段的痛点而来。

## 快速开始

```bash
./build.sh                              # 一键编译，产物在 bin/
./bin/rs 8082 &                         # 启动阶段四服务器
./bin/cs -c 100 127.0.0.1 8082 10 $!    # 压测（$! 是服务器 PID，用于监控资源）
```

想知道怎么测、测什么、如何避免单机失真，看 [docs/TESTING.md](docs/TESTING.md)。

## 阅读路线

按阶段顺序读，每个阶段目录里就是那一阶段的全部源码：

| 阶段 | 目录 | 核心内容 | 解决的痛点 |
|---|---|---|---|
| 一 | [stage1_thread_per](stage1_thread_per/) | 每连接一线程阻塞回显 | 建立基线，理解连接与线程 |
| 二 | [stage2_nonblock](stage2_nonblock/) | 非阻塞 IO + 长度前缀分帧 | 线程随连接暴涨；解决半包/粘包 |
| 三 | [stage3_epoll](stage3_epoll/) | epoll IO 多路复用 | 阶段二忙等轮询 CPU 100% |
| 四 | [stage4_reactor](stage4_reactor/) | Channel/Poller/EventLoop/TcpConnection，one loop per thread | 单 Reactor 单线程，多核只用一个核 |

跨阶段的共享协议在 [include/protocol.hpp](include/protocol.hpp)（帧格式 `[4B len][2B cmd][4B seq][body]`，为阶段六业务扩展预留）。
压测客户端在 [tests/client_stress.cpp](tests/client_stress.cpp)。

**建议顺序**：先读阶段一～三的单个 `.cpp`（短、直观），再读阶段四的六个文件（抽象多，配合下面两份文档）。

## 文档导航

- **[docs/TESTING.md](docs/TESTING.md)** — 如何编译、如何压测、看哪些指标、单机失真的成因与跨机/绑核方案、专业工具的正确定位。想动手测先看这个；要复现某个具体问题（忙等 / p99 长尾 / UAF / 单机失真 / 容量拐点），直接跳第 7 节「问题复现命令清单」。
- **[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)** — 每个阶段改了什么、**为什么这样做**、验证数据，含阶段四设计详解与架构一页纸回顾。想知道设计取舍看这个。
- **CODEBUDDY.md** — 会话交接文档：项目约定、Git 提交规则、阶段进度与待办。

## 目录结构

```
tak/
├── README.md                 # 本文件，阅读入口
├── CODEBUDDY.md              # 会话交接：约定/Git 规则/进度
├── build.sh                  # 一键编译全部阶段 → bin/
├── include/
│   └── protocol.hpp          # 跨阶段共享协议（阶段四引入，阶段六扩展）
├── stage1_thread_per/        # 阶段一源码
├── stage2_nonblock/          # 阶段二源码
├── stage3_epoll/             # 阶段三源码
├── stage4_reactor/           # 阶段四源码 + 内部头文件
├── tests/
│   └── client_stress.cpp     # 压测客户端
├── docs/
│   ├── TESTING.md            # 测试指南
│   └── DEVELOPMENT.md        # 开发记录与决策依据
└── bin/                      # 编译产物（gitignore）
```

## 当前进度

- [x] 阶段一～四：回显服务器演进完成，阶段四为事件驱动 one loop per thread。
- [ ] 阶段五：引入 muduo 库重写网络层。
- [ ] 阶段六：聊天业务（注册/登录、私聊、群聊、好友、离线消息）。
- [ ] 阶段七：集群化（多节点 + nginx TCP 负载均衡 + Redis + MySQL）。

## 约定

- 一次只做一件事；需求大时拆阶段，逐阶段提交。
- 采用 Conventional Commits，文档更新与代码改动分开提交，每个 commit 可编译验证。
- 详细规则见 [CODEBUDDY.md](CODEBUDDY.md)。
