# DEVELOPMENT.md — 开发记录（改动与决策依据）

本文档按阶段记录**重要改动**及**为什么这样做**（要解决的问题、设计取舍、验证数据）。

与 `CODEBUDDY.md` 的分工：
- `CODEBUDDY.md`（根目录）：项目现状、约定、Git 规则、阶段进度。
- `docs/DEVELOPMENT.md`（本文档）：做了什么、为什么这么做、数据证明了什么。

**规则**：每完成一个阶段，必须更新本文档；该文档更新与代码改动分开提交。

---

## 阶段一：每连接一线程（`stage1_thread_per/thread_per.cpp`）

**目标**：建立可对比的基线，用最直观的模型理解「连接」与「线程」的关系。

### 重要改动与原因

1. **主循环只负责 `accept`，每个连接创建一个 pthread 处理，并 `pthread_detach`**
   - 为什么：模型最直观，一个连接对应一个执行流，业务逻辑写起来像串行程序，便于先跑通功能。
   - `detach` 而非 `join`：连接线程生命周期与主线程解耦，退出后由系统自动回收，主循环不必阻塞等待。

2. **连接线程用阻塞 `read` 循环，写时用循环处理部分写**
   - 为什么：阻塞 IO 下 `read` 没数据就休眠，不浪费 CPU；`write` 可能只写出一部分，必须循环直到全部写完，否则丢数据。

3. **监听 socket 设置 `SO_REUSEADDR`**
   - 为什么：服务重启时端口处于 `TIME_WAIT`，不设置会报 `Address already in use`。

### 验证数据
- 5 个客户端 → 服务端 6 个线程（主线程 + 5 个连接线程），CPU 约 0%，回显 25/25。

### 遗留问题
- 线程数随连接数线性增长，C10K 场景下调度与内存开销成为瓶颈。
- 每个连接线程都 `printf`，标准输出是全局锁，高并发下会产生锁竞争和日志风暴。

---

## 阶段二：非阻塞 IO + 长度前缀分帧（`stage2_nonblock/nonblock_server.cpp`）

**要解决的问题**：阶段一的线程随连接线性增长；同时理解「仅把 fd 设为非阻塞」是否足够。

### 重要改动与原因

1. **监听 fd 与连接 fd 全部设为 `O_NONBLOCK`**
   - 为什么：非阻塞 IO 是后续 IO 多路复用的基础。阻塞 IO 下一个 fd 没数据就会卡住整个执行流，无法在单线程内管理多个连接。

2. **单线程不断轮询所有连接：`recv` 读到 `EAGAIN` 为止，解帧，再非阻塞 `send`**
   - 为什么：这是**刻意保留的中间状态**——没有 `epoll/poll` 时，只能通过忙等轮询发现「哪个 fd 就绪」。保留它才能用数据证明「非阻塞 alone 不解决问题」，从而理解阶段三的必要性。
   - 副作用：空闲时 CPU 也接近 100%，见验证数据。

3. **引入 4 字节大端长度 + payload 的分帧协议，配 `inBuf` / `outBuf` 应用层缓冲区**
   - 为什么：TCP 是字节流，一次 `read` 可能读到半条消息、也可能读到多条粘在一起的消息。没有帧边界就无法正确区分消息。
   - `outBuf` 的原因：非阻塞 `send` 可能只写出一部分或返回 `EAGAIN`，未写完的数据必须缓存，等下次可写时继续发，不能直接丢弃。

4. **测试客户端增加 `-f` 分帧模式与延迟统计（min/avg/p50/p99/max）**
   - 为什么：阶段演进不能只看「功能对不对」，还要量化性能差异。只有成功率无法区分 CPU 忙等和资源高效利用。

### 验证数据
- 5 个客户端 / 5 秒：回显 25/25，服务端 **1 线程、CPU 97.9%~99.9%**，延迟 p50 0.238ms / p99 0.477ms。
- 原始模式回归阶段一服务器：9/9 成功，客户端两种模式兼容。

### 遗留问题
- **CPU 忙等**：无论有没有连接都在满负荷轮询，必须引入 IO 多路复用。

---

## 阶段三：epoll IO 多路复用（`stage3_epoll/epoll_server.cpp`）

**要解决的问题**：阶段二的忙等轮询浪费 CPU。

### 重要改动与原因

1. **用 `epoll_create1` + `epoll_wait(-1)` 阻塞等待事件**
   - 为什么：由内核告知「哪些 fd 就绪」，代替用户态逐个 fd 轮询。没有事件时线程休眠，CPU 不再空转——这是阶段二的直接解法。
   - `-1` 表示无限等待；`EINTR` 时重试，避免被信号打断后退出。

2. **采用水平触发（LT），但 fd 仍保持非阻塞**
   - 为什么：LT 下未处理完的数据会持续通知，逻辑更容错、不易漏事件，适合作为理解 Reactor 的基础。
   - 保持非阻塞是为了「读到 `EAGAIN` 为止」「写到 `EAGAIN` 为止」的惯用模式，避免单次事件处理不全。

3. **仅在 `outBuf` 非空时注册 `EPOLLOUT`，写完立即取消**
   - 为什么：如果一直监听可写事件，fd 几乎总是可写，会导致 `epoll_wait` 持续返回空转。按需注册才能既保证数据发完，又不浪费事件循环。

4. **用 `std::map<int, Conn>` 以 fd 为键管理连接状态**
   - 为什么：事件返回的是 fd，需要 O(log n) 找到对应的收发缓冲区；关闭时直接 `erase`，生命周期清晰。

5. **`signal(SIGPIPE, SIG_IGN)`**
   - 为什么：向已关闭的连接 `send` 会触发 `SIGPIPE`，默认动作是终止进程。服务端必须忽略该信号，靠 `send` 返回值处理错误。

### 验证数据

| 指标 | 阶段二（忙等） | 阶段三（epoll） |
|---|---|---|
| 服务端线程 | 1 | 1 |
| 服务端 CPU | 97.9%~99.9% | 0.00%~1.00% |
| 5 客户端回显 | 25/25 | 25/25 |
| 100 客户端回显 | — | 300/300 |

- 延迟：5 客户端 p50 0.381ms / p99 0.781ms；100 客户端 p50 0.368ms / p99 4.453ms。

### 遗留问题
- 单 Reactor 单线程，业务计算会阻塞整个事件循环；多核机器上也只用一个核。
  → 阶段四引入 one loop per thread 的事件驱动模型。

---

## 阶段四：事件驱动框架（`stage4_reactor/reactor_server.cpp`）

**要解决的问题**：阶段三单 Reactor 单线程，业务计算阻塞整个事件循环，多核机器只用一个核。

### 重要改动与原因

1. **拆出 Channel / Poller / EventLoop / TcpConnection / Acceptor 五个抽象**
   - `Channel`：一个 fd + 关注事件 + 回调，是三者共同语言；`update/remove` 由所属 EventLoop 注入回调转调，Channel 自身不认识 epoll。
   - `Poller`：独立封装 `epoll_create/ctl/wait`；`epoll_event.data` 直接存 `Channel*`，事件返回时 O(1) 找回对象。
   - `EventLoop`：每线程一个，持 Poller + eventfd + pendingTasks；`runInLoop` 同线程直执、跨线程入队唤醒；`doPendingTasks` 先 swap 出队列再执行，不持锁回调。
   - `TcpConnection`：持 Channel + inBuf/outBuf，`shared_ptr` 自保活；状态只在所属 loop 线程修改，因此无需加锁。
   - `Acceptor`：主线程只 accept，绑定 `INADDR_ANY` 保留局域网压测能力。
   - 为什么这样拆：阶段三把 epoll 调用、事件循环、业务混在 main 里，无法多线程复用。拆开后 EventLoop 可在多个线程各跑一份，Channel/Poller 不关心线程归属。

2. **EventLoop 必须在所属线程构造**
   - 构造函数记录 thread id，`Run()` 用断言校验；用条件变量等 8 个 IO loop 全部就绪后才让主线程 accept。
   - 为什么：若在主线程构造再交给 IO 线程跑，断言会失败；「线程归属」是全程无锁的前提。

3. **聊天协议雏形 `[4B len][2B cmd][4B seq][body]`**
   - `Dispatcher` 用 cmd→handler 注册表，未注册的 cmd 默认回显；阶段六只需注册 handler，网络框架不动。
   - 为什么注册表而非 if-else：业务增长不触碰传输层。`seq` 为阶段六异步响应匹配预留。
   - 不在服务端做「payload 首字节猜 legacy」的兼容判断——不可靠；对比压测分别启动旧 `bin/es`（配 `-f`）与新 `bin/rs`（配 `-c`）。

4. **细粒度提交：每个 commit 都可编译**
   - 头文件按依赖顺序提交，用 `g++ -fsyntax-only` 逐文件验证；同一文件分多步时保留自洽类骨架，最后一步补全。19 个 commit 全部可独立编译。

### 验证数据

| 指标 | 阶段三 `bin/es`（`-f`，100 客户端 / 5 秒） | 阶段四 `bin/rs`（`-c`，100 客户端 / 5 秒） |
|---|---|---|
| 回显成功 / 失败 | 125958 / 0 | 164108 / 0 |
| QPS | 23402 | 31508 |
| 延迟 p50 | 3.557ms | 0.473ms |
| 延迟 p99 | 16.225ms | 34.534ms |

- 多核验证：`bin/rs` 共 9 线程（1 主线程 + 8 IO 线程）；主线程 CPU 仅 2 jiffies，8 个 IO 线程各 136~196 jiffies——负载确实分摊到多核，而阶段三只有 1 个线程做事。
- QPS 提升约 35%，p50 降低约 87%；但 **p99 反而从 16ms 升到 34ms**，怀疑与 8 线程调度抖动 / 连接分布不均有关，留待后续阶段分析。

### 遗留问题
- 单个耗时 handler 仍会阻塞所属 IO loop 上的所有连接，只是范围从「全局」缩小到「本线程」。
- round-robin 静态分发，无动态负载均衡；无定时器与优雅退出。
- `Dispatcher::handlers_` 目前只读；阶段六动态注册 handler 时需加锁。
- 连接表 `connections_` 在建连/断开时加锁，收发热路径无锁——可接受但非全路径无锁。

---

## 阶段四设计详解：从裸 epoll 到四个抽象

上一节记的是「改了什么」，本节记「为什么这样拆」——把设计动机和关键机制展开，便于后续阶段沿用同一套思路。

### 1. 拆的起点：阶段三的 main 循环混了五件事

`stage3_epoll/epoll_server.cpp:141-194` 的 `while(true)` 同时做了：

1. `epoll_wait` 等事件；
2. 用 `if (fd == listen_fd)` 分辨新连接还是老连接；
3. 对 listen fd 循环 `accept`，塞进 `conns`；
4. 对连接 fd 调 `handleRead`（收、攒、解帧、生成回显）和 `handleWrite`（发、开关 EPOLLOUT）；
5. 维护 `map<int, Conn>` 的增删查。

这五件事强耦合在一个函数里。多线程视角下会立刻撞墙：两个线程抢同一个 epoll 实例、`conns` 被并发读写要加锁、一个慢客户端的计算会卡住所有人。**注意问题不是「事件识别不精确」——阶段三的 `if (ev & EPOLLIN)` 判断得很准——而是「等事件」和「处理事件」写在一起，既不能按线程切分，一处阻塞就全局阻塞。**

### 2. 第一刀为什么拆 Channel

阶段三里「一个 fd 该干什么」是散的：关注什么事件写在 `epoll_ctl` 处，就绪后调谁写在 main 的 if/else 里，fd 存在 `Conn.fd` 里，靠 fd 这个数字隐式配对。

Channel 把「fd + 关注事件 + 就绪事件 + 读写/关闭/错误回调」收进**同一个对象**。打个比方：Channel 是病人的**挂号单**，上面写着「挂什么科（events）」和「该找哪个医生（callback）」；分诊台只喊号，病人拿单子自己去找医生。

三个具体作用：

- **自带说明书**：数据和行为绑在一起，不再靠散落三处 + fd 隐式配对，改一处即可。
- **让事件循环变傻，从而能多线程复制**：事件循环退化成 `for (Channel* ch : activeChannels_) ch->handleEvent();`，不认识 Conn、业务和 epoll。正因为它「傻」，8 个线程各跑一份才互不打架——若循环里写满 `handleRead(conns[fd])`，复制 8 份就是 8 个线程抢同一个 map。
- **可搬运**：一个 fd 的数据和行为都在同一个对象里，交给另一个线程时只要把它的 `update/remove` 改成目标线程的 EventLoop，整个连接的行为就跟着迁移。阶段三的 `Conn` 只有数据没有行为，做不到。

**Channel 为什么不自己调 `epoll_ctl`**：若 Channel 自己调，就和 epoll 绑死了，将来换 poll/kqueue 要改所有 Channel。现在它只说「我关注的事件变了，请帮我更新」，具体怎么注册交给 Poller——这就是「只有 Poller 认识 epoll」这条边界的由来。

### 3. 事件回来怎么找到 Channel：`data.ptr` 回执

不是拿 fd 去查表。注册时把 **Channel 对象地址**埋进 `epoll_event.data.ptr`（`stage4_reactor/poller.hpp:44`），内核不解释这个字段，事件就绪时原样还回（`stage4_reactor/poller.hpp:64`），取出来直接就是 `Channel*`。

- `fd` 是给内核的：告诉它监听谁、监听什么事件。
- `data.ptr` 是给自己的：**回执**，用来还原出对象。

好处是 O(1) 且无锁——`fd→Channel` 的 map 是共享状态，多线程查找要加锁，而回执是每个事件自带的。前提是 Channel 对象**地址稳定且活着**：由 `TcpConnection` 的 `unique_ptr<Channel>`（地址不变）+ `shared_ptr` 自保活（回调期间不析构）+ 关闭时先 `EPOLL_CTL_DEL` 再释放来保证。

### 4. Poller 为什么存在：划边界，不是省代码

若 EventLoop 里直接写 `epoll_wait`、遍历 `epoll_event`、转 `data.ptr`，它就和 epoll 绑死了。抽出 Poller 后，EventLoop 只看到 `poller_.poll(-1, &activeChannels_)`，完全不知道底层是 epoll、poll 还是 kqueue。

- **可替换**：换 IO 多路复用实现只改 Poller 一个文件，上层不动。
- **脏活集中**：把内核裸事件翻译成 `Channel*` 列表（`stage4_reactor/poller.hpp:60-67`）只做一次，EventLoop 拿到的是干净的业务对象。
- **状态集中**：`fd→Channel` 映射（`stage4_reactor/poller.hpp:37`）、ADD/MOD/DEL 判断（`stage4_reactor/poller.hpp:40-53`）都在一处，防止重复注册。

类比：**Poller 是翻译官，EventLoop 是调度员**。调度员不懂 `epoll_event` 这门外语，翻译官把它翻成调度员能懂的名单。

`activeChannels` 就是这张名单。没有它，Poller 直接调 `handleEvent` 就又变成「等事件 + 处理事件」揉在一起；有了名单，Poller 只管「谁就绪了」，EventLoop 只管「逐个处理」，中间用 `vector<Channel*>` 这个极窄接口隔开。名单每轮 `clear()` 复用，且是 EventLoop 的成员，所以每个线程有自己的一份。

### 5. EventLoop 与 TcpConnection 的定位

**EventLoop 不只是「不让 main 臃肿」**——那写个函数就够了。做成对象是因为它是**可复制的运行单元**：每个 IO 线程跑一个实例，各自持有独立的 Poller、activeChannels 和任务队列。

**TcpConnection 是连接的状态本体，Channel 是它的事件入口**：Channel 只喊「读就绪了」，真正干活的是 `TcpConnection::handleRead`——收数据、攒缓冲、解帧、调业务。它比阶段三的 `Conn` 多了两样东西：**行为**（收发解帧都在自己身上）和**生命周期**（回调开头 `auto self = shared_from_this()`，即使连接刚从表里删除，正在执行的回调也不会让对象半路析构）。

### 6. eventfd：把跨线程投递变成一种就绪事件

**要解决的问题**：`EventLoop::loop()` 阻塞在 `epoll_wait(-1)`，没有 fd 就绪就一直睡。但别的线程需要把任务递进来——比如主线程 accept 出新 fd，要在某个 IO 线程里创建连接对象，而那个 IO 线程正睡着。若用条件变量，事件循环就得同时等 epoll 和条件变量两套机制，既复杂又容易漏事件。

**解法**：把「唤醒」本身也变成一个 fd 事件。

1. 构造 EventLoop 时创建 eventfd（`stage4_reactor/eventloop.hpp:36`），包装成 `wakeupChannel_` 并注册进自己的 Poller（`stage4_reactor/eventloop.hpp:37-41`）。
2. 别的线程调 `queueInLoop` 投递任务：入队后 `wakeup()` 往 eventfd 写 8 字节（`stage4_reactor/eventloop.hpp:79-85`、`stage4_reactor/eventloop.hpp:116-120`），它立刻变为可读。
3. `epoll_wait` 被唤醒返回，Poller 按正常流程发现 wakeupChannel 就绪，`handleWakeup()` 把 eventfd 读空（`stage4_reactor/eventloop.hpp:122-126`）。
4. 循环末尾 `doPendingTasks()` 执行队列中的任务（`stage4_reactor/eventloop.hpp:128-136`）。

**关键洞察**：跨线程任务和普通 fd 事件走**完全相同的路径**——都是 Channel 就绪 → `handleEvent()` → 回调。事件循环不需要为「别人递来的任务」写任何特殊分支，一句 `for (ch : activeChannels_) ch->handleEvent()` 通吃。这正是它能保持简单的原因。

两个细节：

- **`runInLoop` 双路径**（`stage4_reactor/eventloop.hpp:71-77`）：同线程直接执行，不入队不唤醒（最快路径）；跨线程才入队 + 唤醒。
- **`doPendingTasks` 先 swap 再执行**（`stage4_reactor/eventloop.hpp:128-136`）：若持锁执行回调，回调里再调 `queueInLoop`（加同一把锁）会死锁；swap 出队列后锁外执行，既避免死锁又缩短临界区。

`Stop()` 也依赖这个机制：设 `running_=false` 后写一下 eventfd，把阻塞的循环叫醒去检查标志（`stage4_reactor/eventloop.hpp:111-114`）。

**为什么用 eventfd 而非 pipe**：eventfd 只有一个 fd、8 字节计数，pipe 要两个 fd 且要读空；eventfd 更轻量。

**好处**：异步任务投递被统一成一种就绪事件，线程安全由「任务总在目标线程执行」保证——这是连接对象无需加锁的根源。阶段六的跨连接聊天（向目标连接所属 loop 投递发送任务）直接复用这套机制。

---

## 架构总览（一页纸快速回顾）

前面各节按「为什么」展开，本节用图和表把当前实现串成一张全景，便于随时回看。

### 模式：主从 Reactor

```
                    ┌──────────────────────────┐
                    │    主线程 mainLoop        │
                    │  Acceptor + listenChannel │  ← 只 accept，不碰业务
                    └────────────┬─────────────┘
                                 │ accept 到 fd → round-robin 选一个 IO loop
                                 │ runInLoop 投递（靠 eventfd 唤醒目标线程）
       ┌──────────────┬──────────┴────────┬──────────────┐
       ▼              ▼                   ▼              ▼
 ┌───────────┐  ┌───────────┐       ┌───────────┐  ┌───────────┐
 │ IO 线程 0 │  │ IO 线程 1 │  ...  │ IO 线程 6 │  │ IO 线程 7 │
 │ EventLoop │  │ EventLoop │       │ EventLoop │  │ EventLoop │
 │ + Poller  │  │ + Poller  │       │ + Poller  │  │ + Poller  │
 │ + 若干连接 │  │ + 若干连接 │       │ + 若干连接 │  │ + 若干连接 │
 └───────────┘  └───────────┘       └───────────┘  └───────────┘
```

1 个主 Reactor 只建连，8 个从 Reactor 各跑一个 EventLoop 处理连接 IO；连接固定在一个 IO 线程，全程无锁。

### 三个抽象，各管一件事

| 抽象 | 一句话作用 | 实例数量与位置 |
|---|---|---|
| **Channel** | 把「一个 fd + 关注事件 + 就绪事件 + 回调」打包成自带说明书的对象 | 3 类：`listenChannel_`（`stage4_reactor/acceptor.hpp:56`）、每连接 `channel_`（`stage4_reactor/tcp_connection.hpp:66`）、`wakeupChannel_`（`stage4_reactor/eventloop.hpp:37`） |
| **Poller** | 封装 epoll：登记 fd、报告谁就绪、把裸事件翻译成 Channel | 每个 EventLoop 一个（`stage4_reactor/eventloop.hpp:93`） |
| **EventLoop** | 阻塞等事件 + 逐个喊号 + 跨线程任务投递 | 1 主 + 8 从 |

### 两个时刻

**时刻 A：连接建立**

```
客户端 connect
 → listen fd 可读 → Poller 发现 listenChannel_ 就绪
 → Channel::handleEvent() → accept
 → 主线程把 fd 用 runInLoop 投递给某个 IO 线程（eventfd 唤醒）
 → 该线程创建 TcpConnection（内含 channel_）→ channel->update()
 → Poller::updateChannel → epoll_ctl 登记
```

**时刻 B：数据收发**

```
客户端 send
 → 连接 fd 可读 → epoll_wait 醒来
 → Poller 用 data.ptr 回执取出 Channel → setRevents → 填 activeChannels
 → EventLoop 逐个 handleEvent
 → Channel 判断事件类型 → readCallback → TcpConnection::handleRead
 → recv 攒 inBuf → 解帧 → Message{cmd,seq,body}
 → Dispatcher.dispatch → 默认回显 → encode → send → 原路返回
```

### 关键代码位置速查

| 想找什么 | 去哪里 |
|---|---|
| Channel 定义与事件分发 | `stage4_reactor/channel.hpp:15` / `stage4_reactor/channel.hpp:50` |
| Poller 定义、登记、等待 | `stage4_reactor/poller.hpp:20` / `stage4_reactor/poller.hpp:40` / `stage4_reactor/poller.hpp:60` |
| 事件循环主流程 | `stage4_reactor/eventloop.hpp:138` |
| eventfd 唤醒与任务队列 | `stage4_reactor/eventloop.hpp:116-136` |
| 连接对象与收发解帧 | `stage4_reactor/tcp_connection.hpp:28` / `stage4_reactor/tcp_connection.hpp:97` / `stage4_reactor/tcp_connection.hpp:151` |
| 主线程分发连接 | `stage4_reactor/reactor_server.cpp:89` |
| 协议编解码与 Dispatcher | `include/protocol.hpp` |
| 压测客户端三种模式 | `tests/client_stress.cpp`（无选项 / `-f` / `-c`） |

### 一句话记住

**内核只认 fd，Poller 把 fd 翻译成 Channel，EventLoop 只认 Channel 名单，Channel 只认回调，TcpConnection 只认协议，Dispatcher 只认业务——每一环只认识自己的下一环，这就是整个架构。**

---

## HTTP 压测接口（用 wrk2 交叉验证）

**要解决的问题**：用户不想用自写的 `cs`（认为自写客户端测自写服务器缺少独立性），希望用工业级工具 wrk2 压测。但 wrk2 只说 HTTP，而阶段四是二进制协议 `[len][cmd][seq][body]`。

### 重要改动与原因

1. **并存新增 HTTP 服务器，不改阶段四**
   - 新增 `tests/http_connection.hpp`（只认 HTTP 的连接类）+ `tests/http_echo_server.cpp`（装配骨架），复用协议无关的 `Channel/Poller/EventLoop/Acceptor`。
   - 为什么不泛化 `TcpConnection` 注入解码器：那要改 `handleRead` 的解帧、`MessageCallback` 类型、`Dispatcher` 三处，动到 19 个已验证 commit 的核心。并存方案把 HTTP 的 bug 隔离在新文件，不污染二进制协议基线。
   - 装配骨架（Server 类）定义在 `reactor_server.cpp` 里且带 `main()`，无法链接复用，只能复制约 80 行——这是"不碰已验证代码"的代价。

2. **路由作为 RequestCallback 注入**
   - `GET /` 返回固定小 body，`GET /<n>` 返回 n 字节。连接类只管拆帧/解析/格式化，业务由服务器注入——与 `TcpConnection` 的 `MessageCallback` 同构。
   - 不同 body 大小用于对比文本协议的每请求开销。

3. **TCP_NODELAY + 热路径零日志**
   - 小响应多，关 Nagle 避免 ACK 延迟拖高 p99；热路径 `printf` 会彻底破坏延迟数据。

### 验证数据

同机、`-R3000`（服务端吞吐 ≈ 2800 rps）：

| 路径 | p50 | p99 | 备注 |
|---|---|---|---|
| `/` | 9.6ms | 34.6ms | 固定小 body |
| `/` 绑核后 | 9.1ms | 32.7ms | 服务端 0-7、wrk 8-15 |

wrk2 测得的 p99 ≈ 33ms 与 `cs` 测二进制协议的 34.5ms 相当 → **修正了"cs 全局 mutex 污染 p99"的最初怀疑**：长尾更可能来自事件驱动框架/调度，而非测量工具。这是独立工具交叉验证的价值。

### 压测中发现并修复的 UAF

wrk2 高并发刚接上时服务器段错误。ASan（`-O2 -fsanitize=address`）定位到 `Channel::handleEvent()`（`channel.hpp:62`）heap-use-after-free：`EPOLLIN|EPOLLOUT` 同时就绪时，读回调内的 `handleClose()` 同步析构 Channel，但 `handleEvent` 返回后仍访问 `writeCallback_`。curl 单请求不触发、wrk2 必现。

修复：关闭动作 `queueInLoop` 延迟到下次迭代并捕获 self 保活（commit `538ba75`）。

**重要**：这是**阶段四框架的共性问题**，`TcpConnection` 同样中招——也解释了之前 `rs` 服务器的段错误。现按同一方案修复：commit `f52231b` 加 `closing_` 防重入标志（延迟排队期间 EPOLLIN/EPOLLOUT/HUP 可能多次触发关闭，防止重复 remove 与重复回调），commit `3b28c70` 把 `handleClose` 改为 `queueInLoop` 延迟并捕获 self 保活——让 `Channel::handleEvent` 安全返回后才真正关闭。至此 `rs`（二进制协议）与 `http_echo`（HTTP）两个连接类关闭语义一致。

验证：`bin/rs_asan` + `cs -c -b 300 127.0.0.1 8082 12` → 23 万次回显 0 失败、ASan 无任何报错，修复前该时序必现段错误。

---

## 通用经验（跨阶段）

- **对比数据必须可复现**：每个阶段都用同一个 `tests/client_stress.cpp` 压测，保证结论可比。
- **CPU 使用率要分辨口径**：`/proc/<pid>/stat` 的 jiffy 分辨率约 10ms，1 秒窗口的最小刻度约 1%；空闲服务器显示 0.00% 是正常的。
- **线程开销看 `Threads` 和 `VmSize`，不要只看 RSS**：每线程约 8MB 是虚拟地址预留，RSS 只统计实际触碰的页，会低估「每连接一线程」的成本。
