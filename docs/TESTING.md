# TESTING.md — 如何测试

本文档说明怎么编译、怎么压测、看什么指标，以及**单机压测为什么失真、怎么避免**。
结论都来自真实测量，历史数据见 [DEVELOPMENT.md](DEVELOPMENT.md)。

---

## 1. 环境前提与编译

- Linux，装了 `g++`（支持 C++11）与 `pthread`。
- 端口空闲（阶段一 8080、阶段二 8081、阶段三/四默认 8082、HTTP 回显 8083）。
- 从项目根目录执行一键编译：

```bash
./build.sh
```

产物统一落在 `bin/`：`tp` `nbs` `es` `rs` `cs` `http_echo`。
`build.sh` 封装了下列 6 条命令（单独重编某个阶段时可直接用）：

```bash
g++ stage1_thread_per/thread_per.cpp -o bin/tp -std=c++11 -lpthread
g++ stage2_nonblock/nonblock_server.cpp -o bin/nbs -std=c++11 -lpthread
g++ stage3_epoll/epoll_server.cpp -o bin/es -std=c++11 -lpthread
g++ stage4_reactor/reactor_server.cpp -o bin/rs -std=c++11 -lpthread -I include
g++ tests/client_stress.cpp -o bin/cs -std=c++11 -lpthread -I include
g++ tests/http_echo_server.cpp -o bin/http_echo -std=c++11 -lpthread -I stage4_reactor
```

> `-I include` 不能省：阶段四的 `reactor_server.cpp` 经 `tcp_connection.hpp`、
> 压测客户端都跨目录引用 `include/protocol.hpp`，漏掉会报找不到头文件。

---

## 2. 逐阶段运行：启动 + 该看什么

先在一个终端启动服务器，另一个终端跑压测客户端。

| 阶段 | 启动服务器 | 压测客户端 | 该阶段要观察的现象 |
|---|---|---|---|
| 一 每连接一线程 | `./bin/tp 8080` | `./bin/cs 20 127.0.0.1 8080 5` | 服务端线程数 = 连接数 + 1，直观看到「一连接一线程」 |
| 二 非阻塞+分帧 | `./bin/nbs 8081` | `./bin/cs -f 20 127.0.0.1 8081 5` | 空闲也 CPU≈100%，证明「只设非阻塞不够」 |
| 三 epoll | `./bin/es 8082` | `./bin/cs -f 100 127.0.0.1 8082 5` | 单线程、空闲 CPU≈0%，对比阶段二的忙等 |
| 四 事件驱动 | `./bin/rs 8082` | `./bin/cs -c 100 127.0.0.1 8082 5 <PID>` | 约 9 个 IO 线程分摊多核，QPS 更高但 p99 可能更高 |

**协议匹配是前提**：客户端选项必须和服务端一致，否则全是失败。
- 无选项：原始字节回显（阶段一）
- `-f`：4 字节长度前缀（阶段二/三）
- `-c`：`[len][cmd][seq][body]` 聊天协议（阶段四）

手动冒烟测试也可以用 `telnet 127.0.0.1 8080` / `nc 127.0.0.1 8080`（仅阶段一原始模式）。

---

## 3. 压测客户端 `cs` 的用法

```bash
./bin/cs [-f|-c] [-b] <客户端数> [服务器IP] [端口] [秒数] [服务端PID]
```

- `-f` / `-c`：选择帧协议；`-b`：全速压测（取消每秒间歇，输出 QPS）。
- 位置参数：并发客户端数、服务端 IP、端口、持续秒数、服务端 PID（可选）。
- 末尾的 PID 只用于**同机**监控服务端线程数/RSS/CPU；跨机器时不传。
- 完整帮助：`./bin/cs -h`。

**测量维度**：
- 正确性：回显成功 / 失败数——失败即协议或逻辑有 bug。
- 吞吐：QPS（加 `-b` 才输出）。
- 延迟：`min / avg / p50 / p99 / max`。**看分位数而不是平均值**——p99 才暴露长尾卡顿（阶段四 p99 从 16ms 升到 34ms 就是平均值看不出来的）。
- 资源：传 PID 后每秒打印服务端线程数 / RSS / CPU。

---

## 4. 用 wrk2 压 HTTP 服务器（工业级工具）

不想用自写的 `cs` 时，可以用 wrk2。但 wrk2 只说 HTTP，所以项目提供了一个**并存**的 HTTP 回显服务器 `bin/http_echo`，复用阶段四的 reactor 框架，不改二进制协议服务器。

### 4.1 编译 wrk2

```bash
sudo apt-get install -y libssl-dev            # wrk2 自带 LuaJIT，无需系统 luajit
mkdir -p tools && git clone https://github.com/giltene/wrk2.git tools/wrk2
cd tools/wrk2 && make -j2
./wrk --help | head                           # 冒烟验证
```

**两个已踩过的坑**（实测）：
1. **新版 binutils 下字节码损坏**：`make` 末尾若出现 `string table [3] is corrupt`，链接出的 wrk 加载嵌入的 Lua 字节码会 `PANIC: unprotected error in call to Lua API`。绕过方法：从 `tools/wrk2` 目录运行时指定 `LUA_PATH="./src/?.lua;;"`，让 `require "wrk"` 从源文件加载而非嵌入字节码。注意**必须在该目录下运行**（相对路径）。
2. **wrk2 强制 `-R`**：与 wrk 不同，wrk2 必须给恒定速率 `-R`（这是它修正 coordinated omission 的设计），不能全速乱跑；想看吞吐上限就给足够大的 `-R`。

### 4.2 启动 HTTP 服务器与压测

```bash
./bin/http_echo 8083 &                        # GET / 返回 "ok"；GET /<n> 返回 n 字节
cd tools/wrk2
LUA_PATH="./src/?.lua;;" ./wrk -t2 -c40 -d8s -R3000 --latency http://127.0.0.1:8083/
LUA_PATH="./src/?.lua;;" ./wrk -t2 -c40 -d8s -R3000 --latency http://127.0.0.1:8083/4096
```

- `-t` 线程数（≤ 物理核，取 2~4）、`-c` 连接数、`-d` 时长、`-R` **全局总**请求速率、`--latency` 打印延迟分布。
- `/` vs `/4096` 用相同 `-R`，可对比不同 body 大小下文本协议的开销。
- 选 `-R` 要略低于服务器实际吞吐：设太高（如 `-R20000` 但服务器只能 ~4600 rps）会导致请求排队、延迟线性涨到秒级——这是 wrk2 的预期行为，不是 bug。

**批量测容量拐点用 `tests/bench.sh`**（手动输入连接数，自动跑多轮并输出 QPS/延迟表）：

```bash
./tests/bench.sh                       # 交互输入 IP 和连接数
./tests/bench.sh 20 50 100             # 本机，三个连接数
./tests/bench.sh 10:100:10             # 范围：10、20…100
./tests/bench.sh 192.168.1.100 20 50   # 跨设备：首个参数是服务端 IP
```

脚本用饱和速率 `-R1000000` 测各连接数的吞吐上限；连接数增加但 QPS 不再上升即为容量拐点。跨设备时脚本**不启动本地服务器**，只做 curl 预检并跑客户端 wrk2——需保证远端已启动 `bin/http_echo` 且防火墙放行端口。后续各阶段性能验证统一用这套，优先跨设备以消除单机抢核失真。

### 4.3 实测数据与意义

同机、无绑核、`-R3000`（服务端吞吐 ≈ 2800 rps）：

| 路径 | p50 | p90 | p99 | 备注 |
|---|---|---|---|---|
| `/` | 9.6ms | 18.4ms | 34.6ms | 固定小 body |
| `/` 绑核后 | 9.1ms | 17.1ms | 32.7ms | 服务端绑 0-7、wrk 绑 8-15，p99 略降 |

p99 ≈ 33ms 与 `cs` 测二进制协议的 34.5ms 相当，说明**这个长尾更可能来自事件驱动框架/调度，而不是 `cs` 的全局 mutex 污染测量**——这是用独立工具交叉验证得到的结论（修正了"cs mutex 可能是元凶"的最初怀疑）。

### 4.4 压测中发现的 UAF（已修复）

wrk2 高并发刚接上时，服务器出现段错误。ASan（`-O2 -fsanitize=address`）定位到：

```
ERROR: AddressSanitizer: heap-use-after-free in Channel::handleEvent() channel.hpp:62
freed by: HttpConnection::~HttpConnection() → delete channel_
```

根因：`EPOLLIN|EPOLLOUT` 同时就绪时，读回调内的 `handleClose()` 同步 remove 并析构了 Channel，但 `Channel::handleEvent()` 返回后仍访问 `writeCallback_`（`channel.hpp:62`）→ UAF。curl 单请求不触发，wrk2 高并发必现。修复：把关闭 `queueInLoop` 延迟到下次迭代并捕获 self 保活（见 commit `538ba75`）。**这是阶段四框架的共性问题，TcpConnection 同样中招**——也解释了之前 `rs` 服务器的段错误，但该问题尚未在二进制协议服务器上修复。

---

## 5. 单机压测的局限与跨机方案（重要）

### 5.1 为什么单机数据会失真

`cs` 用 N 个线程模拟 N 个客户端，和服务器在同一台机器上跑，会**争抢 CPU、缓存和内存带宽**。如果客户端线程先把 CPU 跑满，你测到的「服务器 QPS 只有这么多」其实是**压测机上限**，不是服务器能力。失真来源按影响排序：

1. **CPU 抢核**：客户端与服务端争物理核、L1/L2、内存带宽。
2. **中断/软中断落在业务核**：网卡 IRQ、ksoftirqd 与进程抢核，`%soft` 飙高、RTT 抖动。
3. **NUMA 跨节点**：绑了核但内存落在远端节点，延迟和抖动都变差。
4. **频率与 C-state 漂移**：调频让多次测量不可比。
5. **SMT 兄弟核**：绑到同一物理核的两个超线程等于没分开。
6. **端口/TIME_WAIT 耗尽**：短连接压测时客户端端口先耗尽，看起来像服务端撑不住。

### 5.2 根本解法：跨机器跑

`cs` 已支持传服务端 IP，且 PID 可选（不传即不监控同机进程）。把客户端放到**另一台机器**上跑：

```bash
# 客户端机器（192.168.1.100 是服务端 IP，不传 PID）
./bin/cs -c -b 100 192.168.1.100 8082 10
```

两台机器物理分离后，数据才能归因于服务器。需要更大压力时**加客户端机器**，而不是把单机线程数开到离谱。

### 5.3 单机条件有限时的缓解措施

```bash
# 1) 用 lscpu -a -e 先看拓扑，间隔绑核（避开超线程兄弟核）
taskset -c 2,4,6 ./bin/rs 8082          # 服务端用一组核
taskset -c 8,10,12 ./bin/cs -c -b 100 127.0.0.1 8082 10   # 客户端用另一组核
# 2) 留 CPU 0/1 给中断、sshd 和监控，别把所有核都占满
# 3) 关中断均衡、锁性能频率（需 root）
sudo systemctl stop irqbalance
sudo cpupower frequency-set -g performance
```

**判据（每次压测都要核对）**：压测期间在两边同时看

```bash
mpstat -P ALL 1          # %usr/%sys/%irq/%soft 是否落在预期核
pidstat -t -p $(pgrep -f '/rs|/cs') 1
cat /proc/interrupts      # IRQ 增量是否集中在 housekeeping 核
```

**服务端业务核接近饱和、客户端机 CPU 远未饱和**，数字才可信；反之作废。
每次改动只动一个变量，重复 3~5 次取中位数或切尾均值。

### 5.4 专业工具的正确定位

常用网络性能工具，以及它们**能不能压本项目这个自定义协议服务器**：

| 工具 | 测什么 | 能直接压 `[len][cmd][seq][body]` 服务器吗 |
|---|---|---|
| `sockperf pp --tcp` | socket 层 RTT 与 p99/p99.9，计时精度最高 | 不能——用它自己的私有报文，只能压 sockperf 自己的 server |
| `netperf TCP_RR` | 请求/响应事务率，加 `-j` 出百分位 | 不能——测的是 netserver/协议栈基线 |
| `iperf3` | 链路带宽、重传 | 不能——只灌流，不认识业务响应 |
| `wrk2` | HTTP QPS/延迟（修正 coordinated omission） | 不能直接压二进制协议服务器，但可压本项目并存的 `bin/http_echo`（见第 4 节） |

**结论**：这些工具用各自私有报文，压不了自定义 `[len][cmd][seq][body]` 协议服务器；它们的作用是**先排除网络瓶颈、建立协议栈基线**。要压业务二进制协议服务器必须用它协议一致的 `cs`；要用 wrk2 这类 HTTP 工具，则用项目提供的 `bin/http_echo` HTTP 接口——同一套 reactor 框架，两种协议入口，可交叉对比。

参考基线命令（仅用于排除网络瓶颈，结果不是本服务器性能）：

```bash
# 链路带宽（服务端 iperf3 -s，客户端：）
iperf3 -c <server_ip> -P 8 -t 30
# socket 层 RTT/p99（服务端 sockperf sr --tcp，客户端：）
sockperf pp -i <server_ip> -p 11111 --tcp -m 64 -t 10 --mps=max
# 事务率（服务端 netserver，客户端；-T 本地核,远端核）：
netperf -H <server_ip> -t TCP_RR -l 30 -T 6,2 -j -- -o P50_LATENCY,P99_LATENCY,TRANSACTION_RATE
```

---

## 6. 结果解读与待查问题

历史对比（100 客户端 / 5 秒，数据见 DEVELOPMENT.md 阶段四）：

| 指标 | 阶段三 `bin/es` (`-f`) | 阶段四 `bin/rs` (`-c`) |
|---|---|---|
| QPS | 23402 | 31508（+35%） |
| 延迟 p50 | 3.557ms | 0.473ms |
| 延迟 p99 | 16.225ms | **34.534ms** |

阶段四吞吐涨了、p50 降了，但 **p99 翻倍**——怀疑与 8 线程调度抖动或连接分布不均有关。
复现步骤：`./build.sh` → 启动 `./bin/rs 8082` → `./bin/cs -c -b 100 127.0.0.1 8082 30 <PID>`，
观察 p99 随并发数（50/100/500）的变化。这是待分析问题，不是已修复的 bug。

---

## 7. 问题复现命令清单（可直接复制）

把散落在上文的现象整理成「复现配方」。**每次只跑一个配方**：先确认端口未被占用（`ss -ltnp | grep 808`），压测前统一 `./build.sh`。每条命令都在项目根目录执行，除非另注。

### 7.1 阶段二忙等：空闲也 CPU 100%

```bash
./bin/nbs 8081 &                       # 终端 A
./bin/cs -f 20 127.0.0.1 8081 10 $!    # 终端 B；$! 是 nbs 的 PID
```

判据：客户端报告的 CPU 长期 97%~100%，即使没有活跃连接也如此——证明「只设非阻塞、不阻塞在 poll/epoll 上」会忙等。

### 7.2 阶段三对比：换成 epoll 后 CPU≈0

```bash
./bin/es 8082 &                        # 终端 A；注意 nbs 用 8081，es 用 8082
./bin/cs -f 100 127.0.0.1 8082 10 $!   # 终端 B
```

判据：同样有流量，CPU 从 ~100% 降到接近 0。这是阶段二/三的唯一变量。

### 7.3 阶段四 p99 长尾（待分析问题，尚未修复）

```bash
./bin/rs 8082 &                             # 终端 A
./bin/cs -c -b 100 127.0.0.1 8082 30 $!     # 终端 B；并发数依次换 50/100/500
```

判据：记录 p50 / p99，基线见第 6 节表（100 客户端：p50 0.473ms、p99 34.534ms；阶段三 p99 16.225ms）。**必须加 `-b`**：不加是每秒间歇，测不出饱和长尾。

用 wrk2 独立交叉验证，排除 `cs` 全局 mutex 污染测量：

```bash
./bin/http_echo 8083 &
cd tools/wrk2
LUA_PATH="./src/?.lua;;" ./wrk -t2 -c40 -d8s -R3000 --latency http://127.0.0.1:8083/
LUA_PATH="./src/?.lua;;" ./wrk -t2 -c40 -d8s -R3000 --latency http://127.0.0.1:8083/4096
```

判据：p99 若同样约 33ms，说明长尾来自事件驱动框架/调度，而非 `cs`。

### 7.4 UAF 段错误（HTTP 版已修；二进制版 `rs` 未修）

复现 `rs` 的段错误（同源 bug，当前仍存在）：

```bash
./bin/rs 8082 &
./bin/cs -c -b 200 127.0.0.1 8082 10        # 并发开到 200~500，不加间歇
```

判据：服务端在连接刚接上时 `Segmentation fault`（查 core 或 `dmesg`）。curl 单请求不触发，必须高并发。

验证 HTTP 版的修复（commit `538ba75`）：

```bash
./bin/http_echo 8083 &
cd tools/wrk2
LUA_PATH="./src/?.lua;;" ./wrk -t2 -c200 -d10s -R3000 --latency http://127.0.0.1:8083/
```

判据：不再段错误。若要复现修复前的原始 UAF 作对比，在独立 worktree 中回退到 `538ba75^` 后用下面的 ASan 方式重编译——不要直接 `git checkout` 污染主工作区。

用 ASan 定位（报出 `Channel::handleEvent()` 的 heap-use-after-free）：

```bash
g++ tests/http_echo_server.cpp -o bin/http_echo_asan -std=c++11 -lpthread \
    -I stage4_reactor -g -O1 -fsanitize=address -fno-omit-frame-pointer
./bin/http_echo_asan 8083 &
cd tools/wrk2
LUA_PATH="./src/?.lua;;" ./wrk -t2 -c200 -d10s -R3000 --latency http://127.0.0.1:8083/
```

### 7.5 区分真瓶颈与单机抢核

同一命令分别在本机和跨设备跑，对比 QPS：

```bash
# 本机（客户端与服务端抢核，数字偏保守）
./bin/http_echo 8083 &
./tests/bench.sh 20 50 100

# 跨设备：远端先启动 ./bin/http_echo 8083，本地只跑客户端
./tests/bench.sh 192.168.1.100 20 50 100
```

判据：两边同时看 `mpstat -P ALL 1` 与 `pidstat -t -p $(pgrep -f http_echo) 1`。**服务端核接近饱和、客户端远未饱和**时数字才可信；反之是客户端机上限，作废。

### 7.6 HTTP 容量拐点

```bash
./tests/bench.sh 10:100:10              # 10、20 … 100 各跑一轮
```

判据：连接数增加而 QPS 不再上升，即为容量上限；饱和速率下延迟偏大是排队所致，属正常，不作为延迟指标。

---

## 8. 排障

- **端口占用**：`ss -ltnp | grep 808` 查占用；换端口时服务端与客户端要一致。
- **找不到 protocol.hpp**：编译命令漏了 `-I include`，用 `./build.sh` 即可。
- **全是失败**：协议模式不匹配（`-f` / `-c` 与服务端不一致），或服务端没起来。
- **僵尸/残留进程**：`pgrep -f '/rs|/es'` 查残留；测试结束时服务端正常退出即可，若异常崩溃见 core dump。
