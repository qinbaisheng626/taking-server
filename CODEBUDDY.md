# CODEBUDDY.md — 项目会话交接文档

本文件用于在多次会话之间交接上下文。新的会话开始时应先阅读本文件，了解项目现状、约定和待办事项，再开展工作。结束会话前应更新本文件，记录本次进展和下一步计划。

---

## 项目概览

- 项目目录：`/home/liuguanyi/桌面/tak`
- 当前状态：阶段四（事件驱动 one loop per thread）已完成，准备进入阶段五（引入 muduo 库）
- 项目目标：集群聊天服务器。按「每线程管理连接 → 非阻塞 IO → IO 多路复用 → 事件驱动 → 引入 muduo → 聊天业务 → 集群化」的路线，逐步整合所学知识。
- 目录结构：按阶段分目录——`stage1_thread_per/`、`stage2_nonblock/`、`stage3_epoll/`、`stage4_reactor/`；共享协议在 `include/protocol.hpp`，压测客户端在 `tests/client_stress.cpp`，文档在 `docs/`，编译产物在 `bin/`（gitignore）。入口文档为 `README.md`。
- 编译与测试：从根目录 `./build.sh` 一键编译全部产物到 `bin/`；如何测试见 `docs/TESTING.md`。

---

## 通用工作约定

1. **一次只做一件事**：每次会话/每轮操作聚焦一个明确的任务，完成后再开始下一个。
2. **需求分阶段**：当需求较大时，先拆分为若干阶段，并与用户确认阶段划分，再逐阶段实施。
3. **及时交接**：每完成一个有意义的节点，更新本文件的「当前状态」与「待办事项」。
4. **记录决策依据**：每完成一个阶段，在 `docs/DEVELOPMENT.md` 中写明该阶段的**重要改动**及**为什么这样做**（要解决的问题、设计取舍、验证数据）；该文档更新与代码改动分开提交。

---

## Git 提交规则（强制）

### 1. 一次提交只做一件事
- 每个 commit 只包含一个逻辑上独立的变更。
- 不相关的修改不得混在同一个提交里；发现混在一起时应拆分提交。

### 2. 写好 Commit Message
采用 Conventional Commits 规范：

```
<type>(<scope>): <简短描述>

[可选正文：说明「为什么」改，而非「改了什么」]

[可选脚注：关联 issue / 破坏性变更说明]
```

- `type` 取值：
  - `feat`：新功能
  - `fix`：修复缺陷
  - `docs`：文档变更
  - `refactor`：重构（不改功能）
  - `test`：测试相关
  - `chore`：构建/工具/配置等杂项
  - `style`：格式调整（不影响逻辑）
- `scope`（可选）：影响的模块或范围。
- 简短描述：祈使句、简明扼要、不超过 50 字，结尾不加句号。

示例：
```
docs: 新增项目会话交接文档与 Git 提交规则
feat: 初始化用户认证模块
```

### 3. 分阶段需求必须细化提交
- 当用户需求被拆分为多个阶段时，**每个阶段单独提交一次**。
- 若一个阶段内部仍可拆成多个独立步骤，应进一步细化为多次提交，保证每个提交可独立审查、可回滚。
- 提交的粒度以「一个清晰的变更目的」为准，不以代码量多少为准。
- 阶段之间不得合并提交；完成一个阶段后先提交，再进入下一阶段。

### 4. 关键改动必须提交
- 每写完一处关键代码改动（新增功能、修复缺陷、重构、测试工具增强等），**立即提交，不要积压**。
- 提交前应编译/测试通过，确保每个 commit 都处于可用状态。
- 目的是让每个阶段都有可回退的版本节点，便于对比与排查。

---

## 阶段规划（用户已确认，逐阶段提交）

| 阶段 | 内容 | 状态 |
|---|---|---|
| 一 | thread-per-connection 回显服务器 | 已完成（`stage1_thread_per/thread_per.cpp`） |
| 二 | 非阻塞 IO + 长度前缀分帧 | 已完成（`stage2_nonblock/nonblock_server.cpp`） |
| 三 | IO 多路复用：epoll | 已完成（`stage3_epoll/epoll_server.cpp`） |
| 四 | 事件驱动：Channel / EventLoop / Poller / TcpConnection，one loop per thread | 已完成（`stage4_reactor/reactor_server.cpp`） |
| 五 | 引入 muduo 库重写网络层 | 待开始 |
| 六 | 聊天业务：注册/登录、私聊、群聊、好友、离线消息 + 协议设计 | 待开始 |
| 七 | 集群化：多节点 + nginx TCP 负载均衡 + Redis + MySQL | 待开始 |

测试工具有两套：
- `tests/client_stress.cpp`（`bin/cs`）随阶段演进：支持原始（无选项）/ legacy 分帧（`-f`）/ 聊天协议（`-c`，`[len][cmd][seq][body]`）三种模式，记录资源占用与回显延迟（min/avg/p50/p99/max）。
- `tests/bench.sh` + `bin/http_echo` + wrk2：交互式压测，手动输入连接数（单个/多个/范围），饱和速率测各连接数的 QPS 拐点；首个参数可传服务端 IP 做跨设备压测。**后续各阶段的性能验证统一用这套**（`./tests/bench.sh [IP] 10 50 100`），跨设备数据才可信。

## 当前状态

- [x] Git 仓库已初始化，`CODEBUDDY.md` 已建立。
- [x] 阶段一：每线程一连接回显服务器。
- [x] 阶段二：非阻塞 IO + 分帧，测试客户端支持 `-f` 与延迟统计。
- [x] 阶段三：epoll IO 多路复用（CPU 忙等 → 空闲接近 0%）。
- [x] 阶段四：事件驱动框架（Channel/Poller/EventLoop/TcpConnection/Acceptor）+ one loop per thread + 聊天协议雏形，19 个可编译 commit。
- [x] 目录重组：按阶段分目录、协议独立到 `include/`、产物归 `bin/`；新增 `README.md` 与 `docs/TESTING.md`，全部路径引用已同步更新。
- [x] HTTP 压测接口：并存新增 `tests/http_echo_server.cpp` + `http_connection.hpp`（复用 reactor 四组件，不动阶段四），产物 `bin/http_echo`；用 wrk2 完成压测并交叉验证 p99 来源。
- [x] 阶段四 UAF 修复：`TcpConnection::handleClose` 改为 `queueInLoop` 延迟关闭 + `closing_` 防重入（commit `f52231b` / `3b28c70`）；ASan 版 300 并发 12 秒 23 万次回显 0 失败、无报错。

## 待办事项

1. ~~初始化 Git 仓库并提交交接文档。~~（已完成）
2. ~~明确项目目标并拆分阶段。~~（已完成）
3. ~~阶段三：实现 epoll 服务器，对比阶段二的 CPU 忙等问题。~~（已完成）
4. ~~阶段四：事件驱动 one loop per thread + 聊天协议雏形。~~（已完成）
5. 阶段五：引入 muduo 库重写网络层；后续阶段六～七按规划推进，每阶段单独提交。
6. 待分析（结论已修正）：阶段四 p99 从 16ms 升到 34ms，原怀疑 `cs` 的全局 mutex 污染测量；但 wrk2 压 HTTP 服务器得 p99≈33ms，与 cs 接近，说明长尾更可能来自事件驱动框架/调度，而非测量工具。继续用绑核/跨机验证。
7. ~~阶段四 UAF 段错误：HTTP 版（commit 538ba75）与二进制版 `TcpConnection`（commit f52231b + 3b28c70）均已用延迟关闭修复。~~（已完成）

## 已确认的决定

- 采用 CODEBUDDY.md 作为会话交接文档。
- 采用 Conventional Commits 规范，一次提交只做一件事，分阶段需求逐阶段细化提交。
- 关键代码改动必须立即提交以版本化管理。
- 用 `docs/DEVELOPMENT.md` 按阶段记录重要改动与决策依据；用 `docs/TESTING.md` 记录如何测试与度量。
- 项目为集群聊天服务器，按上述 7 阶段路线推进。
- 阶段四起采用细粒度提交：每个文件拆多个 commit，每步写明「为什么这样设计 / 好处是什么」，并保证每个 commit 都能编译验证（头文件用 `-fsyntax-only`，主程序用完整 `g++`）。
- 后续阶段（五～七）都在当前项目目录推进，不另起新项目；性能验证统一用 `tests/bench.sh` + `bin/http_echo` + wrk2，优先跨设备测试以避免单机抢核失真。
