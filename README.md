# mini-kv-server

[![CI (ASan & TSan)](https://github.com/PinK-DeMON/mini-kv-server/actions/workflows/ci.yml/badge.svg)](https://github.com/PinK-DeMON/mini-kv-server/actions/workflows/ci.yml)

基于 **Modern C++17** 与 Linux 系统编程实现的高并发内存 KV 缓存服务（当前版本：`v0.9`）。服务兼容 Redis **RESP2** 协议子集，可直接对接 `redis-cli` 与 `redis-benchmark`，集成 $O(1)$ LRU 淘汰、双时钟 TTL 过期管理、64 字节缓存行对齐的 32 分片并发控制、独立后台双缓冲异步 AOF 持久化与 `SO_REUSEPORT` 多 Reactor 网络模型。

---

## 系统架构

```mermaid
flowchart LR
    C["Clients (redis-cli / redis-benchmark)"] --> N

    subgraph Network["网络层 (SO_REUSEPORT Multi-Reactor)"]
        N["N x EventLoop (epoll + timerfd)<br/>Connection 双下标 Buffer + 增量零拷贝 RESP2 解析"]
    end

    N --> D["CommandDispatcher<br/>SET / GET / DEL / EXPIRE / PEXPIREAT / TTL / PING"]
    D -->|"with_lock(key, fn)"| S

    subgraph Storage["并发存储引擎 (ShardedLRUCache)"]
        S["32 x alignas(64) Shard<br/>独立 std::mutex + O(1) LRUCache"]
    end

    S -.->|"持分片锁期间纯内存 append()"| A

    subgraph Persist["异步持久化引擎 (AsyncAofLogger)"]
        A["Muduo 风格双缓冲切换 (current / next)<br/>独立后台线程批量 write() + 按策略 fsync()"] --> Disk["AOF 文件 (4B 帧头 + 截断尾部容错)"]
    end
```

请求全链路特征：

- **连接线程亲和**：内核通过 `SO_REUSEPORT` 将新连接路由至固定 Reactor 线程；连接从建立到关闭始终由单线程处理，零跨线程回写，天然保证 Pipeline 有序；
- **内存与日志顺序一致**：写命令在持有目标分片锁（`ShardedLRUCache::with_lock`）期间顺序完成内存更新与用户态 AOF 缓冲追加（`memcpy`），杜绝多线程写同一 Key 时的顺序反转；
- **启动与停机顺序严格有序**：启动时先执行 `aof->recover()`（以 `aof = nullptr` 静默重放，避免回写翻倍）再监听端口；收到 `SIGINT`/`SIGTERM` 后依次停止全部 `EventLoop`、汇合工作线程，最后调用 `aof->stop()` 刷空残余双缓冲并落盘。

---

## 核心特性（v0.9）

- **基础资源与并发底座**
  - [x] `FdGuard`：POSIX 文件描述符 RAII 独占封装（禁拷贝、支持 `noexcept` 移动，杜绝 fd 泄漏）
  - [x] `BlockingQueue<T>`：支持 move-only 类型的有界线程安全阻塞队列与优雅停机
- **高并发内存存储引擎**
  - [x] `LRUCache`：`std::list::splice` + `std::unordered_map<std::string_view, ListIter>` 实现 $O(1)$ LRU、零冗余键存储与 C++17 异构查询；双时钟 TTL（运行期 `steady_clock` 防时钟回拨 + 持久化绝对 Unix 毫秒）；惰性删除 + 反向采样清理
  - [x] `ShardedLRUCache`：`alignas(64)` 防伪共享的 32 分片锁（2 的幂位运算路由、原子轮询采样清理），暴露 `with_lock(key, fn)` 锁内钩子
- **独立后台双缓冲异步 AOF**
  - [x] `AsyncAofLogger`：独立刷盘线程 + 双缓冲零拷贝交换，支持 `kAlways` / `kEverySec` / `kNo` 三种刷盘策略
  - [x] **绝对时间戳落盘与崩溃容错**：相对过期命令（`SET ... EX/PX`、`EXPIRE`）统一改写为 `PXAT` / `PEXPIREAT` 绝对 Unix 毫秒；4 字节长度前缀帧配合 `ftruncate` 实现残缺尾部安全截断恢复
- **协议层与多 Reactor 网络层**
  - [x] `RespParser`：无状态增量式二进制安全 RESP2 解析器，零拷贝输出 `std::string_view` 参数切片，完整处理半包、粘包与超长畸形包拦截
  - [x] `CommandDispatcher`：支持 `SET [EX|PX|PXAT]`、`GET`、多 Key `DEL`、`EXPIRE`、`PEXPIREAT`、`TTL`、`PING`，未知命令（如 `COMMAND DOCS`、`CONFIG GET`）返回 `-ERR unknown command` 并保持连接
  - [x] `Buffer` / `Connection` / `EventLoop`：双下标线性缓冲 + `readv`（64 KB 栈上临时缓冲）、`send(MSG_NOSIGNAL)` + 按需注册/注销 `EPOLLOUT`、默认开启 `TCP_NODELAY`、`timerfd` 驱动空闲连接超时踢除与定期 TTL 采样、`SIGINT`/`SIGTERM` 优雅退出
- **工程质量与 CI**
  - [x] `CMakePresets.json` 三套独立构建配置（`debug-asan` / `debug-tsan` / `release`）
  - [x] GoogleTest 单元与高并发测试覆盖核心边界，接入 GitHub Actions CI（ASan/UBSan + TSan 双检全绿）

---

## 快速开始

### 构建要求

Linux 环境、CMake >= 3.20、支持 C++17 的 GCC / Clang、Make 或 Ninja。GoogleTest 通过 CMake `FetchContent` 自动拉取。

### 编译与测试

```bash
# 1. Release 构建
cmake --preset release
cmake --build --preset release -j$(nproc)

# 2. ASan / UBSan 构建并运行全量单元测试（内存越界、UAF、泄漏检测）
cmake --preset debug-asan
cmake --build --preset debug-asan -j$(nproc)
ctest --preset debug-asan --output-on-failure

# 3. TSan 构建并运行全量单元测试（多线程数据竞争与死锁检测）
cmake --preset debug-tsan
cmake --build --preset debug-tsan -j$(nproc)
ctest --preset debug-tsan --output-on-failure
```

### 启动服务

```bash
# 纯内存多 Reactor 模式（4 线程监听 6379 端口）
./build/release/mini_kv_server --port 6379 --threads 4

# 开启异步双缓冲 AOF 持久化（默认 everysec 策略，启动时自动重放恢复）
./build/release/mini_kv_server --port 6379 --threads 4 --aof ./build/mini_kv.aof --fsync everysec
```

### 命令行参数说明

| 参数 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `--port <1..65535>` | `6379` | TCP 监听端口 |
| `--threads <1..64>` | `1` | `SO_REUSEPORT` Reactor 工作线程数（建议不超过物理核数） |
| `--idle-timeout <sec>` | `60` | 客户端空闲连接超时秒数，`0` 表示关闭超时踢除 |
| `--aof <path>` | 关闭 | AOF 持久化文件路径；传入时自动开启持久化与启动重放 |
| `--fsync <policy>` | `everysec` | 刷盘策略，支持 `always` / `everysec` / `no` |

### 客户端联调与压测

```bash
# 使用标准 redis-cli 交互验证
redis-cli -p 6379 PING
redis-cli -p 6379 SET user:1 alice EX 60
redis-cli -p 6379 GET user:1
redis-cli -p 6379 TTL user:1

# 使用 redis-benchmark 压测
redis-benchmark -p 6379 -c 64 -n 200000 -P 16 -r 10000 -t set,get -q
```

---

## 性能基准与底层原理摘要

所有数据均在 **AMD Ryzen 7 H 255（4 vCPU KVM / Ubuntu Linux / `g++ 15.2.0` / CMake `release` `-O2`）** 真实磁盘（`ext4`）环境下实测，完整复现步骤、分析与图表见 [BENCHMARK.md](BENCHMARK.md)。

| 层次 / 模块 | 实验主题 | 核心实测数据 | 关键结论与工程落地 |
| :--- | :--- | :--- | :--- |
| `LRUCache` | C++17 异构查找 | 10 万次 40B 长键查询：`std::string` 键 100,000 次 `malloc` vs `string_view` 键 **0 次** | `list` 独占键所有权，哈希表存 `string_view` 消除读路径堆分配 |
| `LRUCache` | `rehash` 尾延迟 | 100 万次 `set`：P99.9 `153.04 us -> 6.57 us`（**降 23.3x**），Max `157.43 ms -> 0.91 ms`（**降 173x**） | 构造期 `cache_.reserve(capacity)` 消除百毫秒级阻塞尖刺 |
| `ShardedLRUCache` | 1 分片 vs 32 分片 | 8 线程（80% `get` / 20% `set`）：0.67M vs **2.78M QPS（4.15x）**；自愿上下文切换 **-92.6%** | 放弃全局锁与读写锁，采用 32 分片 + `alignas(64)` 防伪共享 |
| `AsyncAofLogger` | 同步 vs 异步双缓冲 AOF | `ext4` 真实磁盘：`kAlways` 202 ops/s（P99 `7.65 ms`）vs `kEverySec` **7.52M ops/s（P99 `0.08 us`，37,210x）** | 后台线程批量 `write()` + 按秒节流 `fsync()`，默认 64 KB 交换阈值 |
| `Buffer` + `RespParser` | 双下标缓冲 vs `string::erase` | 2 万条粘包（644 KB）含解析：`157.82 ms -> 0.729 ms`（**216.51x**，解析吞吐 **27.4M cmds/s**） | 双下标线性缓冲将 $O(N^2)$ 移位降至 $O(N)$，证实协议解析非瓶颈 |
| `EventLoop` | `TCP_NODELAY` 与延迟 ACK | `write-write-read` 关/开 `TCP_NODELAY`：P50 **`41.47 ms -> 0.042 ms`（降 987x）** | 建连后默认开启 `TCP_NODELAY`，规避 Nagle 与 40 ms 延迟 ACK 叠加 |
| 全链路端到端 | 纯内存 vs 锁内异步 AOF | 4 vCPU 同机 `redis-benchmark`（`-c 64 -P 16 -t set`）：1T 纯内存 **738.0k QPS**（P50 `0.74 ms`），开 AOF（`everysec`）维持 **412.4k QPS**（P99 `5.79 ms`）；4T 开 AOF **269.9k QPS**（P99 `5.43 ms`） | 量化锁内追加 AOF 净增耗时约 `+1.07 us/op` 且无 `fsync` 尖刺，重启 10 万条记录 100% 无损恢复 |

---

## 仓库目录结构

```text
mini-kv-server/
├── .github/workflows/ci.yml        # GitHub Actions CI（debug-asan + debug-tsan）
├── include/                        # 核心模块头文件
│   ├── fd_guard.hpp                # POSIX fd RAII 独占封装
│   ├── blocking_queue.hpp          # 有界阻塞队列（支持 move-only 与优雅停机）
│   ├── lru_cache.hpp               # O(1) LRU + 双时钟 TTL + 异构查找
│   ├── sharded_lru_cache.hpp       # 32 分片 alignas(64) 并发缓存 + with_lock
│   ├── async_aof_logger.hpp        # 独立后台线程 + 双缓冲异步 AOF + 尾部截断恢复
│   ├── resp_parser.hpp             # 无状态增量零拷贝 RESP2 解析器
│   ├── command_dispatcher.hpp      # RESP2 命令分发、PXAT 改写与锁内 AOF 编排
│   ├── buffer.hpp                  # 双下标线性缓冲 + readv 64 KB 栈上临时缓冲
│   ├── connection.hpp              # 连接封装（FdGuard + 读写缓冲 + EPOLLOUT 状态机）
│   └── event_loop.hpp              # 单线程 epoll + timerfd Reactor 事件循环
├── src/
│   └── main.cpp                    # CLI 解析、启动 AOF 重放、多 Reactor 调度与信号优雅停机
├── tests/                          # GoogleTest 单元、边界与并发竞态测试
├── bench/                          # 各模块微基准源码、压测脚本与 results/ 实测图表
├── examples/                       # 基础 Socket / epoll LT & ET 对比示例服务
├── CMakeLists.txt
├── CMakePresets.json
├── BENCHMARK.md                    # 性能基准与底层原理完整实验报告
└── README.md
```

---

## 核心架构权衡笔记

- **为什么 LRU 不能用 `std::shared_mutex` 读写锁**：`get()` 命中后必须通过 `std::list::splice` 调整热点节点顺序，过期时还需执行惰性删除，本质仍是写操作；读写锁在此场景下会退化为全局互斥锁。
- **为什么 V1 选用 `SO_REUSEPORT` 多 Reactor 而非“单 Reactor + 线程池”**：内存 KV 的单条命令执行仅数百纳秒，引入跨线程任务队列、条件变量唤醒与回写保序锁的开销高于计算本身；且单 Reactor 线程会先在 `epoll_wait` 和网络收发上触顶。多 Reactor 下每条连接生命周期完全绑定在单线程内，天然免锁保证 Pipeline 顺序，并让 32 分片锁真正发挥多核并发能力。
- **为什么 `aof_->append()` 必须在 `with_lock` 分片锁内执行**：若更新内存后释放分片锁再写 AOF，多线程并发修改同一 Key 时可能出现“内存先 A 后 B、日志先 B 后 A”，导致重启恢复结果错乱。将日志 RESP2 序列化放在锁外完成、锁内仅做 `memcpy` 写入用户态双缓冲，在保证强顺序一致的同时将锁临界区压到最短。
- **为什么网络层选用 LT + `readv`（64 KB 栈上临时缓冲）**：基准实测表明，小包场景（64 B）下 ET 每次读空额外多付 1 次返回 `EAGAIN` 的 `read()` 系统调用，而固定 4 KB 缓冲的 LT 在大包场景（64 KB）吞吐落后。采用 LT 配合 2 段 `readv` + 64 KB 栈缓冲，兼得了小包零多余 `EAGAIN` 与大包单次系统调用读完的优势。

---

## 后续演进规划（V1.0 / V2.0）

- **V1.0（收官阶段）**：`kill -9` 强杀与截断尾部自动化恢复校验脚本、`taskset` 物理绑核 + 多线程 `redis-benchmark` 梯度压测报告、`perf stat` / CPU 火焰图热点剖析；
- **V2.0（深度优化方向）**：主从 Reactor（消除 `SO_REUSEPORT` 静态哈希连接倾斜，支持按负载分发）、侵入式链表 + 定长对象池（消除单条目 `list` + `unordered_map` 离散 `malloc` 与内存墙）、后台 `BGREWRITEAOF` 日志压缩重写与分段/按分片无锁日志缓冲。
