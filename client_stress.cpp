// client_stress.cpp —— 多客户端压力测试 + 系统资源监控
// 配套 thread_per.cpp（每连接一线程回显服务器）使用
//
// 编译: g++ client_stress.cpp -o cs -std=c++11 -lpthread
// 用法: ./cs <客户端数量> [服务器IP] [端口] [持续秒数] [服务端PID]
// 示例:
//   ./cs 50 127.0.0.1 8080 30
//   ./cs 100 127.0.0.1 8080 30 12345   # 额外监控服务端 PID=12345 的资源
//
// 监控输出包括：
//   1. 系统整体：loadavg、内存总量/可用量
//   2. 测试进程自身：线程数、常驻内存(RSS)、打开的文件描述符数
//   3. 服务端进程（若传入 PID）：线程数、RSS、CPU 使用率
//      —— 可直接观察「每连接一线程」模型下线程数随客户端增长的情况

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

struct Config {
    int nclients = 20;
    std::string ip = "127.0.0.1";
    int port = 8080;
    int duration = 30;
    int serverPid = 0;  // 0 表示不监控服务端进程
};

static std::atomic<int> g_ok{0};    // 成功回显次数
static std::atomic<int> g_fail{0};  // 失败次数
static std::atomic<bool> g_stop{false};

// ---------- /proc 资源读取工具 ----------

// 读取 /proc/<pid>/status 中某个以 key 开头的字段的整数值
static long readStatusLong(const std::string& pid, const std::string& key) {
    std::ifstream f("/proc/" + pid + "/status");
    std::string line;
    while (std::getline(f, line)) {
        if (line.compare(0, key.size(), key) == 0) {
            std::istringstream iss(line);
            std::string k;
            long v = -1;
            iss >> k >> v;
            return v;
        }
    }
    return -1;
}

// 读取 /proc/<pid>/stat 中的 utime(字段14) 与 stime(字段15)，单位为时钟滴答
static bool readProcStatCpu(const std::string& pid, long long& utime, long long& stime) {
    std::ifstream f("/proc/" + pid + "/stat");
    std::string line;
    if (!std::getline(f, line)) return false;
    // 进程名 comm 可能包含空格/括号，从最后一个 ')' 之后开始解析
    size_t rparen = line.rfind(')');
    if (rparen == std::string::npos) return false;
    std::istringstream iss(line.substr(rparen + 1));
    std::string tok;
    for (int field = 3; field <= 15; ++field) {
        if (!(iss >> tok)) return false;
        if (field == 14) utime = std::stoll(tok);
        if (field == 15) stime = std::stoll(tok);
    }
    return true;
}

// 统计 /proc/self/fd 下的文件描述符数量
static int countOpenFds() {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (readdir(d)) ++n;
    closedir(d);
    return n - 2;  // 减去 . 和 ..
}

static void printSystemInfo() {
    std::ifstream lf("/proc/loadavg");
    std::string l1, l2, l3;
    if (lf >> l1 >> l2 >> l3) {
        printf("  系统负载(1/5/15min): %s / %s / %s\n", l1.c_str(), l2.c_str(), l3.c_str());
    }

    long memTotal = -1, memAvail = -1;
    std::ifstream mf("/proc/meminfo");
    std::string line;
    while (std::getline(mf, line)) {
        if (line.compare(0, 9, "MemTotal:") == 0) {
            sscanf(line.c_str(), "MemTotal: %ld kB", &memTotal);
        } else if (line.compare(0, 13, "MemAvailable:") == 0) {
            sscanf(line.c_str(), "MemAvailable: %ld kB", &memAvail);
        }
    }
    if (memTotal > 0) {
        printf("  系统内存: 总量 %ld MB, 可用 %ld MB\n",
               memTotal / 1024, memAvail > 0 ? memAvail / 1024 : -1);
    }
}

// ---------- 客户端工作线程 ----------

static bool sendExact(int fd, const char* buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

static bool recvExact(int fd, char* buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n > 0) {
            got += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;  // 对端关闭或超时
        }
    }
    return true;
}

static void sleepChunked(std::chrono::steady_clock::time_point deadline) {
    while (!g_stop && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

static void clientWorker(int id, const Config& cfg) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        g_fail++;
        return;
    }

    // 设置收发超时，避免某个客户端卡死拖垮整个测试
    struct timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg.port);
    inet_pton(AF_INET, cfg.ip.c_str(), &addr.sin_addr);

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        g_fail++;
        close(fd);
        return;
    }

    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::seconds(cfg.duration);
    int seq = 0;
    while (!g_stop && std::chrono::steady_clock::now() < deadline) {
        std::string msg = "ping-" + std::to_string(id) + "-" + std::to_string(seq++);
        if (!sendExact(fd, msg.data(), msg.size())) {
            g_fail++;
            break;
        }
        std::string echo(msg.size(), '\0');
        if (!recvExact(fd, &echo[0], echo.size()) || echo != msg) {
            g_fail++;
            break;
        }
        g_ok++;
        sleepChunked(std::chrono::steady_clock::now() + std::chrono::seconds(1));
    }
    close(fd);
}

// ---------- 资源监控线程 ----------

static void monitor(const Config& cfg) {
    long clkTck = sysconf(_SC_CLK_TCK);
    if (clkTck <= 0) clkTck = 100;

    long long prevU = 0, prevS = 0;
    bool havePrev = false;
    auto prevTime = std::chrono::steady_clock::now();

    while (!g_stop) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        printf("\n========== 资源监控 ==========\n");
        printSystemInfo();

        std::string self = std::to_string(getpid());
        printf("  测试进程自身: 线程数 %ld, RSS %ld KB, 打开FD %d\n",
               readStatusLong(self, "Threads:"),
               readStatusLong(self, "VmRSS:"),
               countOpenFds());

        if (cfg.serverPid > 0) {
            std::string pid = std::to_string(cfg.serverPid);
            long long u = 0, s = 0;
            if (readProcStatCpu(pid, u, s)) {
                auto now = std::chrono::steady_clock::now();
                double elapsed = std::chrono::duration<double>(now - prevTime).count();
                if (havePrev && elapsed > 0) {
                    double cpuPct = 100.0 * (double)((u + s) - (prevU + prevS)) /
                                    (clkTck * elapsed);
                    printf("  服务端 CPU 使用率: %.2f%%\n", cpuPct);
                }
                prevU = u;
                prevS = s;
                prevTime = now;
                havePrev = true;
            }
            printf("  服务端进程: 线程数 %ld, RSS %ld KB\n",
                   readStatusLong(pid, "Threads:"),
                   readStatusLong(pid, "VmRSS:"));
        }

        printf("  回显统计: 成功 %d, 失败 %d\n",
               g_ok.load(), g_fail.load());
        fflush(stdout);
    }
}

int main(int argc, char* argv[]) {
    Config cfg;
    if (argc > 1) cfg.nclients = atoi(argv[1]);
    if (argc > 2) cfg.ip = argv[2];
    if (argc > 3) cfg.port = atoi(argv[3]);
    if (argc > 4) cfg.duration = atoi(argv[4]);
    if (argc > 5) cfg.serverPid = atoi(argv[5]);

    if (cfg.nclients <= 0 || cfg.duration <= 0) {
        fprintf(stderr, "用法: %s <客户端数量> [IP] [端口] [持续秒数] [服务端PID]\n", argv[0]);
        return 1;
    }

    printf("启动 %d 个客户端 -> %s:%d，持续 %d 秒%s\n",
           cfg.nclients, cfg.ip.c_str(), cfg.port, cfg.duration,
           cfg.serverPid > 0 ? "（同时监控服务端资源）" : "");

    std::vector<std::thread> clients;
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < cfg.nclients; ++i) {
        clients.emplace_back(clientWorker, i, std::cref(cfg));
    }
    std::thread mon(monitor, std::cref(cfg));

    // 运行 duration 秒后收尾
    std::this_thread::sleep_for(std::chrono::seconds(cfg.duration));
    g_stop = true;

    for (auto& t : clients) t.join();
    mon.join();

    auto elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();
    printf("\n========== 测试结束 ==========\n");
    printf("耗时 %.2f 秒, 回显成功 %d 次, 失败 %d 次\n",
           elapsed, g_ok.load(), g_fail.load());
    return 0;
}
